#pragma once
#include <audioclient.h>
#include <wrl/client.h>

namespace aura
{
// Only a newly activated client's properties, before format/period queries or
// Initialize. No stream creation or device-default changes, and no fallback.
template <typename Client>
HRESULT requestSharedRawProperties(Client& client)
{
    AudioClientProperties properties{};
    properties.cbSize = sizeof(properties);
    properties.bIsOffload = FALSE;
    properties.eCategory = AudioCategory_Media;
    properties.Options = AUDCLNT_STREAMOPTIONS_RAW;
    return client.SetClientProperties(&properties);
}
inline HRESULT configureRawOutput(IAudioClient& client, bool exclusive, bool raw)
{
    if (!raw) return S_OK;
    if (exclusive) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IAudioClient2> extended;
    const auto result = client.QueryInterface(IID_PPV_ARGS(&extended));
    return FAILED(result) ? result : requestSharedRawProperties(*extended.Get());
}
}
