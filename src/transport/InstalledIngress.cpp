#include "InstalledIngress.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <devicetopology.h>
#include <devguid.h>
#include <functiondiscoverykeys_devpkey.h>
#include <setupapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cwchar>

namespace aura
{
namespace
{
using Microsoft::WRL::ComPtr;
struct Apartment
{
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT result = initialized == RPC_E_CHANGED_MODE ? S_OK : initialized;
    ~Apartment() { if (SUCCEEDED(initialized)) CoUninitialize(); }
};
struct DeviceInfoSet
{
    HDEVINFO handle;
    ~DeviceInfoSet() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
};
HRESULT nodeKind(HDEVINFO set, SP_DEVINFO_DATA& device, const std::wstring& instance, InstalledIngressKind& kind,
                 bool allowMissingHardware = false)
{
    std::array<wchar_t, 4096> value{}; DWORD type = 0, bytes = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &device, SPDRP_HARDWAREID, &type,
        reinterpret_cast<BYTE*>(value.data()), DWORD(sizeof(value)), &bytes))
    {
        const auto error = GetLastError();
        return allowMissingHardware && error == ERROR_INVALID_DATA ? S_FALSE : HRESULT_FROM_WIN32(error);
    }
    if (type != REG_MULTI_SZ || bytes < 2 * sizeof(wchar_t) || bytes > sizeof(value)
        || bytes % sizeof(wchar_t) != 0 || value[bytes / sizeof(wchar_t) - 1] != 0
        || value[bytes / sizeof(wchar_t) - 2] != 0) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    bool fxHardware = false, cableHardware = false, yourRackHardware = false;
    const size_t length = bytes / sizeof(wchar_t);
    for (size_t at = 0; at + 1 < length && value[at];)
    {
        const size_t count = wcsnlen_s(value.data() + at, length - at);
        if (count == length - at) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        if (_wcsicmp(value.data() + at, L"Root\\FXVAD") == 0
            || _wcsicmp(value.data() + at, L"*FXVAD") == 0) fxHardware = true;
        if (_wcsicmp(value.data() + at, L"VBAudioVACWDM") == 0) cableHardware = true;
        if (_wcsicmp(value.data() + at, L"ROOT\\AURA_VIRTUAL_AUDIO") == 0) yourRackHardware = true;
        at += count + 1;
    }
    if (!fxHardware && !cableHardware && !yourRackHardware) return S_FALSE;
    value.fill(0); type = bytes = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &device, SPDRP_SERVICE, &type,
        reinterpret_cast<BYTE*>(value.data()), DWORD(sizeof(value)), &bytes))
        return HRESULT_FROM_WIN32(GetLastError());
    if (type != REG_SZ || bytes < sizeof(wchar_t) || bytes > sizeof(value)
        || bytes % sizeof(wchar_t) != 0 || value[bytes / sizeof(wchar_t) - 1] != 0)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (fxHardware && instance.size() > 5 && _wcsnicmp(instance.c_str(), L"ROOT\\", 5) == 0
        && _wcsicmp(value.data(), L"fxvad") == 0)
    { kind = InstalledIngressKind::fxSound; return S_OK; }
    if (cableHardware && _wcsicmp(value.data(), L"VBAudioVACMME") == 0)
    { kind = InstalledIngressKind::vbCable; return S_OK; }
    if (yourRackHardware && !fxHardware && !cableHardware
        && instance.size() > 5 && _wcsnicmp(instance.c_str(), L"ROOT\\", 5) == 0
        && bytes == sizeof(L"AURAVirtualAudio") && _wcsicmp(value.data(), L"AURAVirtualAudio") == 0)
    { kind = InstalledIngressKind::yourRack; return S_OK; }
    return S_FALSE;
}
HRESULT nodeKind(const std::wstring& instance, InstalledIngressKind& kind)
{
    if (instance.empty() || instance.size() > 1024) return S_FALSE;
    const DeviceInfoSet set{SetupDiCreateDeviceInfoList(nullptr, nullptr)};
    if (set.handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    SP_DEVINFO_DATA device{}; device.cbSize = sizeof(device);
    if (!SetupDiOpenDeviceInfoW(set.handle, instance.c_str(), nullptr, 0, &device))
        return HRESULT_FROM_WIN32(GetLastError());
    return nodeKind(set.handle, device, instance, kind);
}
HRESULT inspect(IMMDeviceEnumerator& enumerator, const AudioEndpoint& endpoint,
                std::wstring& instance, InstalledIngressKind& kind)
{
    if (endpoint.flow != EndpointFlow::render && endpoint.flow != EndpointFlow::capture) return E_INVALIDARG;
    ComPtr<IMMDevice> device; ComPtr<IMMEndpoint> typed; EDataFlow flow = eAll; DWORD state = 0;
    auto hr = enumerator.GetDevice(endpoint.id.c_str(), &device);
    if (FAILED(hr) || FAILED(hr = device.As(&typed)) || FAILED(hr = typed->GetDataFlow(&flow))
        || FAILED(hr = device->GetState(&state))) return hr;
    if (flow != (endpoint.flow == EndpointFlow::render ? eRender : eCapture)
        || state != DEVICE_STATE_ACTIVE) return AUDCLNT_E_DEVICE_INVALIDATED;
    ComPtr<IDeviceTopology> topology;
    hr = device->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(topology.GetAddressOf()));
    if (FAILED(hr)) return hr;
    UINT count = 0;
    if (FAILED(hr = topology->GetConnectorCount(&count))) return hr;
    if (!count || count > 32) return E_UNEXPECTED;
    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IConnector> connector; BOOL connected = FALSE;
        if (FAILED(hr = topology->GetConnector(i, &connector)) || FAILED(hr = connector->IsConnected(&connected))) return hr;
        if (!connected) continue;
        LPWSTR id = nullptr; hr = connector->GetDeviceIdConnectedTo(&id);
        if (FAILED(hr) || !id) { CoTaskMemFree(id); return FAILED(hr) ? hr : E_UNEXPECTED; }
        ComPtr<IMMDevice> filter; hr = enumerator.GetDevice(id, &filter); CoTaskMemFree(id);
        if (FAILED(hr)) return hr;
        ComPtr<IPropertyStore> properties;
        if (FAILED(hr = filter->OpenPropertyStore(STGM_READ, &properties))) return hr;
        PROPVARIANT value; PropVariantInit(&value);
        hr = properties->GetValue(PKEY_Device_InstanceId, &value);
        std::wstring found;
        if (SUCCEEDED(hr) && value.vt == VT_LPWSTR && value.pwszVal) found = value.pwszVal;
        PropVariantClear(&value);
        if (FAILED(hr)) return hr;
        InstalledIngressKind foundKind = InstalledIngressKind::fxSound;
        const auto recognized = nodeKind(found, foundKind);
        if (recognized != S_OK) return recognized;
        // Every connected filter must identify the same recognized instance
        // and family, independently for each render/capture endpoint.
        if (!instance.empty() && (_wcsicmp(instance.c_str(), found.c_str()) != 0 || kind != foundKind)) return S_FALSE;
        kind = foundKind;
        instance = std::move(found);
    }
    return instance.empty() ? S_FALSE : S_OK;
}
}
bool installedCablePlaybackFeedsCapture(const std::wstring& captureId, const std::wstring& playbackId)
{
    if (captureId.empty() || playbackId.empty()) return false;
    Apartment apartment;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(apartment.result) || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
        CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return false;
    std::wstring captureInstance, playbackInstance;
    InstalledIngressKind captureKind{}, playbackKind{};
    return inspect(*enumerator.Get(), {captureId, {}, EndpointFlow::capture}, captureInstance, captureKind) == S_OK
        && captureKind == InstalledIngressKind::vbCable
        && inspect(*enumerator.Get(), {playbackId, {}, EndpointFlow::render}, playbackInstance, playbackKind) == S_OK
        && playbackKind == InstalledIngressKind::vbCable
        && _wcsicmp(captureInstance.c_str(), playbackInstance.c_str()) == 0;
}
bool isYourRackVirtualSink(const std::wstring& renderId)
{
    if (renderId.empty()) return false;
    Apartment apartment;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(apartment.result) || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
        CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return false;
    std::wstring instance;
    InstalledIngressKind kind{};
    return inspect(*enumerator.Get(), {renderId, {}, EndpointFlow::render}, instance, kind) == S_OK
        && kind == InstalledIngressKind::yourRack;
}
int32_t queryKnownIngressDrivers()
{
    const DeviceInfoSet set{SetupDiGetClassDevsW(&GUID_DEVCLASS_MEDIA, nullptr, nullptr, DIGCF_PRESENT)};
    if (set.handle == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    HRESULT incomplete = S_FALSE;
    for (DWORD i = 0; i < 256; ++i)
    {
        SP_DEVINFO_DATA node{}; node.cbSize = sizeof(node);
        if (!SetupDiEnumDeviceInfo(set.handle, i, &node))
        {
            const auto error = GetLastError();
            return error == ERROR_NO_MORE_ITEMS ? incomplete : HRESULT_FROM_WIN32(error);
        }
        std::array<wchar_t, 1025> instance{};
        if (!SetupDiGetDeviceInstanceIdW(set.handle, &node, instance.data(), DWORD(instance.size()), nullptr))
        { incomplete = HRESULT_FROM_WIN32(GetLastError()); continue; }
        InstalledIngressKind kind;
        const auto hr = nodeKind(set.handle, node, instance.data(), kind, true);
        if (hr == S_OK) return S_OK;
        if (FAILED(hr)) incomplete = hr;
    }
    return E_BOUNDS;
}
InstalledIngresses queryInstalledIngresses()
{
    InstalledIngresses result;
    std::vector<AudioEndpoint> endpoints, capture;
    result.error = listRenderEndpoints(endpoints);
    if (FAILED(result.error)) return result;
    if (endpoints.size() > 64) { result.error = E_BOUNDS; return result; }
    // A capture-list failure cannot erase discovered render-only entries.
    // Without a bounded successful list, omit cable pairing.
    const auto captureError = listCaptureEndpoints(capture);
    if (FAILED(captureError) || capture.size() > 64) { ++result.unavailable; capture.clear(); }
    Apartment apartment;
    if (FAILED(apartment.result)) { result.error = apartment.result; return result; }
    ComPtr<IMMDeviceEnumerator> enumerator;
    result.error = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(result.error)) return result;
    struct Identified { AudioEndpoint endpoint; std::wstring instance; };
    std::vector<Identified> cableRender, cableCapture;
    const auto same = [](const std::wstring& a, const std::wstring& b)
    { return _wcsicmp(a.c_str(), b.c_str()) == 0; };
    const auto append = [&](std::vector<Identified>& list, const AudioEndpoint& endpoint, std::wstring instance)
    {
        if (std::none_of(list.begin(), list.end(), [&](const auto& prior)
            { return same(prior.endpoint.id, endpoint.id) && same(prior.instance, instance); }))
            list.push_back({endpoint, std::move(instance)});
    };
    for (const auto& endpoint : endpoints)
    {
        std::wstring instance;
        InstalledIngressKind kind = InstalledIngressKind::fxSound;
        const auto hr = inspect(*enumerator.Get(), endpoint, instance, kind);
        result.knownDriverPresent |= hr == S_OK;
        if (hr == S_OK && kind == InstalledIngressKind::vbCable) append(cableRender, endpoint, std::move(instance));
        else if (hr == S_OK && std::none_of(result.entries.begin(), result.entries.end(), [&](const auto& prior)
            { return prior.kind == kind && same(prior.endpoint.id, endpoint.id); }))
            result.entries.push_back({endpoint, std::move(instance), {}, kind});
        else if (FAILED(hr)) ++result.unavailable;
    }
    for (const auto& endpoint : capture)
    {
        std::wstring instance;
        InstalledIngressKind kind = InstalledIngressKind::fxSound;
        const auto hr = inspect(*enumerator.Get(), endpoint, instance, kind);
        result.knownDriverPresent |= hr == S_OK && kind == InstalledIngressKind::vbCable;
        if (hr == S_OK && kind == InstalledIngressKind::vbCable) append(cableCapture, endpoint, std::move(instance));
        else if (FAILED(hr)) ++result.unavailable;
    }
    for (const auto& render : cableRender)
    {
        const Identified* receiver = nullptr;
        size_t matches = 0;
        for (const auto& candidate : cableCapture) if (same(candidate.instance, render.instance))
        { receiver = &candidate; ++matches; }
        // Two render pins are separate user choices, never a preferred pin.
        // Multiple capture receivers on one instance are ambiguous: do not
        // build a Cartesian product or infer a route from friendly names.
        if (matches != 1 || !receiver || same(receiver->endpoint.id, render.endpoint.id))
        {
            result.entries.push_back({render.endpoint, render.instance, {}, InstalledIngressKind::vbCableLoopback});
            continue;
        }
        if (std::none_of(result.entries.begin(), result.entries.end(), [&](const auto& prior)
            { return prior.kind == InstalledIngressKind::vbCable && same(prior.instanceId, render.instance)
                && same(prior.endpoint.id, receiver->endpoint.id) && same(prior.playback.id, render.endpoint.id); }))
            result.entries.push_back({receiver->endpoint, render.instance, render.endpoint, InstalledIngressKind::vbCable});
    }
    if (result.entries.empty() && !result.knownDriverPresent)
    {
        const auto presence = queryKnownIngressDrivers();
        result.knownDriverPresent = presence == S_OK;
        if (FAILED(presence)) ++result.unavailable;
    }
    return result;
}
}
