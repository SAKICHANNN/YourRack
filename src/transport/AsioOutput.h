#pragma once
#include "OutputSampleFormat.h"
#include "AsioReopenPolicy.h"
#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace aura
{
// Windows platform adapter only. Registry enumeration never loads a driver.
// An ASIO class ID is deliberately distinct from an MM endpoint ID.
struct AsioDriverInfo { std::wstring id, name; };
struct AsioChannelInfo
{
    uint32_t index = 0, containerBits = 0, validBits = 0;
    bool floating = false;
    std::string name;
    int32_t nativeType = -1;
};
struct AsioOutputInfo
{
    std::string driverName;
    uint32_t minFrames = 0, maxFrames = 0, preferredFrames = 0;
    int32_t granularity = 0;
    double currentRate = 0;
    uint32_t outputLatencyFrames = 0;
    bool outputLatencyKnown = false;
    uint32_t inputLatencyFrames = 0;
    bool inputLatencyKnown = false;
    std::vector<uint32_t> supportedRates;
    std::vector<AsioChannelInfo> channels;
    std::vector<AsioChannelInfo> inputChannels; // Only when explicitly queried/opened with input.
};
#if defined(AURA_ASIO_NATIVE_FIXTURE)
namespace test
{
// Captured once on the owner; absent from the production interface.
struct AsioDeferredHooks
{
    DWORD admissionError = 0;
    HANDLE beforeConsume = nullptr, allowConsume = nullptr, ownerClosed = nullptr, leaseReleased = nullptr;
    void (*workerExited)(void*, DWORD, bool, bool) noexcept = nullptr;
};
AsioDeferredHooks asioDeferredHooks(void*) noexcept;
}
#endif
class AsioOutput
{
public:
    struct Config
    {
        std::wstring driverId;
        uint32_t sampleRate = 48000, frames = 512;
        uint32_t leftChannel = 0, rightChannel = 1;
        OutputSampleFormat format = OutputSampleFormat::automatic;
        bool integerDither = false;
        // Explicit diagnostic opens preserve the current hardware clock.
        bool retainCurrentRate = false;
        AsioReopenGuard reopenGuard;
        bool captureInput = false;
        uint32_t inputLeftChannel = 0, inputRightChannel = 1;
        // ASIO's first input can be invalid. Supply zero to Input before decode.
        bool discardInitialInput = false;
    };
    // Serialized DSP consumer; exactly config.frames, preallocated stereo buffers.
    // Direct callbacks process inline; deferred callbacks use a prepared worker.
    // Render through Submitted share one lease. Context must live through stop,
    // which quiesces accepted work before returning. A quantum is never retried.
    using Render = bool (*)(void*, float* const[2], uint32_t) noexcept;
    // Frame count and encoded programme count; failed submissions report zero programme.
    using Submitted = void (*)(void*, bool, uint32_t, uint32_t) noexcept;
    // Read-only owned float snapshot, valid only for this call. Same lease and
    // exactly config.frames, before Render; false latches fault/silences output.
    // Decode/Input rejection reports Submitted(false) without calling Render;
    // that receipt does not assert a DSP quantum was submitted.
    using Input = bool (*)(void*, const float* const[2], uint32_t) noexcept;
    static std::vector<AsioDriverInfo> enumerate(std::string& error);
    // Explicit selected driver init only; no stream/buffers or sample-rate change.
    static bool probe(const std::wstring& driverId, AsioOutputInfo&, std::string& error);
    static bool probeWithInputs(const std::wstring& driverId, AsioOutputInfo&, std::string& error);
    AsioOutput();
    ~AsioOutput();
    AsioOutput(const AsioOutput&) = delete;
    AsioOutput& operator=(const AsioOutput&) = delete;
    // open/start/stop/destruction must all occur on the same owner thread.
    bool open(const Config&, Render, void* context, std::string& error, Submitted = nullptr, Input = nullptr);
    bool start(std::string& error);
    void stop() noexcept;
    HANDLE faultEvent() const noexcept;
    int32_t errorCode() const noexcept;
    const AsioOutputInfo& info() const noexcept;
    uint64_t clippedSamples() const noexcept;
    uint64_t conversionFailures() const noexcept;
private:
    static bool probeSelected(const std::wstring&, AsioOutputInfo&, std::string&, bool includeInputs);
    struct State;
    std::unique_ptr<State> state;
    int32_t openError = E_UNEXPECTED;
};
}
