#include "WasapiBackend.h"
#include "EndpointTopology.h"
#include "SharedStreamEffects.h"
#include <sstream>

namespace
{
// A binding in the endpoint properties does not establish that the hardware
// offload path is available to applications on this device.
int inspectOffload(const wchar_t* endpointId, const wchar_t* path)
{
    const auto file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 1;

    using Microsoft::WRL::ComPtr;
    const char* stage = "apartment";
    const auto apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Category
    {
        const char* name;
        AUDIO_STREAM_CATEGORY value;
        HRESULT result = E_PENDING;
        BOOL capable = FALSE;
    };
    Category categories[]{{"Media", AudioCategory_Media}, {"Movie", AudioCategory_Movie}};
    const auto query = [&]() -> HRESULT
    {
        if (FAILED(apartment)) return apartment;
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IMMEndpoint> endpoint;
        ComPtr<IAudioClient2> client;
        stage = "render-endpoint";
        auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr)) return hr;
        if (FAILED(hr = enumerator->GetDevice(endpointId, &device)) || FAILED(hr = device.As(&endpoint))) return hr;
        EDataFlow flow{};
        if (FAILED(hr = endpoint->GetDataFlow(&flow))) return hr;
        if (flow != eRender) return AUDCLNT_E_WRONG_ENDPOINT_TYPE;

        stage = "activate-client";
        hr = device->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr)) return hr;

        stage = "query-capability";
        for (auto& category : categories)
            category.result = client->IsOffloadCapable(category.value, &category.capable);
        for (const auto& category : categories)
            if (FAILED(category.result)) return category.result;
        stage = "complete";
        return S_OK;
    };
    const auto result = query();
    if (SUCCEEDED(apartment)) CoUninitialize();

    std::ostringstream json;
    json << "{\"schema\":\"aura-offload-capability-v1\",\"streamInitialized\":false,\"streamsStarted\":false,"
         << "\"stage\":\"" << stage << "\",\"hresult\":" << result << ",\"categories\":{";
    for (const auto& category : categories)
    {
        if (&category != categories) json << ',';
        json << '"' << category.name << "\":{\"hresult\":" << category.result << ",\"capable\":"
             << (FAILED(category.result) ? "null" : category.capable ? "true" : "false") << '}';
    }
    json << "}}\n";
    const auto serialized = json.str();
    DWORD written = 0;
    const auto bytes = static_cast<DWORD>(serialized.size());
    const bool stored = WriteFile(file, serialized.data(), bytes, &written, nullptr) && written == bytes;
    CloseHandle(file);
    return stored && SUCCEEDED(result) ? 0 : 1;
}

int inspectStreamEffects(const wchar_t* endpointId, bool raw, const wchar_t* path)
{
    const auto file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 1;
    auto report = aura::querySharedStreamEffects(endpointId, raw);
    std::ostringstream rows;
    for (const auto& effect : report.effects)
    {
        wchar_t guid[39]{};
        if (StringFromGUID2(effect.id, guid, 39) != 39)
        {
            report.error = E_UNEXPECTED;
            report.stage = "effects-list";
            break;
        }
        if (&effect != report.effects.data()) rows << ',';
        rows << "{\"id\":\"";
        for (auto c : guid) if (c) rows << static_cast<char>(c);
        rows << "\",\"state\":" << int(effect.state)
             << ",\"canSetState\":" << (effect.canSetState ? "true" : "false") << '}';
    }
    std::ostringstream json;
    json << "{\"schema\":\"aura-stream-effects-v1\",\"streamsStarted\":false,\"rawRequested\":"
         << (raw ? "true" : "false") << ",\"stage\":\"" << report.stage << "\",\"hresult\":" << report.error
         << ",\"effects\":[" << (SUCCEEDED(report.error) ? rows.str() : std::string()) << "]}\n";
    const auto serialized = json.str();
    DWORD written = 0;
    const auto bytes = static_cast<DWORD>(serialized.size());
    const bool stored = WriteFile(file, serialized.data(), bytes, &written, nullptr) && written == bytes;
    CloseHandle(file);
    return stored && SUCCEEDED(report.error) ? 0 : 1;
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc >= 2 && std::wstring(argv[1]) == L"--offload-capability")
        return argc == 4 ? inspectOffload(argv[2], argv[3]) : 2;
    if (argc >= 2 && std::wstring(argv[1]) == L"--stream-effects")
    {
        if (argc != 5) return 2;
        const std::wstring mode = argv[3];
        if (mode != L"standard" && mode != L"raw") return 2;
        return inspectStreamEffects(argv[2], mode == L"raw", argv[4]);
    }
    if (argc == 4 && std::wstring(argv[1]) == L"--capture-capacity") return aura::WasapiBackend::inspectCaptureCapacity(argv[2], argv[3]) ? 0 : 1;
    if (argc == 4 && std::wstring(argv[1]) == L"--topology") return aura::inspectEndpointTopology(argv[2], argv[3]) ? 0 : 1;
    if (argc == 4 && std::wstring(argv[1]) == L"--interfaces") return aura::inspectAudioInterfaces(argv[2], argv[3]) ? 0 : 1;
    if (argc != 2) return 2;
    return aura::WasapiBackend::inspectEndpoints(argv[1]) ? 0 : 1;
}
