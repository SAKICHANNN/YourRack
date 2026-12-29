#pragma once
#include <audioclient.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <cstdint>

namespace aura
{
enum class OutputDuckingState : uint32_t
{
    notAttempted = 0,
    exclusiveNotApplicable = 1,
    applied = 2,
    getServiceFailed = 3,
    queryFailed = 4,
    setPreferenceFailed = 5
};
struct OutputDuckingResult
{
    OutputDuckingState state = OutputDuckingState::notAttempted;
    int32_t error = 0;
};

// Borrow the successfully initialized output client on its owning COM thread.
// Call once before Start, for both ordinary shared and shared RAW output.
// Only this client's session is affected; no endpoint/default/volume policy.
// The caller records the result, but an optional failure must not abort audio.
template<typename Client>
OutputDuckingResult configureOutputDucking(Client& client, bool exclusive)
{
    if (exclusive) return {OutputDuckingState::exclusiveNotApplicable, 0};
    Microsoft::WRL::ComPtr<IAudioSessionControl> session;
    HRESULT hr = client.GetService(IID_PPV_ARGS(&session));
    if (FAILED(hr)) return {OutputDuckingState::getServiceFailed, hr};
    if (!session) return {OutputDuckingState::getServiceFailed, E_POINTER};
    Microsoft::WRL::ComPtr<IAudioSessionControl2> extended;
    hr = session->QueryInterface(IID_PPV_ARGS(&extended));
    if (FAILED(hr)) return {OutputDuckingState::queryFailed, hr};
    if (!extended) return {OutputDuckingState::queryFailed, E_POINTER};
    hr = extended->SetDuckingPreference(TRUE);
    return {FAILED(hr) ? OutputDuckingState::setPreferenceFailed : OutputDuckingState::applied, hr};
    // Both service references are released here, on the same owning thread.
}
}
