#include "EndpointCatalog.h"
#include "EndpointPeriods.h"
#include "SharedTransport.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "WasapiFormat.h"
#include "WasapiRaw.h"
#include "WasapiRenderBuffer.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <setupapi.h>
#include <wrl/client.h>
#include <initguid.h>
#include <devpkey.h>
#include <wdmguid.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>

namespace aura
{
using Microsoft::WRL::ComPtr;
namespace
{
struct Apartment
{
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT error = initialized == RPC_E_CHANGED_MODE ? S_OK : initialized;
    ~Apartment() { if (SUCCEEDED(initialized)) CoUninitialize(); }
};
struct Event
{
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Event() { if (handle) CloseHandle(handle); }
};
HRESULT activateRenderClient(const std::wstring& id, ComPtr<IAudioClient>& client)
{
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device; ComPtr<IMMEndpoint> endpoint;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(hr = enumerator->GetDevice(id.c_str(), &device))
        || FAILED(hr = device.As(&endpoint))) return hr;
    EDataFlow flow = eAll; DWORD state = 0;
    if (FAILED(hr = endpoint->GetDataFlow(&flow)) || FAILED(hr = device->GetState(&state))) return hr;
    if (flow != eRender || !(state & DEVICE_STATE_ACTIVE)) return AUDCLNT_E_DEVICE_INVALIDATED;
    return device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(client.GetAddressOf()));
}
HRESULT selectOutputFormat(IAudioClient& client, bool exclusive, uint32_t sampleRate,
    OutputSampleFormat requested, WAVEFORMATEXTENSIBLE& wave, PcmCodec::Format& pcm)
{
    const auto mode = exclusive ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED;
    return selectOutputWaveFormat(sampleRate, requested, exclusive, wave, pcm, [&](const WAVEFORMATEX* format)
    {
        WAVEFORMATEX* closest = nullptr;
        const auto hr = client.IsFormatSupported(mode, format, exclusive ? nullptr : &closest);
        CoTaskMemFree(closest);
        return hr;
    });
}
// Some USB audio drivers expose the render filter through a separate audio
// enumerator. Never classify it from a friendly name, or by walking arbitrary
// ancestors. Require a present, direct USB parent of this exact adapter.
bool hasUsbAudioParent(HDEVINFO devices, SP_DEVINFO_DATA& adapter)
{
    std::array<wchar_t, 256> id{};
    DEVPROPTYPE type{};
    DWORD bytes = 0;
    if (!SetupDiGetDevicePropertyW(devices, &adapter, &DEVPKEY_Device_Parent, &type,
            reinterpret_cast<BYTE*>(id.data()), DWORD(sizeof(id)), &bytes, 0)
        || type != DEVPROP_TYPE_STRING || bytes < 2 * sizeof(wchar_t)
        || bytes > sizeof(id) || bytes % sizeof(wchar_t) || id[bytes / sizeof(wchar_t) - 1] != L'\0'
        || std::wcslen(id.data()) != bytes / sizeof(wchar_t) - 1) return false;
    SP_DEVINFO_DATA parent{};
    parent.cbSize = sizeof(parent);
    if (!SetupDiOpenDeviceInfoW(devices, id.data(), nullptr, 0, &parent) || parent.DevInst == adapter.DevInst)
        return false;
    DEVPROP_BOOLEAN present{};
    GUID bus{};
    return SetupDiGetDevicePropertyW(devices, &parent, &DEVPKEY_Device_IsPresent, &type,
               reinterpret_cast<BYTE*>(&present), DWORD(sizeof(present)), &bytes, 0)
        && type == DEVPROP_TYPE_BOOLEAN && bytes == sizeof(present) && present == DEVPROP_TRUE
        && SetupDiGetDevicePropertyW(devices, &parent, &DEVPKEY_Device_BusTypeGuid, &type,
               reinterpret_cast<BYTE*>(&bus), DWORD(sizeof(bus)), &bytes, 0)
        && type == DEVPROP_TYPE_GUID && bytes == sizeof(bus) && IsEqualGUID(bus, GUID_BUS_TYPE_USB);
}
bool hardwareRenderAdapter(IMMDeviceEnumerator& enumerator, IMMDevice& device, HDEVINFO devices)
{
    ComPtr<IDeviceTopology> topology;
    if (FAILED(device.Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(topology.GetAddressOf())))) return false;
    UINT count = 0;
    if (FAILED(topology->GetConnectorCount(&count)) || count != 1) return false;
    ComPtr<IConnector> connector;
    if (FAILED(topology->GetConnector(0, &connector))) return false;
    LPWSTR filterId = nullptr;
    const auto connected = connector->GetDeviceIdConnectedTo(&filterId);
    ComPtr<IMMDevice> filter;
    const auto opened = SUCCEEDED(connected) && filterId ? enumerator.GetDevice(filterId, &filter) : E_FAIL;
    CoTaskMemFree(filterId);
    ComPtr<IPropertyStore> properties;
    if (FAILED(opened) || FAILED(filter->OpenPropertyStore(STGM_READ, &properties))) return false;
    PROPVARIANT instance{};
    SP_DEVINFO_DATA node{}; node.cbSize = sizeof(node);
    const bool found = SUCCEEDED(properties->GetValue(PKEY_Device_InstanceId, &instance))
        && instance.vt == VT_LPWSTR && instance.pwszVal && *instance.pwszVal
        && SetupDiOpenDeviceInfoW(devices, instance.pwszVal, nullptr, 0, &node);
    PropVariantClear(&instance);
    if (!found) return false;
    std::array<wchar_t, 32> bus{}; DWORD type = 0, size = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(devices, &node, SPDRP_ENUMERATOR_NAME, &type,
        reinterpret_cast<BYTE*>(bus.data()), DWORD(sizeof(bus)), &size) || type != REG_SZ
        || size < sizeof(wchar_t) || size > sizeof(bus) || size % sizeof(wchar_t)
        || bus[size / sizeof(wchar_t) - 1] != L'\0'
        || std::wcslen(bus.data()) != size / sizeof(wchar_t) - 1) return false;
    if (_wcsicmp(bus.data(), L"TUSBAUDIO_ENUM") == 0) return hasUsbAudioParent(devices, node);
    // This is a positive hint for the picker. Other stacks remain selectable.
    constexpr const wchar_t* hardwareBuses[]{L"HDAUDIO", L"INTELAUDIO", L"USB", L"PCI", L"BTHENUM", L"BTHHFENUM"};
    return std::any_of(std::begin(hardwareBuses), std::end(hardwareBuses),
        [&](const wchar_t* candidate) { return _wcsicmp(bus.data(), candidate) == 0; });
}
int32_t listEndpoints(std::vector<AudioEndpoint>& result, EndpointFlow selectedFlow, bool inspectRenderAdapters = false)
{
    result.clear(); Apartment apartment;
    if (FAILED(apartment.error)) return apartment.error;
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDeviceCollection> collection;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(hr = enumerator->EnumAudioEndpoints(selectedFlow == EndpointFlow::capture ? eCapture : eRender,
            DEVICE_STATE_ACTIVE, &collection))) return hr;
    UINT count = 0;
    if (FAILED(hr = collection->GetCount(&count))) return hr;
    if (count > 1024) return E_BOUNDS;
    struct DeviceInfoSet
    {
        HDEVINFO handle;
        ~DeviceInfoSet() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
    } devices{inspectRenderAdapters ? SetupDiCreateDeviceInfoList(nullptr, nullptr) : INVALID_HANDLE_VALUE};
    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IMMDevice> device; ComPtr<IPropertyStore> properties; LPWSTR id = nullptr;
        if (FAILED(hr = collection->Item(i, &device)) || FAILED(hr = device->GetId(&id))) return hr;
        AudioEndpoint endpoint; endpoint.id = id; endpoint.flow = selectedFlow; CoTaskMemFree(id);
        PROPVARIANT name{}; PropVariantInit(&name);
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties))
            && SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR)
            endpoint.name = name.pwszVal;
        PropVariantClear(&name);
        if (endpoint.name.empty()) endpoint.name = selectedFlow == EndpointFlow::capture ? L"Unnamed input" : L"Unnamed output";
        if (devices.handle != INVALID_HANDLE_VALUE)
            endpoint.hardwareBacked = hardwareRenderAdapter(*enumerator.Get(), *device.Get(), devices.handle);
        result.push_back(std::move(endpoint));
    }
    return S_OK;
}
}
int32_t listRenderEndpoints(std::vector<RenderEndpoint>& result) { return listEndpoints(result, EndpointFlow::render); }
int32_t listRenderEndpointsWithBusInfo(std::vector<RenderEndpoint>& result) { return listEndpoints(result, EndpointFlow::render, true); }
int32_t listCaptureEndpoints(std::vector<AudioEndpoint>& result) { return listEndpoints(result, EndpointFlow::capture); }
DefaultRenderEndpoints queryDefaultRenderEndpoints()
{
    DefaultRenderEndpoints result; Apartment apartment;
    ComPtr<IMMDeviceEnumerator> enumerator;
    const HRESULT initialized = FAILED(apartment.error) ? apartment.error
        : CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(initialized)) { for (auto& role : result) role.error = initialized; return result; }
    constexpr std::array<ERole, 3> roles{eConsole, eMultimedia, eCommunications};
    for (size_t i = 0; i < roles.size(); ++i)
    {
        ComPtr<IMMDevice> device; LPWSTR id = nullptr;
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, roles[i], &device);
        if (SUCCEEDED(hr)) hr = device->GetId(&id);
        if (SUCCEEDED(hr) && id && *id) { result[i].id = id; result[i].available = true; }
        else if (SUCCEEDED(hr)) hr = E_UNEXPECTED;
        if (id) CoTaskMemFree(id);
        result[i].error = hr;
    }
    return result;
}
EndpointAudioSessions queryEndpointAudioSessions(const std::wstring& id)
{
    EndpointAudioSessions result; result.endpointId = id;
    Apartment apartment;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    if (FAILED(apartment.error)) return fail(apartment.error);
    if (id.empty()) return fail(E_INVALIDARG);
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    ComPtr<IMMEndpoint> endpoint; ComPtr<IAudioSessionManager2> manager;
    ComPtr<IAudioSessionEnumerator> sessions;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(hr = enumerator->GetDevice(id.c_str(), &device))
        || FAILED(hr = device.As(&endpoint))) return fail(hr);
    EDataFlow flow = eAll; DWORD deviceState = 0;
    if (FAILED(hr = endpoint->GetDataFlow(&flow)) || FAILED(hr = device->GetState(&deviceState))) return fail(hr);
    if (flow != eRender || !(deviceState & DEVICE_STATE_ACTIVE)) return fail(AUDCLNT_E_DEVICE_INVALIDATED);
    if (FAILED(hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(manager.GetAddressOf())))
        || FAILED(hr = manager->GetSessionEnumerator(&sessions))) return fail(hr);
    int count = 0;
    if (FAILED(hr = sessions->GetCount(&count))) return fail(hr);
    if (count < 0) return fail(E_UNEXPECTED);
    constexpr int maximumSessions = 128;
    result.truncated = count > maximumSessions;
    for (int index = 0; index < std::min(count, maximumSessions); ++index)
    {
        EndpointAudioSession entry;
        ComPtr<IAudioSessionControl> control; ComPtr<IAudioSessionControl2> detail;
        hr = sessions->GetSession(index, &control);
        if (FAILED(hr)) { entry.error = hr; result.sessions.push_back(entry); continue; }
        AudioSessionState state = AudioSessionStateInactive;
        hr = control->GetState(&state);
        if (FAILED(hr)) entry.error = hr;
        else if (state >= AudioSessionStateInactive && state <= AudioSessionStateExpired) entry.state = int32_t(state);
        else entry.error = E_UNEXPECTED;
        hr = control.As(&detail);
        if (FAILED(hr)) entry.processError = hr;
        else
        {
            entry.systemSounds = detail->IsSystemSoundsSession() == S_OK;
            DWORD pid = 0; hr = detail->GetProcessId(&pid);
            if (FAILED(hr)) entry.processError = hr;
            else
            {
                entry.processId = pid;
                // Documented success code is absent from some SDK headers.
                constexpr HRESULT noSingleProcess = AUDCLNT_SUCCESS(0x00d);
                entry.multipleProcesses = hr == noSingleProcess;
                if (pid && !entry.systemSounds)
                {
                    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    if (process)
                    {
                        std::array<wchar_t, 32768> path{}; DWORD length = DWORD(path.size());
                        if (QueryFullProcessImageNameW(process, 0, path.data(), &length))
                        {
                            std::wstring name(path.data(), length);
                            const auto slash = name.find_last_of(L"\\/");
                            entry.processName = name.substr(slash == std::wstring::npos ? 0 : slash + 1, 256);
                        }
                        CloseHandle(process);
                    }
                }
            }
        }
        ComPtr<ISimpleAudioVolume> volume;
        hr = control.As(&volume);
        entry.volumeError = entry.muteError = hr;
        if (SUCCEEDED(hr))
        {
            float scalar = 0;
            hr = volume->GetMasterVolume(&scalar);
            entry.volumeError = hr;
            entry.volumeAvailable = hr == S_OK && std::isfinite(scalar) && scalar >= 0 && scalar <= 1;
            if (entry.volumeAvailable) entry.volumeScalar = scalar;
            else if (hr == S_OK) entry.volumeError = E_UNEXPECTED;
            BOOL muted = FALSE;
            hr = volume->GetMute(&muted); entry.muteError = hr;
            entry.muteAvailable = hr == S_OK;
            if (entry.muteAvailable) entry.muted = muted != FALSE;
        }
        result.sessions.push_back(std::move(entry));
    }
    result.available = true;
    return result;
}
EndpointVolume queryEndpointVolume(const std::wstring& id, EndpointFlow selectedFlow)
{
    EndpointVolume result; result.endpointId = id; Apartment apartment;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    if (FAILED(apartment.error)) return fail(apartment.error);
    if (id.empty() || (selectedFlow != EndpointFlow::render && selectedFlow != EndpointFlow::capture)) return fail(E_INVALIDARG);
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    ComPtr<IMMEndpoint> endpoint; ComPtr<IAudioEndpointVolume> volume;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(hr = enumerator->GetDevice(id.c_str(), &device))
        || FAILED(hr = device.As(&endpoint))) return fail(hr);
    EDataFlow flow = eAll; DWORD state = 0;
    if (FAILED(hr = endpoint->GetDataFlow(&flow)) || FAILED(hr = device->GetState(&state))) return fail(hr);
    if (flow != (selectedFlow == EndpointFlow::capture ? eCapture : eRender) || !(state & DEVICE_STATE_ACTIVE))
        return fail(AUDCLNT_E_DEVICE_INVALIDATED);
    if (FAILED(hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(volume.GetAddressOf())))) return fail(hr);
    BOOL muted = FALSE;
    if (FAILED(hr = volume->GetMasterVolumeLevelScalar(&result.scalar))
        || FAILED(hr = volume->GetMute(&muted))) return fail(hr);
    if (!std::isfinite(result.scalar) || result.scalar < 0 || result.scalar > 1) return fail(E_UNEXPECTED);
    result.muted = muted != FALSE; result.available = true;
    hr = volume->GetMasterVolumeLevel(&result.decibels);
    result.decibelsError = hr;
    result.decibelsAvailable = SUCCEEDED(hr) && std::isfinite(result.decibels);
    if (SUCCEEDED(hr) && !result.decibelsAvailable) result.decibelsError = E_UNEXPECTED;
    DWORD hardware = 0; hr = volume->QueryHardwareSupport(&hardware);
    result.hardwareError = hr; result.hardwareAvailable = SUCCEEDED(hr);
    if (result.hardwareAvailable) result.hardwareSupport = hardware;
    return result;
}
static InputOptions queryInputOptionsForMode(const std::wstring& id, EndpointFlow selectedFlow,
    bool exclusive, uint32_t sampleRate, bool pcm24In32, bool stereoDownmix = false)
{
    InputOptions result; result.sampleRate = sampleRate; Apartment apartment;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    HRESULT hr = apartment.error;
    if (FAILED(hr)) return fail(hr);
    if (id.empty() || (selectedFlow != EndpointFlow::render && selectedFlow != EndpointFlow::capture)
        || (exclusive && selectedFlow != EndpointFlow::capture)
        || (sampleRate && !transport::supportedSampleRate(sampleRate))) return fail(E_INVALIDARG);
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    ComPtr<IMMEndpoint> endpoint; ComPtr<IAudioClient> client;
    if (FAILED(hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))
        || FAILED(hr = enumerator->GetDevice(id.c_str(), &device)) || FAILED(hr = device.As(&endpoint))) return fail(hr);
    EDataFlow flow = eAll; DWORD state = 0;
    if (FAILED(hr = endpoint->GetDataFlow(&flow)) || FAILED(hr = device->GetState(&state))) return fail(hr);
    if (flow != (selectedFlow == EndpointFlow::capture ? eCapture : eRender) || !(state & DEVICE_STATE_ACTIVE))
        return fail(AUDCLNT_E_DEVICE_INVALIDATED);
    // A float engine format does not describe the representation between the
    // shared engine and device. Read that separately, without writing properties.
    ComPtr<IPropertyStore> properties;
    auto& deviceFormat = result.deviceFormat;
    HRESULT metadataHr = device->OpenPropertyStore(STGM_READ, &properties);
    if (SUCCEEDED(metadataHr))
    {
        PROPVARIANT value; PropVariantInit(&value);
        // SDK mmdeviceapi.h PKEY_AudioEngine_DeviceFormat. Keep the key local
        // so every RouteProcess consumer does not need a global GUID definition.
        constexpr PROPERTYKEY deviceFormatKey{{0xf19f064d, 0x082c, 0x4e27,
            {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};
        metadataHr = properties->GetValue(deviceFormatKey, &value);
        if (SUCCEEDED(metadataHr))
        {
            metadataHr = AUDCLNT_E_UNSUPPORTED_FORMAT;
            if (value.vt == VT_BLOB && value.blob.pBlobData && value.blob.cbSize >= sizeof(WAVEFORMATEX))
            {
                WAVEFORMATEXTENSIBLE wave{};
                std::memcpy(&wave, value.blob.pBlobData, std::min<size_t>(value.blob.cbSize, sizeof(wave)));
                PcmCodec::Format format;
                if (size_t(wave.Format.cbSize) + sizeof(WAVEFORMATEX) <= value.blob.cbSize
                    && decodeWaveFormat(&wave.Format, format))
                {
                    deviceFormat.sampleRate = format.sampleRate; deviceFormat.channels = format.channels;
                    deviceFormat.containerBits = format.containerBits; deviceFormat.validBits = format.validBits;
                    deviceFormat.floatingPoint = format.type == PcmCodec::Type::float32;
                    deviceFormat.available = true; metadataHr = S_OK;
                }
            }
        }
        PropVariantClear(&value);
    }
    deviceFormat.error = metadataHr;
    if (FAILED(hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())))) return fail(hr);
    WAVEFORMATEX* mix = nullptr;
    if ((!exclusive || !sampleRate) && FAILED(hr = client->GetMixFormat(&mix))) return fail(hr);
    if ((!exclusive || !sampleRate) && !mix) return fail(E_UNEXPECTED);
    PcmCodec::Format format;
    bool accepted = false;
    if (exclusive)
    {
        WAVEFORMATEXTENSIBLE wave{};
        hr = selectExclusiveCaptureWaveFormat(sampleRate, mix, pcm24In32, wave, format,
            [&](const WAVEFORMATEX* requested)
            { return client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, requested, nullptr); });
        accepted = hr == S_OK;
    }
    else
    {
        result.sampleRate = mix->nSamplesPerSec; result.channels = mix->nChannels; result.containerBits = mix->wBitsPerSample;
        accepted = decodeWaveFormat(mix, format, stereoDownmix ? PcmCodec::DecodePolicy::surroundToStereo : PcmCodec::DecodePolicy::stereoOnly);
        if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize == 22)
            result.channelMask = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mix)->dwChannelMask;
        if (!accepted && !stereoDownmix && result.channels > 2)
        {
            PcmCodec::Format candidate;
            result.stereoDownmixAvailable = decodeWaveFormat(mix, candidate, PcmCodec::DecodePolicy::surroundToStereo)
                && transport::supportedSampleRate(candidate.sampleRate);
        }
        hr = accepted ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    CoTaskMemFree(mix);
    if (!accepted) return fail(hr);
    if (!transport::supportedSampleRate(format.sampleRate)) return fail(AUDCLNT_E_UNSUPPORTED_FORMAT);
    result.sampleRate = format.sampleRate; result.channels = format.channels; result.containerBits = format.containerBits;
    result.validBits = format.validBits; result.floatingPoint = format.type == PcmCodec::Type::float32;
    result.supported = true; result.channelMask = format.channelMask;
    result.stereoDownmix = stereoDownmix && format.channels > 2;
    return result; // Format readiness only; never proves Initialize, capture or silent routing.
}
InputOptions queryInputOptions(const std::wstring& id, EndpointFlow selectedFlow)
{ return queryInputOptionsForMode(id, selectedFlow, false, 0, false); }
InputOptions queryStereoDownmixInputOptions(const std::wstring& id, EndpointFlow selectedFlow)
{ return queryInputOptionsForMode(id, selectedFlow, false, 0, false, true); }
InputOptions queryExclusiveInputOptions(const std::wstring& id, uint32_t sampleRate, bool pcm24In32)
{ return queryInputOptionsForMode(id, EndpointFlow::capture, true, sampleRate, pcm24In32); }
OutputMixRate queryOutputMixRate(const std::wstring& id)
{
    OutputMixRate result; Apartment apartment;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    if (FAILED(apartment.error)) return fail(apartment.error);
    if (id.empty()) return fail(E_INVALIDARG);
    ComPtr<IAudioClient> client;
    HRESULT hr = activateRenderClient(id, client);
    if (FAILED(hr)) return fail(hr);
    WAVEFORMATEX* mix = nullptr;
    if (FAILED(hr = client->GetMixFormat(&mix))) return fail(hr);
    if (!mix) return fail(E_UNEXPECTED);
    const bool accepted = readOutputMixSampleRate(mix, result.sampleRate);
    CoTaskMemFree(mix);
    if (!accepted) return fail(AUDCLNT_E_UNSUPPORTED_FORMAT);
    result.available = true;
    return result;
}
namespace
{
HRESULT openOutputOptionQuery(const std::wstring& id, bool exclusive, bool raw,
    OutputSampleFormat requestedFormat, ComPtr<IAudioClient>& client)
{
    if (id.empty() || (raw && exclusive) || !validOutputSampleFormat(requestedFormat)) return E_INVALIDARG;
    const auto hr = activateRenderClient(id, client);
    return FAILED(hr) ? hr : configureRawOutput(*client.Get(), exclusive, raw);
}
struct DevicePeriodSnapshot
{
    REFERENCE_TIME normal = 0, minimum = 0;
    bool read = false;
};
OutputOptions readOutputOptions(const ComPtr<IAudioClient>& client, HRESULT setup,
    bool exclusive, uint32_t sampleRate, bool raw, OutputSampleFormat requestedFormat,
    DevicePeriodSnapshot& devicePeriods)
{
    OutputOptions result; result.exclusive = exclusive; result.raw = raw; result.sampleRate = sampleRate;
    result.requestedFormat = requestedFormat;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    if (FAILED(setup)) return fail(setup);
    WAVEFORMATEXTENSIBLE wave{};
    PcmCodec::Format pcm;
    HRESULT hr = selectOutputFormat(*client.Get(), exclusive, sampleRate, requestedFormat, wave, pcm);
    if (FAILED(hr)) return fail(hr);
    result.containerBits = pcm.containerBits;
    result.validBits = pcm.validBits;
    result.floatingPoint = pcm.type == PcmCodec::Type::float32;
    if (!exclusive)
    {
        ComPtr<IAudioClient3> lowLatency;
        if (FAILED(hr = client.As(&lowLatency)) || FAILED(hr = lowLatency->GetSharedModeEnginePeriod(&wave.Format,
            &result.defaultFrames, &result.fundamentalFrames, &result.minimumFrames, &result.maximumFrames))) return fail(hr);
        if (!result.fundamentalFrames || !result.minimumFrames || result.maximumFrames < result.minimumFrames) return fail(E_INVALIDARG);
        result.periods = sharedPeriods(result.fundamentalFrames, result.minimumFrames, result.maximumFrames);
    }
    else
    {
        // GetDevicePeriod is endpoint-wide. Convert the same time interval
        // to frames independently at each admitted sample rate.
        if (!devicePeriods.read)
        {
            if (FAILED(hr = client->GetDevicePeriod(&devicePeriods.normal, &devicePeriods.minimum))) return fail(hr);
            devicePeriods.read = true;
        }
        if (!deviceTimeFrames(devicePeriods.minimum, sampleRate, result.minimumFrames)
            || !deviceTimeFrames(devicePeriods.normal, sampleRate, result.defaultFrames)) return fail(E_INVALIDARG);
        result.maximumFrames = 8192;
        result.periods = exclusivePeriods(result.minimumFrames, result.defaultFrames, sampleRate);
    }
    result.supported = !result.periods.empty();
    if (!result.supported) result.error = AUDCLNT_E_INVALID_DEVICE_PERIOD;
    return result;
}
}
OutputOptions queryOutputOptions(const std::wstring& id, bool exclusive, uint32_t sampleRate, bool raw, OutputSampleFormat requestedFormat)
{
    Apartment apartment;
    ComPtr<IAudioClient> client;
    HRESULT setup = apartment.error;
    if (SUCCEEDED(setup))
        setup = transport::supportedSampleRate(sampleRate) ? openOutputOptionQuery(id, exclusive, raw, requestedFormat, client) : E_INVALIDARG;
    DevicePeriodSnapshot devicePeriods;
    return readOutputOptions(client, setup, exclusive, sampleRate, raw, requestedFormat, devicePeriods);
}
std::vector<OutputOptions> queryOutputRates(const std::wstring& id, bool exclusive, bool raw,
    OutputSampleFormat requestedFormat, const std::atomic<bool>* cancelled)
{
    const auto isCancelled = [&] { return cancelled && cancelled->load(std::memory_order_relaxed); };
    if (isCancelled()) return {};
    Apartment apartment;
    ComPtr<IAudioClient> client;
    const HRESULT setup = FAILED(apartment.error) ? apartment.error : openOutputOptionQuery(id, exclusive, raw, requestedFormat, client);
    // This client stays uninitialized and uses the same stream properties for
    // the entire scan. Shared mode still queries periods for each format.
    std::vector<OutputOptions> result;
    result.reserve(audioSampleRates.size());
    DevicePeriodSnapshot devicePeriods;
    for (uint32_t rate : audioSampleRates)
    {
        if (isCancelled()) return {};
        result.push_back(readOutputOptions(client, setup, exclusive, rate, raw, requestedFormat, devicePeriods));
    }
    if (isCancelled()) return {};
    return result;
}
OutputCapacity queryOutputCapacity(const std::wstring& id, bool exclusive, bool raw,
    uint32_t sampleRate, uint32_t periodFrames, OutputSampleFormat requestedFormat)
{
    OutputCapacity result;
    result.endpointId = id; result.exclusive = exclusive; result.raw = raw;
    result.sampleRate = sampleRate; result.requestedPeriodFrames = periodFrames;
    result.requestedFormat = requestedFormat;
    auto fail = [&](HRESULT error) { result.error = error; return result; };
    if (id.empty() || (raw && exclusive) || !transport::supportedSampleRate(sampleRate)
        || !periodFrames || periodFrames > 8192 || !validOutputSampleFormat(requestedFormat)) return fail(E_INVALIDARG);
    Apartment apartment;
    if (FAILED(apartment.error)) return fail(apartment.error);
    // Destruction order matters: every client reference is released before the
    // event is closed, and before the COM apartment is uninitialized.
    Event event;
    if (!event.handle) return fail(HRESULT_FROM_WIN32(GetLastError()));
    ComPtr<IAudioClient> client;
    HRESULT hr = activateRenderClient(id, client);
    if (FAILED(hr) || FAILED(hr = configureRawOutput(*client.Get(), exclusive, raw))) return fail(hr);
    WAVEFORMATEXTENSIBLE wave{};
    PcmCodec::Format pcm;
    if (FAILED(hr = selectOutputFormat(*client.Get(), exclusive, sampleRate, requestedFormat, wave, pcm))) return fail(hr);
    if (exclusive)
    {
        // Preparation may reserve a device even without Start. Refuse a known
        // active session or an unreadable snapshot before trying to reserve it.
        // Session enumeration is point-in-time, not an exclusive-use lock.
        const auto initializeIfIdle = [&](REFERENCE_TIME period) -> HRESULT
        {
            const auto sessions = queryEndpointAudioSessions(id);
            if (std::any_of(sessions.sessions.begin(), sessions.sessions.end(), [](const auto& session)
                { return session.state == AudioSessionStateActive; }))
                return AUDCLNT_E_DEVICE_IN_USE;
            if (sessions.error) return sessions.error;
            if (!sessions.available || sessions.truncated
                || std::any_of(sessions.sessions.begin(), sessions.sessions.end(), [](const auto& session)
                    { return session.error || session.state < 0; }))
                return HRESULT_FROM_WIN32(ERROR_NOT_READY);
            return client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                period, period, &wave.Format, nullptr);
        };
        auto period = static_cast<REFERENCE_TIME>(std::llround(1e7 * periodFrames / sampleRate));
        hr = initializeIfIdle(period);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
        {
            UINT32 aligned = 0;
            if (FAILED(hr = client->GetBufferSize(&aligned))) return fail(hr);
            period = static_cast<REFERENCE_TIME>(std::llround(1e7 * aligned / sampleRate));
            client.Reset();
            if (FAILED(hr = activateRenderClient(id, client))) return fail(hr);
            hr = initializeIfIdle(period);
        }
    }
    else
    {
        ComPtr<IAudioClient3> lowLatency;
        if (FAILED(hr = client.As(&lowLatency))) return fail(hr);
        UINT32 defaultPeriod = 0, fundamental = 0, minimum = 0, maximum = 0;
        if (FAILED(hr = lowLatency->GetSharedModeEnginePeriod(&wave.Format,
                &defaultPeriod, &fundamental, &minimum, &maximum))) return fail(hr);
        if (!fundamental || periodFrames % fundamental || periodFrames < minimum || periodFrames > maximum)
            return fail(AUDCLNT_E_INVALID_DEVICE_PERIOD);
        hr = lowLatency->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            periodFrames, &wave.Format, nullptr);
    }
    if (FAILED(hr) || FAILED(hr = client->SetEventHandle(event.handle))) return fail(hr);
    if (FAILED(hr = client->GetBufferSize(&result.bufferFrames))) return fail(hr);
    result.actualPeriodFrames = exclusive ? result.bufferFrames : periodFrames;
    if (!planWasapiRenderBuffer(exclusive, periodFrames, result.bufferFrames).burst) return fail(E_BOUNDS);
    result.validBits = pcm.validBits;
    result.containerBits = pcm.containerBits;
    result.floatingPoint = pcm.type == PcmCodec::Type::float32;
    result.supported = true;
    return result;
}
}
