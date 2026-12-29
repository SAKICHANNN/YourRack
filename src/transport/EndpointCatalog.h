#pragma once
#include "OutputSampleFormat.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <array>

namespace aura
{
enum class EndpointFlow { render, capture };
struct AudioEndpoint
{
    std::wstring id, name;
    EndpointFlow flow = EndpointFlow::render;
    bool hardwareBacked = false; // The connected render adapter reports a recognized hardware bus.
};
using RenderEndpoint = AudioEndpoint; // Existing render-only callers retain their default flow.
struct EndpointAudioSession
{
    int32_t error = 0, processError = 0;
    // -1 means state query failed; Windows inactive=0, active=1, expired=2.
    int32_t state = -1;
    uint32_t processId = 0;
    bool systemSounds = false, multipleProcesses = false;
    std::wstring processName; // Basename only; best-effort PID lookup, no full path.
    // Read-only shared-session master controls, not effective PCM gain or
    // exclusive-stream volume. Each getter can fail independently of state/PID.
    int32_t volumeError = 0, muteError = 0;
    bool volumeAvailable = false, muteAvailable = false, muted = false;
    float volumeScalar = 0;
};
struct EndpointAudioSessions
{
    std::wstring endpointId;
    int32_t error = 0;
    bool available = false, truncated = false;
    std::vector<EndpointAudioSession> sessions;
};
struct EndpointVolume
{
    std::wstring endpointId;
    int32_t error = 0, decibelsError = 0, hardwareError = 0;
    bool available = false, muted = false, decibelsAvailable = false, hardwareAvailable = false;
    float scalar = 0, decibels = 0;
    uint32_t hardwareSupport = 0; // Windows ENDPOINT_HARDWARE_SUPPORT_* flags.
};
struct DefaultRenderEndpoint { std::wstring id; int32_t error = 0; bool available = false; };
// Console, Multimedia, Communications, queried independently; not atomic.
using DefaultRenderEndpoints = std::array<DefaultRenderEndpoint, 3>;
// Windows shared device format, distinct from the engine's GetMixFormat.
// Metadata only: failure must never change input admission or the device.
struct EndpointDeviceFormat
{
    int32_t error = 0;
    bool available = false, floatingPoint = false;
    uint32_t sampleRate = 0, channels = 0, containerBits = 0, validBits = 0;
};
struct InputOptions
{
    int32_t error = 0;
    bool supported = false, floatingPoint = false;
    uint32_t sampleRate = 0, channels = 0, containerBits = 0, validBits = 0;
    EndpointDeviceFormat deviceFormat;
    uint32_t channelMask = 0;
    bool stereoDownmix = false;
    bool stereoDownmixAvailable = false; // The rejected shared mix decoded under the explicit surround policy.
};
struct OutputMixRate
{
    int32_t error = 0;
    bool available = false;
    uint32_t sampleRate = 0;
};
struct OutputOptions
{
    int32_t error = 0;
    bool supported = false, exclusive = false;
    bool raw = false;
    uint32_t sampleRate = 0, containerBits = 0, validBits = 0;
    bool floatingPoint = false;
    uint32_t defaultFrames = 0, minimumFrames = 0, fundamentalFrames = 0, maximumFrames = 0;
    // Shared entries are valid engine-period requests for the selected format.
    // Exclusive entries are requests, subject to Initialize/alignment/occupancy.
    std::vector<uint32_t> periods;
    OutputSampleFormat requestedFormat = OutputSampleFormat::automatic;
};
struct OutputCapacity
{
    // Preserve every request binding even when activation/initialization fails.
    std::wstring endpointId;
    int32_t error = 0;
    bool supported = false, exclusive = false, raw = false;
    uint32_t sampleRate = 0, requestedPeriodFrames = 0;
    uint32_t bufferFrames = 0, actualPeriodFrames = 0;
    OutputSampleFormat requestedFormat = OutputSampleFormat::automatic;
    // Client stream format accepted by Initialize, populated on success.
    uint32_t validBits = 0, containerBits = 0;
    bool floatingPoint = false;
};
// Enumeration and option queries never Initialize or Start.
int32_t listRenderEndpoints(std::vector<RenderEndpoint>&);
int32_t listRenderEndpointsWithBusInfo(std::vector<RenderEndpoint>&);
int32_t listCaptureEndpoints(std::vector<AudioEndpoint>&);
DefaultRenderEndpoints queryDefaultRenderEndpoints();
// Point-in-time audio engine session enumeration, not an exclusive-occupancy
// probe. No session notification registration, stream creation or volume writes.
EndpointAudioSessions queryEndpointAudioSessions(const std::wstring& id);
// Read-only device master controls; scalar is audio-tapered, not PCM gain.
// Hardware support describes whether controls can apply to exclusive streams.
EndpointVolume queryEndpointVolume(const std::wstring& id, EndpointFlow = EndpointFlow::render);
InputOptions queryInputOptions(const std::wstring& id, EndpointFlow = EndpointFlow::render);
// Explicit known-layout shared downmix admission; never starts a stream.
InputOptions queryStereoDownmixInputOptions(const std::wstring& id, EndpointFlow = EndpointFlow::render);
// Exact exclusive eCapture format support only; never Initialize/Start. 0 uses
// the legacy mix rate. deviceFormat remains independent Windows shared metadata.
InputOptions queryExclusiveInputOptions(const std::wstring& id, uint32_t sampleRate = 0, bool pcm24In32 = false);
// Shared-engine rate metadata only; not input-codec or output-format admission.
// Never Initialize or Start; the output mode still requires its exact query.
OutputMixRate queryOutputMixRate(const std::wstring& id);
OutputOptions queryOutputOptions(const std::wstring& id, bool exclusive, uint32_t sampleRate = 48000, bool raw = false,
    OutputSampleFormat requestedFormat = OutputSampleFormat::automatic);
// Checks each qualified rate, including diagnostic failures. Cancellation
// discards the scan rather than presenting a partial rate list.
std::vector<OutputOptions> queryOutputRates(const std::wstring& id, bool exclusive, bool raw = false,
    OutputSampleFormat requestedFormat = OutputSampleFormat::automatic, const std::atomic<bool>* cancelled = nullptr);
// Initializes one stopped, event-driven render client for this exact request,
// then queries capacity and releases it. Never Start or acquire a render buffer.
// Exclusive initialization can temporarily reserve the endpoint. Success is
// point-in-time capacity, not a promise that a later audio start will succeed.
OutputCapacity queryOutputCapacity(const std::wstring& id, bool exclusive, bool raw,
    uint32_t sampleRate, uint32_t periodFrames, OutputSampleFormat requestedFormat = OutputSampleFormat::automatic);
}
