#include "EndpointTopology.h"
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <propsys.h>
#include <setupapi.h>
#include <devpkey.h>
#include <ks.h>
#include <ksmedia.h>
#include <vector>
#include <wrl/client.h>
#include <sstream>
#include <iomanip>

namespace aura
{
namespace
{
using Microsoft::WRL::ComPtr;
struct Apartment
{
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};
struct File
{
    HANDLE handle;
    ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
std::string utf8(const wchar_t* value)
{
    if (!value || !*value) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<size_t>(size), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, result.data(), size, nullptr, nullptr)) return {};
    result.pop_back(); return result;
}
std::string quote(const std::string& value)
{
    std::ostringstream out; out << '"';
    for (unsigned char c : value)
    {
        if (c == '"' || c == '\\') out << '\\' << static_cast<char>(c);
        else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(c) << std::dec;
        else out << static_cast<char>(c);
    }
    out << '"'; return out.str();
}
std::string guid(const GUID& value)
{
    wchar_t buffer[40]{}; StringFromGUID2(value, buffer, 40); return utf8(buffer);
}
template<class Getter>
void stringField(std::ostream& out, const char* key, Getter get)
{
    LPWSTR value = nullptr; const auto hr = get(&value);
    out << ',' << quote(key) << ":{\"hresult\":" << hr << ",\"value\":";
    if (SUCCEEDED(hr) && value) out << quote(utf8(value)); else out << "null";
    out << '}'; CoTaskMemFree(value);
}
template<class Value, class Getter>
void numberField(std::ostream& out, const char* key, Getter get)
{
    Value value{}; const auto hr = get(&value);
    out << ',' << quote(key) << ":{\"hresult\":" << hr << ",\"value\":";
    if (SUCCEEDED(hr)) out << static_cast<unsigned long>(value); else out << "null";
    out << '}';
}
void part(std::ostream& out, IConnector* connector)
{
    ComPtr<IPart> p; const auto hr = connector->QueryInterface(IID_PPV_ARGS(&p));
    out << "{\"queryHresult\":" << hr;
    if (SUCCEEDED(hr))
    {
        stringField(out, "name", [&](LPWSTR* v) { return p->GetName(v); });
        numberField<UINT>(out, "localId", [&](UINT* v) { return p->GetLocalId(v); });
        stringField(out, "globalId", [&](LPWSTR* v) { return p->GetGlobalId(v); });
        numberField<PartType>(out, "partType", [&](PartType* v) { return p->GetPartType(v); });
        GUID subtype{}; const auto subtypeHr = p->GetSubType(&subtype);
        out << ",\"subtype\":{\"hresult\":" << subtypeHr << ",\"value\":"
            << (SUCCEEDED(subtypeHr) ? quote(guid(subtype)) : "null") << '}';
        ComPtr<IDeviceTopology> topology; const auto topologyHr = p->GetTopologyObject(&topology);
        out << ",\"topologyHresult\":" << topologyHr;
        if (SUCCEEDED(topologyHr))
        {
            stringField(out, "topologyDeviceId", [&](LPWSTR* v) { return topology->GetDeviceId(v); });
            numberField<UINT>(out, "topologyConnectorCount", [&](UINT* v) { return topology->GetConnectorCount(v); });
        }
    }
    out << '}';
}
void connector(std::ostream& out, IConnector* c)
{
    numberField<ConnectorType>(out, "type", [&](ConnectorType* v) { return c->GetType(v); });
    numberField<DataFlow>(out, "dataFlow", [&](DataFlow* v) { return c->GetDataFlow(v); });
    out << ",\"part\":"; part(out, c);
}
bool query(std::ostream& out, const std::wstring& requested)
{
    Apartment apartment;
    out << ",\"apartmentHresult\":" << apartment.result;
    if (FAILED(apartment.result)) return false;
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    out << ",\"enumeratorHresult\":" << hr;
    if (FAILED(hr)) return false;
    hr = enumerator->GetDevice(requested.c_str(), &device);
    out << ",\"getDeviceHresult\":" << hr;
    if (FAILED(hr)) return false;
    stringField(out, "canonicalEndpointId", [&](LPWSTR* v) { return device->GetId(v); });
    DWORD state = 0; hr = device->GetState(&state);
    out << ",\"stateHresult\":" << hr << ",\"deviceState\":" << state;
    if (FAILED(hr) || state != DEVICE_STATE_ACTIVE) return false;
    ComPtr<IMMEndpoint> endpoint; EDataFlow flow = eAll;
    hr = device.As(&endpoint); if (SUCCEEDED(hr)) hr = endpoint->GetDataFlow(&flow);
    out << ",\"flowHresult\":" << hr << ",\"flow\":" << quote(flow == eRender ? "render" : flow == eCapture ? "capture" : "unknown");
    if (FAILED(hr) || flow == eAll) return false;
    ComPtr<IPropertyStore> store; hr = device->OpenPropertyStore(STGM_READ, &store);
    out << ",\"propertyStoreHresult\":" << hr;
    if (SUCCEEDED(hr))
    {
        PROPVARIANT association; PropVariantInit(&association);
        const auto associationHr = store->GetValue(PKEY_AudioEndpoint_Association, &association);
        out << ",\"endpointAssociation\":{\"hresult\":" << associationHr << ",\"variantType\":" << association.vt << ",\"value\":";
        if (SUCCEEDED(associationHr) && association.vt == VT_LPWSTR && association.pwszVal) out << quote(utf8(association.pwszVal));
        else if (SUCCEEDED(associationHr) && association.vt == VT_CLSID && association.puuid) out << quote(guid(*association.puuid));
        else out << "null";
        out << '}'; PropVariantClear(&association);
    }
    ComPtr<IDeviceTopology> topology;
    hr = device->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(topology.GetAddressOf()));
    out << ",\"topologyActivationHresult\":" << hr;
    if (FAILED(hr)) return false;
    stringField(out, "endpointTopologyId", [&](LPWSTR* v) { return topology->GetDeviceId(v); });
    UINT count = 0; hr = topology->GetConnectorCount(&count);
    out << ",\"connectorCountHresult\":" << hr << ",\"connectorCount\":" << count;
    if (FAILED(hr) || count > 32) return false;
    out << ",\"connectors\":[";
    for (UINT i = 0; i < count; ++i)
    {
        if (i) out << ',';
        ComPtr<IConnector> c; const auto connectorHr = topology->GetConnector(i, &c);
        out << "{\"index\":" << i << ",\"connectorHresult\":" << connectorHr;
        if (SUCCEEDED(connectorHr))
        {
            connector(out, c.Get());
            BOOL connected = FALSE; const auto connectedHr = c->IsConnected(&connected);
            out << ",\"connected\":{\"hresult\":" << connectedHr << ",\"value\":";
            if (SUCCEEDED(connectedHr)) out << (connected ? "true" : "false"); else out << "null";
            out << '}';
            if (SUCCEEDED(connectedHr) && connected)
            {
                stringField(out, "connectedDeviceId", [&](LPWSTR* v) { return c->GetDeviceIdConnectedTo(v); });
                stringField(out, "connectedConnectorId", [&](LPWSTR* v) { return c->GetConnectorIdConnectedTo(v); });
                ComPtr<IConnector> peer; const auto peerHr = c->GetConnectedTo(&peer);
                out << ",\"peer\":{\"queryHresult\":" << peerHr;
                if (SUCCEEDED(peerHr)) connector(out, peer.Get());
                out << '}';
            }
        }
        out << '}';
    }
    out << ']'; return true;
}
}
bool inspectEndpointTopology(const std::wstring& endpointId, const std::wstring& outputFile)
{
    File file{CreateFileW(outputFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return false;
    std::ostringstream out;
    out << "{\"schema\":\"aura-endpoint-topology-v1\",\"readOnly\":true,\"streamsStarted\":false,\"topologyModified\":false,\"requestedEndpointId\":" << quote(utf8(endpointId.c_str()));
    const bool succeeded = query(out, endpointId);
    out << ",\"querySucceeded\":" << (succeeded ? "true" : "false") << '}';
    const auto json = out.str();
    if (json.size() > 1024 * 1024) return false;
    DWORD written = 0;
    const bool saved = WriteFile(file.handle, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) != FALSE && written == json.size();
    return saved && succeeded;
}
bool inspectAudioInterfaces(const std::wstring& instanceId, const std::wstring& outputFile)
{
    File file{CreateFileW(outputFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return false;
    struct DeviceSet
    {
        HDEVINFO handle = SetupDiGetClassDevsW(&KSCATEGORY_AUDIO, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        ~DeviceSet() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
    } devices;
    const DWORD setError = devices.handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    Apartment apartment;
    ComPtr<IMMDeviceEnumerator> enumerator;
    const auto enumeratorHr = FAILED(apartment.result) ? apartment.result
        : CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    std::ostringstream out;
    out << "{\"schema\":\"aura-audio-interfaces-v1\",\"readOnly\":true,\"streamsStarted\":false,\"configurationModified\":false,\"requestedInstanceId\":"
        << quote(utf8(instanceId.c_str())) << ",\"deviceSetError\":" << setError << ",\"enumeratorHresult\":" << enumeratorHr << ",\"interfaces\":[";
    bool complete = false; unsigned matched = 0, failed = 0; DWORD enumerationError = setError;
    if (devices.handle != INVALID_HANDLE_VALUE)
    {
        for (DWORD i = 0; i < 4096; ++i)
        {
            SP_DEVICE_INTERFACE_DATA interfaceData{}; interfaceData.cbSize = sizeof(interfaceData);
            if (!SetupDiEnumDeviceInterfaces(devices.handle, nullptr, &KSCATEGORY_AUDIO, i, &interfaceData))
            {
                enumerationError = GetLastError(); complete = enumerationError == ERROR_NO_MORE_ITEMS; break;
            }
            DWORD needed = 0;
            SetupDiGetDeviceInterfaceDetailW(devices.handle, &interfaceData, nullptr, 0, &needed, nullptr);
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || needed > 1024 * 1024)
            { ++failed; continue; }
            std::vector<unsigned char> detailBytes(needed);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBytes.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            SP_DEVINFO_DATA deviceData{}; deviceData.cbSize = sizeof(deviceData);
            if (!SetupDiGetDeviceInterfaceDetailW(devices.handle, &interfaceData, detail, needed, nullptr, &deviceData))
            { ++failed; continue; }
            wchar_t actualInstance[4096]{};
            if (!SetupDiGetDeviceInstanceIdW(devices.handle, &deviceData, actualInstance, 4096, nullptr))
            { ++failed; continue; }
            if (_wcsicmp(actualInstance, instanceId.c_str()) != 0) continue;
            if (matched++) out << ',';
            DEVPROPTYPE type = 0; DWORD propertySize = 0;
            const BOOL first = SetupDiGetDeviceInterfacePropertyW(devices.handle, &interfaceData, &DEVPKEY_DeviceInterface_ReferenceString,
                &type, nullptr, 0, &propertySize, 0);
            DWORD propertyError = first ? ERROR_SUCCESS : GetLastError();
            std::wstring reference;
            bool valid = false;
            if (propertyError == ERROR_INSUFFICIENT_BUFFER && propertySize >= sizeof(wchar_t) && propertySize <= 65536 && propertySize % sizeof(wchar_t) == 0)
            {
                std::vector<wchar_t> property(propertySize / sizeof(wchar_t), L'\0');
                if (SetupDiGetDeviceInterfacePropertyW(devices.handle, &interfaceData, &DEVPKEY_DeviceInterface_ReferenceString,
                    &type, reinterpret_cast<PBYTE>(property.data()), propertySize, &propertySize, 0))
                {
                    propertyError = ERROR_SUCCESS;
                    if (type == DEVPROP_TYPE_STRING && propertySize >= sizeof(wchar_t) && propertySize <= property.size() * sizeof(wchar_t)
                        && propertySize % sizeof(wchar_t) == 0 && property[propertySize / sizeof(wchar_t) - 1] == L'\0')
                    { reference.assign(property.data(), propertySize / sizeof(wchar_t) - 1); valid = reference.find(L'\0') == std::wstring::npos; }
                }
                else propertyError = GetLastError();
            }
            out << "{\"instanceId\":" << quote(utf8(actualInstance)) << ",\"devicePath\":" << quote(utf8(detail->DevicePath))
                << ",\"flags\":" << interfaceData.Flags << ",\"referenceString\":{\"error\":" << propertyError << ",\"type\":" << type
                << ",\"validString\":" << (valid ? "true" : "false") << ",\"value\":" << (valid ? quote(utf8(reference.c_str())) : "null") << '}';
            ComPtr<IMMDevice> topologyDevice;
            const auto deviceHr = SUCCEEDED(enumeratorHr) ? enumerator->GetDevice(detail->DevicePath, &topologyDevice) : enumeratorHr;
            out << ",\"mmDeviceHresult\":" << deviceHr;
            if (SUCCEEDED(deviceHr)) stringField(out, "canonicalDeviceId", [&](LPWSTR* v) { return topologyDevice->GetId(v); });
            out << '}';
        }
    }
    out << "],\"matchedInterfaces\":" << matched << ",\"failedInterfaceQueries\":" << failed << ",\"enumerationError\":" << enumerationError
        << ",\"enumerationComplete\":" << (complete ? "true" : "false") << '}';
    const auto json = out.str(); if (json.size() > 1024 * 1024) return false;
    DWORD written = 0;
    return WriteFile(file.handle, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) != FALSE && written == json.size()
        && complete && failed == 0 && matched > 0;
}

}
