#include "lv2/core/lv2.h"
#include "lv2/atom/atom.h"
#include "lv2/state/state.h"
#include "lv2/urid/urid.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>
#include <limits>
#include <thread>

namespace
{
constexpr const char* uri = "urn:aura:state-port";
constexpr const char* markerUri = "urn:aura:state-port:marker";
std::atomic<bool> failSave{false}, saveProperty{false}, gateSave{false};
std::atomic<uint64_t> totalBlocks{0}, saves{0}, failures{0}, overlaps{0}, gateTimeouts{0}, restores{0};
std::atomic<uint64_t> propertyWrites{0}, propertyRestores{0};
struct Instance
{
    const float* gain = nullptr; const float* input[2]{}; float* output[2]{};
    LV2_URID_Map* map = nullptr; LV2_URID markerKey = 0, floatType = 0;
    std::atomic<float> marker{13}; std::atomic<uint64_t> blocks{0};
};
std::atomic<Instance*> latestInstance{nullptr};
std::atomic<uint64_t> liveInstances{0};
LV2_Handle instantiate(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features)
{
    auto* instance = new (std::nothrow) Instance(); if (!instance) return nullptr;
    if (features) for (const auto* const* feature = features; *feature; ++feature)
        if (!std::strcmp((*feature)->URI, LV2_URID__map)) instance->map = static_cast<LV2_URID_Map*>((*feature)->data);
    if (!instance->map || !instance->map->map) { delete instance; return nullptr; }
    instance->markerKey = instance->map->map(instance->map->handle, markerUri);
    instance->floatType = instance->map->map(instance->map->handle, LV2_ATOM__Float);
    latestInstance.store(instance); ++liveInstances;
    return instance;
}
void connect(LV2_Handle handle, uint32_t port, void* data)
{
    auto& instance = *static_cast<Instance*>(handle);
    switch (port) { case 0: instance.gain = static_cast<float*>(data); break;
        case 1: case 2: instance.input[port - 1] = static_cast<float*>(data); break;
        case 3: case 4: instance.output[port - 3] = static_cast<float*>(data); break; default: break; }
}
void run(LV2_Handle handle, uint32_t frames)
{
    auto& instance = *static_cast<Instance*>(handle);
    const float gain = instance.gain && std::isfinite(*instance.gain) ? *instance.gain : .5f;
    for (int c = 0; c < 2; ++c) if (instance.output[c])
        for (uint32_t i = 0; i < frames; ++i) instance.output[c][i] = instance.input[c] ? instance.input[c][i] * gain : 0;
    instance.blocks.fetch_add(1, std::memory_order_release); totalBlocks.fetch_add(1);
}
LV2_State_Status save(LV2_Handle handle, LV2_State_Store_Function store, LV2_State_Handle context, uint32_t, const LV2_Feature* const*)
{
    ++saves; if (failSave.load()) { ++failures; return LV2_STATE_ERR_UNKNOWN; }
    auto& instance = *static_cast<Instance*>(handle);
    if (gateSave.load())
    {
        const auto before = instance.blocks.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        // Deliberate bounded test latch: prove this same instance processes a
        // complete block while save is on the message-thread call stack.
        while (instance.blocks.load(std::memory_order_acquire) == before && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        if (instance.blocks.load(std::memory_order_acquire) == before) { ++gateTimeouts; return LV2_STATE_ERR_UNKNOWN; }
        ++overlaps;
    }
    if (!saveProperty.load()) return LV2_STATE_SUCCESS; // Host must still save the control-input port.
    const float value = instance.marker.load();
    const auto result = store(context, instance.markerKey, &value, sizeof(value), instance.floatType, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
    if (result == LV2_STATE_SUCCESS) ++propertyWrites;
    return result;
}
LV2_State_Status restore(LV2_Handle handle, LV2_State_Retrieve_Function retrieve, LV2_State_Handle context, uint32_t, const LV2_Feature* const*)
{
    ++restores; auto& instance = *static_cast<Instance*>(handle); size_t size = 0; uint32_t type = 0, flags = 0;
    const auto* value = retrieve(context, instance.markerKey, &size, &type, &flags);
    float marker = 13;
    if (value && size == sizeof(marker) && type == instance.floatType)
    { std::memcpy(&marker, value, sizeof(marker)); ++propertyRestores; }
    if (!std::isfinite(marker)) return LV2_STATE_ERR_BAD_TYPE;
    instance.marker.store(marker); return LV2_STATE_SUCCESS;
}
void cleanup(LV2_Handle handle)
{
    auto* instance = static_cast<Instance*>(handle);
    auto* expected = instance;
    latestInstance.compare_exchange_strong(expected, nullptr); --liveInstances;
    delete instance;
}
const void* extension(const char* name)
{ static const LV2_State_Interface state{save, restore}; return !std::strcmp(name, LV2_STATE__interface) ? &state : nullptr; }
const LV2_Descriptor descriptor{uri, instantiate, connect, nullptr, run, nullptr, cleanup, extension};
}
extern "C" __declspec(dllexport) const LV2_Descriptor* lv2_descriptor(uint32_t index) { return index ? nullptr : &descriptor; }
extern "C" __declspec(dllexport) void AuraLv2StateMode(int failure, int property, int gate)
{ failSave.store(failure != 0); saveProperty.store(property != 0); gateSave.store(gate != 0); }
extern "C" __declspec(dllexport) uint64_t AuraLv2StateCounter(int which)
{
    switch (which) { case 0: return totalBlocks.load(); case 1: return saves.load(); case 2: return failures.load();
        case 3: return overlaps.load(); case 4: return gateTimeouts.load(); case 5: return restores.load(); case 6: return liveInstances.load();
        case 7: return propertyWrites.load(); default: return propertyRestores.load(); }
}
// Test-only marker access requires a single quiesced instance. Tests perform
// these calls on the same thread that creates/destroys all hosted instances.
extern "C" __declspec(dllexport) int AuraLv2StateSetMarker(float value)
{
    auto* instance = latestInstance.load();
    if (liveInstances.load() != 1 || !instance || !std::isfinite(value)) return 0;
    instance->marker.store(value); return 1;
}
extern "C" __declspec(dllexport) float AuraLv2StateGetMarker()
{
    auto* instance = latestInstance.load();
    return liveInstances.load() == 1 && instance ? instance->marker.load() : std::numeric_limits<float>::quiet_NaN();
}
