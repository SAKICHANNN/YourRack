#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include <atomic>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>

namespace
{
using namespace Steinberg;
using namespace Steinberg::Vst;
DECLARE_UID(componentId, 0x41555241, 0x53544154, 0x45565433, 0x50524F44)
DECLARE_UID(controllerId, 0x41555241, 0x53544154, 0x45565433, 0x4354524C)
std::atomic<bool> failComponent{false}, failController{false};
std::atomic<uint64_t> componentSaves{0}, failedComponentSaves{0}, controllerSaves{0}, failedControllerSaves{0}, blocks{0};
std::atomic<uint64_t> setups{0}, activeOn{0}, activeOff{0}, processingOn{0}, processingOff{0};
std::atomic<uint64_t> componentsCreated{0}, controllersCreated{0}, componentsDestroyed{0}, controllersDestroyed{0}, valueQueries{0}, infoQueries{0};
std::atomic<bool> restartParameterMode{false}; // Original state fixtures still expose no parameters.
std::atomic<int32> prepareRestartFlags{0}, prepareRestartRemaining{0}; // Exports-only test mode.
int restartController(int32 flags);
bool same(FIDString a, const TUID b) { return a && std::memcmp(a, b, sizeof(TUID)) == 0; }
template <size_t N> void text(char (&out)[N], const char* in)
{
    const auto count = std::strlen(in) < N ? std::strlen(in) : N - 1;
    std::memcpy(out, in, count); out[count] = 0;
}
struct State { uint32 signature; float gain; };
constexpr uint32 stateMagic = 0x53545633;
constexpr uint32 latencyStateMagic = 0x53544C33, maximumDelay = 128;
class Component;
std::atomic<Component*> latestComponent{nullptr};
std::atomic<uint64_t> liveComponents{0};

class Component final : public IComponent, public IAudioProcessor
{
public:
    Component() { latestComponent.store(this); ++liveComponents; ++componentsCreated; }
    ~Component()
    {
        auto* expected = this; latestComponent.compare_exchange_strong(expected, nullptr); --liveComponents;
        ++componentsDestroyed;
    }
    void setGain(float value) { gain.store(value); }
    void requestLatency(uint32 value) { requestedDelay.store(value); }
    void reportLatency(uint32 value) { reportedDelay.store(value); }
    tresult PLUGIN_API queryInterface(const TUID id, void** out) override
    {
        if (!out) return kInvalidArgument; *out = nullptr;
        if (same(id, FUnknown_iid) || same(id, IPluginBase_iid) || same(id, IComponent_iid)) *out = static_cast<IComponent*>(this);
        else if (same(id, IAudioProcessor_iid)) *out = static_cast<IAudioProcessor*>(this);
        if (!*out) return kNoInterface; addRef(); return kResultOk;
    }
    uint32 PLUGIN_API addRef() override { return ++references; }
    uint32 PLUGIN_API release() override { const auto left = --references; if (!left) delete this; return left; }
    tresult PLUGIN_API initialize(FUnknown*) override { return kResultOk; }
    tresult PLUGIN_API terminate() override { return kResultOk; }
    tresult PLUGIN_API getControllerClassId(TUID out) override { std::memcpy(out, controllerId, sizeof(TUID)); return kResultOk; }
    tresult PLUGIN_API setIoMode(IoMode) override { return kResultOk; }
    int32 PLUGIN_API getBusCount(MediaType type, BusDirection) override { return type == kAudio ? 1 : 0; }
    tresult PLUGIN_API getBusInfo(MediaType type, BusDirection direction, int32 index, BusInfo& bus) override
    {
        if (type != kAudio || index != 0 || (direction != kInput && direction != kOutput)) return kInvalidArgument;
        bus = {}; bus.mediaType = kAudio; bus.direction = direction; bus.channelCount = 2; bus.busType = kMain; bus.flags = BusInfo::kDefaultActive;
        const char* name = direction == kInput ? "Input" : "Output";
        for (int i = 0; name[i]; ++i) bus.name[i] = static_cast<TChar>(name[i]); return kResultOk;
    }
    tresult PLUGIN_API getRoutingInfo(RoutingInfo&, RoutingInfo&) override { return kNotImplemented; }
    tresult PLUGIN_API activateBus(MediaType type, BusDirection, int32 index, TBool) override
    { return type == kAudio && index == 0 ? kResultOk : kInvalidArgument; }
    tresult PLUGIN_API setActive(TBool value) override
    {
        ++(value ? activeOn : activeOff);
        if (value)
        {
            // Legal VST3 behaviour: a requested quality/lookahead change is
            // committed on activation; querying the active instance stays old.
            activeDelay = requestedDelay.load(); delayPosition = 0;
            for (auto& channel : delay) channel.fill(0);
        }
        return kResultOk;
    }
    tresult PLUGIN_API setState(IBStream* stream) override
    {
        State state{}; int32 read = 0;
        if (!stream || stream->read(&state, sizeof(state), &read) != kResultOk || read != sizeof(state)
            || (state.signature != stateMagic && state.signature != latencyStateMagic)
            || !std::isfinite(state.gain) || state.gain < 0 || state.gain > 1) return kInvalidArgument;
        uint32 requested = 0;
        if (state.signature == latencyStateMagic
            && (stream->read(&requested, sizeof(requested), &read) != kResultOk || read != sizeof(requested)
                || requested > maximumDelay)) return kInvalidArgument;
        gain.store(state.gain); requestedDelay.store(requested); return kResultOk;
    }
    tresult PLUGIN_API getState(IBStream* stream) override
    {
        ++componentSaves;
        if (failComponent.load()) { ++failedComponentSaves; return kInternalError; }
        if (!stream) return kInvalidArgument;
        auto requested = requestedDelay.load();
        State state{requested ? latencyStateMagic : stateMagic, gain.load()}; int32 written = 0;
        if (stream->write(&state, sizeof(state), &written) != kResultOk || written != sizeof(state)) return kInternalError;
        // Preserve the original default fixture's exact eight-byte state.
        return !requested || (stream->write(&requested, sizeof(requested), &written) == kResultOk
            && written == sizeof(requested)) ? kResultOk : kInternalError;
    }
    tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 inCount, SpeakerArrangement* outputs, int32 outCount) override
    { return inputs && outputs && inCount == 1 && outCount == 1 && inputs[0] == SpeakerArr::kStereo && outputs[0] == SpeakerArr::kStereo ? kResultOk : kResultFalse; }
    tresult PLUGIN_API getBusArrangement(BusDirection direction, int32 index, SpeakerArrangement& out) override
    { if (index != 0 || (direction != kInput && direction != kOutput)) return kInvalidArgument; out = SpeakerArr::kStereo; return kResultOk; }
    tresult PLUGIN_API canProcessSampleSize(int32 size) override { return size == kSample32 ? kResultOk : kResultFalse; }
    uint32 PLUGIN_API getLatencySamples() override { const auto declared=reportedDelay.load(); return declared ? declared : activeDelay; }
    tresult PLUGIN_API setupProcessing(ProcessSetup& setup) override
    {
        ++setups;
        const auto remaining = prepareRestartRemaining.load();
        if (remaining != 0)
        {
            if (remaining > 0) --prepareRestartRemaining;
            restartController(prepareRestartFlags.load());
        }
        return setup.symbolicSampleSize == kSample32 && setup.sampleRate > 0 && setup.maxSamplesPerBlock > 0 ? kResultOk : kInvalidArgument;
    }
    tresult PLUGIN_API setProcessing(TBool value) override { ++(value ? processingOn : processingOff); return kResultOk; }
    tresult PLUGIN_API process(ProcessData& data) override
    {
        if (data.symbolicSampleSize != kSample32 || data.numSamples < 0) return kInvalidArgument;
        if (!data.numSamples) return kResultOk;
        if (data.numInputs != 1 || data.numOutputs != 1 || !data.inputs || !data.outputs
            || data.inputs[0].numChannels != 2 || data.outputs[0].numChannels != 2) return kInvalidArgument;
        const float g = gain.load();
        for (int32 i = 0; i < data.numSamples; ++i)
        {
            for (int c = 0; c < 2; ++c)
            {
                const auto input = data.inputs[0].channelBuffers32[c][i];
                const auto output = activeDelay ? delay[size_t(c)][delayPosition] : input;
                if (activeDelay) delay[size_t(c)][delayPosition] = input;
                data.outputs[0].channelBuffers32[c][i] = output * g;
            }
            if (activeDelay && ++delayPosition == activeDelay) delayPosition = 0;
        }
        data.outputs[0].silenceFlags = 0; ++blocks; return kResultOk;
    }
    uint32 PLUGIN_API getTailSamples() override { return 0; }
private:
    std::atomic<uint32> references{1}; std::atomic<float> gain{.5f};
    std::atomic<uint32> requestedDelay{0}, reportedDelay{0};
    uint32 activeDelay = 0, delayPosition = 0;
    std::array<std::array<float, maximumDelay>, 2> delay{};
};
// Pinned JUCE requires a controller during construction. It has no parameters
// or editor and legitimately implements optional controller state as absent.
class Controller;
std::atomic<Controller*> latestController{nullptr};
std::atomic<uint64_t> liveControllers{0};
class Controller final : public IEditController
{
public:
    Controller() { latestController.store(this); ++liveControllers; ++controllersCreated; }
    ~Controller()
    {
        setComponentHandler(nullptr);
        auto* expected = this; latestController.compare_exchange_strong(expected, nullptr);
        --liveControllers; ++controllersDestroyed;
    }
    int restart(int32 flags) { return handler && handler->restartComponent(flags) == kResultOk; }
    tresult PLUGIN_API queryInterface(const TUID id, void** out) override
    {
        if (!out) return kInvalidArgument; *out = nullptr;
        if (!same(id, FUnknown_iid) && !same(id, IPluginBase_iid) && !same(id, IEditController_iid)) return kNoInterface;
        *out = static_cast<IEditController*>(this); addRef(); return kResultOk;
    }
    uint32 PLUGIN_API addRef() override { return ++references; }
    uint32 PLUGIN_API release() override { const auto left = --references; if (!left) delete this; return left; }
    tresult PLUGIN_API initialize(FUnknown*) override { return kResultOk; }
    tresult PLUGIN_API terminate() override { return kResultOk; }
    tresult PLUGIN_API setComponentState(IBStream*) override { return kResultOk; }
    tresult PLUGIN_API setState(IBStream*) override { return kNotImplemented; }
    tresult PLUGIN_API getState(IBStream*) override
    { ++controllerSaves; if (failController.load()) { ++failedControllerSaves; return kInternalError; } return kNotImplemented; }
    int32 PLUGIN_API getParameterCount() override { return restartParameterMode.load() ? 1 : 0; }
    tresult PLUGIN_API getParameterInfo(int32 index, ParameterInfo& info) override
    {
        if (!restartParameterMode.load() || index != 0) return kInvalidArgument;
        ++infoQueries; info = {}; info.id = 77; info.title[0] = 'G'; info.defaultNormalizedValue = .5;
        info.flags = ParameterInfo::kCanAutomate; return kResultOk;
    }
    tresult PLUGIN_API getParamStringByValue(ParamID, ParamValue, String128) override { return kInvalidArgument; }
    tresult PLUGIN_API getParamValueByString(ParamID, TChar*, ParamValue&) override { return kInvalidArgument; }
    ParamValue PLUGIN_API normalizedParamToPlain(ParamID, ParamValue value) override { return value; }
    ParamValue PLUGIN_API plainParamToNormalized(ParamID, ParamValue value) override { return value; }
    ParamValue PLUGIN_API getParamNormalized(ParamID id) override
    { if (restartParameterMode.load() && id == 77) { ++valueQueries; return .5; } return 0; }
    tresult PLUGIN_API setParamNormalized(ParamID id, ParamValue) override
    { return restartParameterMode.load() && id == 77 ? kResultOk : kInvalidArgument; }
    tresult PLUGIN_API setComponentHandler(IComponentHandler* value) override
    {
        if (value) value->addRef();
        if (handler) handler->release();
        handler = value; return kResultOk;
    }
    IPlugView* PLUGIN_API createView(FIDString) override { return nullptr; }
private:
    std::atomic<uint32> references{1};
    IComponentHandler* handler = nullptr; // Fixture calls only while controller is alive.
};
int restartController(int32 flags)
{
    auto* controller = latestController.load();
    return liveControllers.load() == 1 && controller ? controller->restart(flags) : 0;
}
class Factory final : public IPluginFactory
{
public:
    tresult PLUGIN_API queryInterface(const TUID id, void** out) override
    {
        if (!out) return kInvalidArgument; *out = nullptr;
        if (!same(id, FUnknown_iid) && !same(id, IPluginFactory_iid)) return kNoInterface;
        *out = static_cast<IPluginFactory*>(this); addRef(); return kResultOk;
    }
    uint32 PLUGIN_API addRef() override { return ++references; }
    uint32 PLUGIN_API release() override { const auto left = --references; if (!left) delete this; return left; }
    tresult PLUGIN_API getFactoryInfo(PFactoryInfo* info) override
    { if (!info) return kInvalidArgument; *info = {}; text(info->vendor, "AURA state tests"); return kResultOk; }
    int32 PLUGIN_API countClasses() override { return 2; }
    tresult PLUGIN_API getClassInfo(int32 index, PClassInfo* info) override
    {
        if (!info || index < 0 || index > 1) return kInvalidArgument; *info = {};
        std::memcpy(info->cid, index ? controllerId : componentId, sizeof(TUID)); info->cardinality = PClassInfo::kManyInstances;
        text(info->category, index ? kVstComponentControllerClass : kVstAudioEffectClass);
        text(info->name, index ? "Aura state controller" : "Aura state failure VST3"); return kResultOk;
    }
    tresult PLUGIN_API createInstance(FIDString id, FIDString interfaceId, void** out) override
    {
        if (!out || !interfaceId) return kInvalidArgument; *out = nullptr;
        FUnknown* instance = nullptr;
        if (same(id, componentId)) instance = static_cast<IComponent*>(new (std::nothrow) Component());
        else if (same(id, controllerId)) instance = new (std::nothrow) Controller();
        if (!instance) return kNoInterface;
        const auto result = instance->queryInterface(interfaceId, out); instance->release(); return result;
    }
private:
    std::atomic<uint32> references{1};
};
}
extern "C" __declspec(dllexport) Steinberg::IPluginFactory* PLUGIN_API GetPluginFactory() { return new (std::nothrow) Factory(); }
extern "C" __declspec(dllexport) bool InitDll() { return true; }
extern "C" __declspec(dllexport) bool ExitDll() { return true; }
extern "C" __declspec(dllexport) void AuraVst3StateSetFailure(int component, int controller)
{ failComponent.store(component != 0); failController.store(controller != 0); }
extern "C" __declspec(dllexport) uint64_t AuraVst3StateCounter(int which)
{
    switch (which) { case 0: return componentSaves.load(); case 1: return failedComponentSaves.load();
        case 2: return controllerSaves.load(); case 3: return failedControllerSaves.load(); case 4: return blocks.load(); default: return liveComponents.load(); }
}
extern "C" __declspec(dllexport) int AuraVst3StateSetGain(float value)
{
    auto* component = latestComponent.load();
    if (liveComponents.load() != 1 || !component || !std::isfinite(value) || value < 0 || value > 1) return 0;
    component->setGain(value); return 1;
}
extern "C" __declspec(dllexport) int AuraVst3StateRestart(int32_t flags)
{ return restartController(flags); }
extern "C" __declspec(dllexport) int AuraVst3RequestLatency(uint32_t samples)
{
    auto* component = latestComponent.load();
    if (liveComponents.load() != 1 || !component || samples > maximumDelay) return 0;
    component->requestLatency(samples); return 1;
}
// Malformed/unsupported provider metadata; admission tests never process it.
extern "C" __declspec(dllexport) int AuraVst3ReportLatency(uint32_t samples)
{
    auto* component = latestComponent.load();
    if (liveComponents.load()!=1 || !component) return 0;
    component->reportLatency(samples); return 1;
}
extern "C" __declspec(dllexport) void AuraVst3RestartParameterMode(int enabled)
{ restartParameterMode.store(enabled != 0); }
extern "C" __declspec(dllexport) void AuraVst3PrepareRestart(int32_t flags, int requests)
{ prepareRestartFlags.store(flags); prepareRestartRemaining.store(requests >= -1 ? requests : 0); }
extern "C" __declspec(dllexport) uint64_t AuraVst3LifecycleCounter(int which)
{
    switch (which)
    {
        case 0: return setups.load(); case 1: return activeOn.load(); case 2: return activeOff.load();
        case 3: return processingOn.load(); case 4: return processingOff.load();
        case 5: return componentsCreated.load(); case 6: return controllersCreated.load();
        case 7: return componentsDestroyed.load(); case 8: return controllersDestroyed.load();
        case 9: return valueQueries.load(); case 10: return infoQueries.load(); default: return liveControllers.load();
    }
}
