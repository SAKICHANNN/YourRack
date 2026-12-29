#pragma once

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <vector>

namespace aura
{
struct SharedStreamEffects
{
    HRESULT error = E_UNEXPECTED;
    const char* stage = "apartment";
    std::vector<AUDIO_EFFECT> effects;
};

// Call on the thread that initialized the shared audio client.
inline SharedStreamEffects readSharedStreamEffects(IAudioClient& client)
{
    SharedStreamEffects result;
    Microsoft::WRL::ComPtr<IAudioEffectsManager> effects;
    result.stage = "effects-service";
    result.error = client.GetService(IID_PPV_ARGS(&effects));
    if (FAILED(result.error)) return result;
    if (!effects) { result.error = E_UNEXPECTED; return result; }
    result.stage = "effects-list";
    AUDIO_EFFECT* items = nullptr;
    UINT32 count = 0;
    result.error = effects->GetAudioEffects(&items, &count);
    const std::unique_ptr<AUDIO_EFFECT, decltype(&CoTaskMemFree)> list(items, CoTaskMemFree);
    if (FAILED(result.error)) return result;
    if (count > 256 || (count && !list))
    {
        result.error = E_UNEXPECTED;
        return result;
    }
    if (count) result.effects.assign(items, items + count);
    result.stage = "complete";
    return result;
}

// A stopped, non-persisting Media client on the exact playback endpoint.
// Read the list once and release the effects service and client on this thread.
inline SharedStreamEffects querySharedStreamEffects(const std::wstring& endpointId, bool raw)
{
    using Microsoft::WRL::ComPtr;
    SharedStreamEffects result;
    struct Apartment
    {
        HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
    } apartment;
    const auto observe = [&]() -> HRESULT
    {
        if (FAILED(apartment.status)) return apartment.status;
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IMMEndpoint> endpoint;
        ComPtr<IAudioClient2> client;
        result.stage = "render-endpoint";
        auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr)) return hr;
        if (FAILED(hr = enumerator->GetDevice(endpointId.c_str(), &device)) || FAILED(hr = device.As(&endpoint))) return hr;
        EDataFlow flow{};
        if (FAILED(hr = endpoint->GetDataFlow(&flow))) return hr;
        if (flow != eRender) return AUDCLNT_E_WRONG_ENDPOINT_TYPE;
        result.stage = "client-properties";
        if (FAILED(hr = device->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(client.GetAddressOf())))) return hr;
        AudioClientProperties properties{};
        properties.cbSize = sizeof(properties);
        properties.eCategory = AudioCategory_Media;
        properties.Options = raw ? AUDCLNT_STREAMOPTIONS_RAW : AUDCLNT_STREAMOPTIONS_NONE;
        if (FAILED(hr = client->SetClientProperties(&properties))) return hr;
        result.stage = "shared-format";
        WAVEFORMATEX* wave = nullptr;
        hr = client->GetMixFormat(&wave);
        const std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(wave, CoTaskMemFree);
        if (FAILED(hr)) return hr;
        if (!format) return E_UNEXPECTED;
        result.stage = "initialize-stopped";
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 0, 0, format.get(), nullptr);
        if (FAILED(hr)) return hr;
        result = readSharedStreamEffects(*client.Get());
        return result.error;
    };
    result.error = observe();
    return result;
}
}
