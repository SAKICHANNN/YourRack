#include "DefaultOutputLease.h"
#include "OwnedExecutableIdentity.h"
#include "SystemRoute.h"
#include <mmdeviceapi.h>
#include <sddl.h>
#include <aclapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <array>
#include <algorithm>
#include <vector>

namespace aura
{
namespace
{
using Microsoft::WRL::ComPtr;
constexpr DWORD startupMs = 10000, freshnessMs = 2000, handbackMs = 10000, outputSwitchMs = 30000;
juce::String u(const char* value) { return juce::String::fromUTF8(value); }
struct Handle
{
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
uint64_t creation(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(process, &c, &e, &k, &u) ? (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime : 0;
}
bool same(const std::wstring& a, const std::wstring& b)
{ return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0; }
juce::String leaseSourceMode(const juce::var& request)
{
    if (!request.hasProperty("sourceMode")) return "capture"; // Existing requests and journals.
    const auto value = request["sourceMode"];
    return value.isString() && (value == juce::var("capture") || value == juce::var("loopback"))
        ? value.toString() : juce::String{};
}
bool leaseEndpointBinding(const juce::String& mode, const std::wstring& source,
    const std::wstring& target, const std::wstring& physical)
{
    if (source.empty() || target.empty() || physical.empty() || same(source, physical) || same(target, physical)) return false;
    return mode == "capture" ? !same(source, target) : mode == "loopback" && same(source, target);
}
bool leaseEntryGateAllowed(const juce::String& mode, bool gated, const juce::var& asio)
{
    // Exclusive WASAPI capture and loopback share the same pre-Initialize gate.
    // Typed ASIO still binds its render bus independently of its native source.
    return !gated || mode != "loopback" || asio.isVoid() || asioSystemEntryLeaseMode(asio) == mode;
}
bool nativeAsioRouteIdentity(const juce::var& value, const juce::var& binding)
{
    if (asioSystemEntrySourceMode(binding) != "asio-input") return true;
    if (!validAsioSystemEntry(binding) || value["sourceMode"] != juce::var("asio-input")
        || !value["sourceId"].isString() || value["sourceId"].toString().isNotEmpty()
        || value["outputBackend"] != juce::var("asio") || !value["outputId"].isString() || value["outputId"].toString().isNotEmpty()
        || !value["asioDriverId"].isString() || !value["asioDriverId"].toString().equalsIgnoreCase(binding["asioDriverId"].toString())
        || !value["outputRate"].isInt() || value["outputRate"] != binding["sampleRate"]
        || !value["actualPeriodFrames"].isInt() || int(value["actualPeriodFrames"]) < 0
        || (int(value["actualPeriodFrames"]) != 0 && value["actualPeriodFrames"] != binding["periodFrames"])) return false;
    for (const auto* key : {"asioLeftChannel", "asioRightChannel", "asioInputLeftChannel", "asioInputRightChannel"})
        if (!value[key].isInt() || juce::int64(value[key]) != juce::int64(binding[key])) return false;
    return true;
}
uint64_t matchingRouteRevision(const juce::var& value, DWORD owner, uint64_t ownerCreated,
    const std::wstring& capture, const std::wstring& physical, const juce::String& sourceMode = "capture", const juce::var& asio = {})
{
    const bool nativeInput = asioSystemEntrySourceMode(asio) == "asio-input";
    const auto routeMode = asio.isVoid() ? sourceMode : asioSystemEntrySourceMode(asio);
    if (!value.isObject() || value["schema"].toString() != "aura-system-route-v1"
        || !(value["ownerPid"].isInt() || value["ownerPid"].isInt64())
        || static_cast<juce::int64>(value["ownerPid"]) != owner || !value["ownerCreated"].isString()
        || value["ownerCreated"].toString() != juce::String(ownerCreated)
        || !value["sourceMode"].isString() || value["sourceMode"].toString() != routeMode
        || (sourceMode != "capture" && sourceMode != "loopback") || !value["sourceId"].isString() || !value["outputId"].isString()
        || (nativeInput ? value["sourceId"].toString().isNotEmpty() : !same(value["sourceId"].toString().toWideCharPointer(), capture))
        || (asio.isVoid() ? (!same(value["outputId"].toString().toWideCharPointer(), physical)
            || value["outputBackend"].toString() == "asio" || value.hasProperty("asioSystemEntry"))
            : (sourceMode != asioSystemEntryLeaseMode(asio) || value["outputBackend"].toString() != "asio" || value["outputId"].toString().isNotEmpty()
                || !sameAsioSystemEntry(asio, value["asioSystemEntry"])
                || !nativeAsioRouteIdentity(value, asio)
                || !same(asio["fallbackRenderId"].toString().toWideCharPointer(), physical)
                || !same(asio["captureId"].toString().toWideCharPointer(), capture)
                || !value["asioDriverId"].isString() || !value["asioDriverId"].toString().equalsIgnoreCase(asio["asioDriverId"].toString())
                || !value["asioLeftChannel"].isInt() || !value["asioRightChannel"].isInt()
                || juce::int64(value["asioLeftChannel"]) != juce::int64(asio["asioLeftChannel"])
                || juce::int64(value["asioRightChannel"]) != juce::int64(asio["asioRightChannel"])))
        || !(value["revision"].isInt() || value["revision"].isInt64())
        || static_cast<juce::int64>(value["revision"]) <= 0) return 0;
    return uint64_t(static_cast<juce::int64>(value["revision"]));
}
struct RouteReleaseReceiptState
{
    uint64_t revision = 0;
    bool released = false, regressed = false;
};
bool routeReleaseReceipt(const juce::var& value, DWORD owner, uint64_t ownerCreated,
    const std::wstring& capture, const std::wstring& physical, RouteReleaseReceiptState& state,
    const juce::String& sourceMode = "capture", const juce::var& asio = {})
{
    const auto next = matchingRouteRevision(value, owner, ownerCreated, capture, physical, sourceMode, asio);
    if (!next) return false;
    if (next < state.revision) { state.regressed |= state.released; return false; }
    // Track a newer unreleased record too: an older release cannot then be
    // replayed between the two Windows role writes. Once release was observed,
    // a reverted/missing flag invalidates status-based permission permanently.
    state.revision = next;
    const bool released = value["backendStopCompleted"].isBool() && bool(value["backendStopCompleted"]);
    state.regressed |= state.released && !released;
    state.released |= released;
    return released && !state.regressed;
}
bool text(const juce::var& value)
{
    if (!value.isString() || value.toString().isEmpty() || value.toString().length() > 32700) return false;
    for (auto c : value.toString()) if (c < 32) return false;
    return true;
}
std::wstring quote(const juce::String& argument)
{
    std::wstring result = L"\""; size_t slashes = 0;
    for (const wchar_t c : std::wstring(argument.toWideCharPointer()))
    {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\'); result += c; slashes = 0;
    }
    result.append(slashes * 2, L'\\'); result += L'"'; return result;
}
bool writeJson(const juce::File& path, const juce::var& value, bool immutable)
{
    const auto destination = immutable ? path.getSiblingFile(path.getFileName() + ".pending") : path;
    // Mutable status writers run only in hidden helpers. A lawful desktop
    // reader holding its shared lock is not a persistent publication failure.
    // Keep one 100-ms budget across open/lock retries; never retry data writes,
    // flushes, permanent errors, or an immutable recovery-baseline operation.
    const auto deadline = GetTickCount64() + (immutable ? 0 : 100);
    auto retryContention = [&](DWORD error)
    {
        const auto now = GetTickCount64();
        if (immutable || (error != ERROR_LOCK_VIOLATION && error != ERROR_SHARING_VIOLATION) || now >= deadline) return false;
        Sleep(DWORD(std::min<uint64_t>(5, deadline - now))); return true;
    };
    Handle file;
    for (;;)
    {
        file.value = CreateFileW(destination.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, immutable ? CREATE_NEW : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file.value != INVALID_HANDLE_VALUE) break;
        if (!retryContention(GetLastError())) return false;
    }
    OVERLAPPED overlap{};
    while (!LockFileEx(file.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap))
        if (!retryContention(GetLastError())) return false;
    const auto json = juce::JSON::toString(value); const auto bytes = json.getNumBytesAsUTF8();
    LARGE_INTEGER beginning{}; DWORD written = 0;
    const bool done = bytes < 65536 && SetFilePointerEx(file.value, beginning, nullptr, FILE_BEGIN)
        && WriteFile(file.value, json.toRawUTF8(), DWORD(bytes), &written, nullptr) && written == bytes
        && SetEndOfFile(file.value) && FlushFileBuffers(file.value);
    const bool unlocked = UnlockFileEx(file.value, 0, MAXDWORD, MAXDWORD, &overlap) != FALSE;
    if (!done || !unlocked) return false;
    if (!immutable) return true;
    if (!CloseHandle(file.value)) return false;
    file.value = nullptr;
    // No replacement: the original recovery baseline is never overwritten.
    return MoveFileExW(destination.getFullPathName().toWideCharPointer(), path.getFullPathName().toWideCharPointer(), MOVEFILE_WRITE_THROUGH) != FALSE;
}
juce::String mutexName()
{
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) return {};
    alignas(TOKEN_USER) std::array<unsigned char, 1024> data{}; DWORD required = 0;
    if (!GetTokenInformation(token.value, TokenUser, data.data(), DWORD(data.size()), &required)) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &sid)) return {};
    const auto name = juce::String("Local\\AURA.DefaultOutputLease.v1.") + juce::String(sid);
    LocalFree(sid); return name;
}
struct Roles
{
    std::array<std::wstring, 3> render, capture;
};
HRESULT readRoles(IMMDeviceEnumerator& enumerator, Roles& result)
{
    Roles observed;
    for (int flow = 0; flow < 2; ++flow) for (int role = 0; role < 3; ++role)
    {
        ComPtr<IMMDevice> device; LPWSTR id = nullptr;
        HRESULT hr = enumerator.GetDefaultAudioEndpoint(flow == 0 ? eRender : eCapture, ERole(role), &device);
        // Absence is known only from this specific API/result. A playback-only
        // computer needs no capture default; ordinary playback must exist.
        if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && (flow == 1 || role == 2))
        {
            if (device) return E_UNEXPECTED;
            continue;
        }
        if (hr != S_OK || !device) return FAILED(hr) ? hr : E_UNEXPECTED;
        hr = device->GetId(&id);
        if (hr == S_OK && id && *id) (flow == 0 ? observed.render : observed.capture)[size_t(role)] = id;
        else if (SUCCEEDED(hr)) hr = E_UNEXPECTED;
        CoTaskMemFree(id); if (FAILED(hr)) return hr;
    }
    result = std::move(observed); // Failed observations never publish partial roles.
    return S_OK;
}
bool protectedSame(const Roles& original, const Roles& current)
{
    const auto equal = [](const std::wstring& a, const std::wstring& b)
    { return (a.empty() && b.empty()) || same(a, b); };
    if (!equal(original.render[2], current.render[2])) return false;
    for (size_t i = 0; i < 3; ++i) if (!equal(original.capture[i], current.capture[i])) return false;
    return true;
}
bool ordinarySame(const Roles& original, const Roles& current)
{ return same(original.render[0], current.render[0]) && same(original.render[1], current.render[1]); }
bool activeEndpoint(IMMDeviceEnumerator& enumerator, const std::wstring& id, EDataFlow expected)
{
    ComPtr<IMMDevice> device; ComPtr<IMMEndpoint> endpoint; DWORD state = 0; EDataFlow flow = eAll;
    return SUCCEEDED(enumerator.GetDevice(id.c_str(), &device)) && SUCCEEDED(device.As(&endpoint))
        && SUCCEEDED(endpoint->GetDataFlow(&flow)) && flow == expected && SUCCEEDED(device->GetState(&state))
        && state == DEVICE_STATE_ACTIVE;
}
bool endpointUnavailable(IMMDeviceEnumerator& enumerator, const std::wstring& id, EDataFlow expected)
{
    if (id.empty()) return false;
    ComPtr<IMMDevice> device;
    const auto lookup = enumerator.GetDevice(id.c_str(), &device);
    // A failed query is not absence. Only this exact lookup's documented
    // not-found result with no device, or a known inactive state, is evidence.
    if (lookup == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return !device;
    if (lookup != S_OK || !device) return false;
    ComPtr<IMMEndpoint> endpoint;
    EDataFlow flow = eAll; DWORD state = 0;
    return device.As(&endpoint) == S_OK && endpoint && endpoint->GetDataFlow(&flow) == S_OK
        && flow == expected && device->GetState(&state) == S_OK
        && (state == DEVICE_STATE_DISABLED || state == DEVICE_STATE_NOTPRESENT || state == DEVICE_STATE_UNPLUGGED);
}
bool deviceReturnFaultUnavailable(IMMDeviceEnumerator& enumerator, const juce::var& fault,
    const std::wstring& capture, const std::wstring& physical, const juce::String& sourceMode)
{
    if (!systemDeviceLossFault(fault) || (sourceMode != "capture" && sourceMode != "loopback")) return false;
    // The error remains the route's first original error. Availability is a
    // separate, fresh permission check of only the leg that actually faulted.
    return fault["reason"] == juce::var("render-fault")
        ? endpointUnavailable(enumerator, physical, eRender)
        : endpointUnavailable(enumerator, capture, sourceMode == "loopback" ? eRender : eCapture);
}
// Deliberately isolated local compatibility adapter. This interface is not a
// published Windows API. Only the already tested vtable slot 13 is invoked.
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) PolicyConfig : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(LPCWSTR, ERole) = 0;
};
constexpr CLSID policyClass{0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
juce::Array<juce::var> ids(const std::array<std::wstring, 3>& values)
{
    juce::Array<juce::var> result; for (const auto& id : values) result.add(juce::String(id.c_str())); return result;
}
uint64_t decimal(const juce::var& value)
{
    if (!value.isString()) return 0;
    const auto parsed = value.toString().getLargeIntValue();
    return parsed > 0 && value.toString() == juce::String(parsed) ? uint64_t(parsed) : uint64_t(0);
}
bool pid(const juce::var& value)
{ return (value.isInt() || value.isInt64()) && static_cast<juce::int64>(value) > 0 && static_cast<juce::int64>(value) <= MAXDWORD; }
bool uuidName(const juce::String& name, const juce::String& prefix = {})
{
    if (!name.startsWith(prefix) || name.length() != prefix.length() + 32) return false;
    for (auto c : name.substring(prefix.length())) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool noReparse(const juce::File& path)
{
    if (!juce::File::isAbsolutePath(path.getFullPathName())) return false;
    for (auto current = path;; current = current.getParentDirectory())
    {
        const auto name = current.getFullPathName();
        // JUCE's terminal Windows ancestor is C:. Query the absolute drive
        // root, never that drive's unrelated current-directory alias.
        const auto absoluteName = name.length() == 2 && name[1] == ':' ? name + "\\" : name;
        const DWORD attributes = GetFileAttributesW(absoluteName.toWideCharPointer());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        if (current == current.getParentDirectory()) return true;
    }
}
bool ownedByCurrentUser(HANDLE file)
{
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) return false;
    alignas(TOKEN_USER) std::array<unsigned char, 1024> user{}; DWORD required = 0;
    if (!GetTokenInformation(token.value, TokenUser, user.data(), DWORD(user.size()), &required)) return false;
    PSID owner = nullptr; PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD error = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &descriptor);
    const bool matches = error == ERROR_SUCCESS && owner && EqualSid(owner, reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
    if (descriptor) LocalFree(descriptor);
    return matches;
}
juce::String finalPath(HANDLE file)
{
    std::array<wchar_t, 32768> name{};
    const DWORD length = GetFinalPathNameByHandleW(file, name.data(), DWORD(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!length || length >= name.size()) return {};
    auto result = juce::String(name.data());
    if (result.startsWith("\\\\?\\UNC\\")) return "\\\\" + result.substring(8);
    if (result.startsWith("\\\\?\\")) return result.substring(4);
    return result;
}
bool boundedJson(const juce::File& path, juce::var& value, juce::MemoryBlock* raw = nullptr)
{
    if (!noReparse(path)) return false;
    Handle file{CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE || !ownedByCurrentUser(file.value)) return false;
    BY_HANDLE_FILE_INFORMATION information{};
    if (!GetFileInformationByHandle(file.value, &information)
        || (information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    Handle parent{CreateFileW(path.getParentDirectory().getFullPathName().toWideCharPointer(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (parent.value == INVALID_HANDLE_VALUE || !ownedByCurrentUser(parent.value)) return false;
    BY_HANDLE_FILE_INFORMATION parentInformation{};
    if (!GetFileInformationByHandle(parent.value, &parentInformation)
        || !(parentInformation.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || (parentInformation.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    const auto physicalName = finalPath(file.value), parentName = finalPath(parent.value);
    if (physicalName.isEmpty() || parentName.isEmpty() || !juce::File::isAbsolutePath(parentName)) return false;
    const juce::File physicalParent(parentName), physicalFile(physicalName);
    // MSIX can redirect logical AppData to a package-private location without
    // reparse points. Bind the opened leaf to its independently opened physical
    // parent instead of requiring the logical alias to equal its physical path.
    if (!noReparse(physicalParent) || !noReparse(physicalFile)
        || physicalFile != physicalParent.getChildFile(path.getFileName())) return false;
    OVERLAPPED overlap{};
    if (!LockFileEx(file.value, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlap)) return false;
    LARGE_INTEGER size{}; std::array<char, 65536> bytes{}; DWORD read = 0;
    const bool readOk = GetFileSizeEx(file.value, &size) && size.QuadPart > 0 && size.QuadPart < 65536
        && ReadFile(file.value, bytes.data(), DWORD(size.QuadPart), &read, nullptr) && read == size.QuadPart;
    UnlockFileEx(file.value, 0, MAXDWORD, MAXDWORD, &overlap);
    const bool valid = readOk && juce::JSON::parse(juce::String::fromUTF8(bytes.data(), int(read)), value).wasOk() && value.isObject();
    if (valid && raw) raw->replaceAll(bytes.data(), read);
    return valid;
}
struct Journal
{
    juce::File path;
    juce::var record;
    Roles original;
    std::wstring target;
    DWORD guardian = 0, desktop = 0, route = 0;
    uint64_t guardianCreated = 0, desktopCreated = 0, routeCreated = 0;
    bool holdOutputUntilExplicitRestore = false;
    juce::String generation;
};
bool onlyKeys(const juce::var& value, const juce::StringArray& allowed)
{
    if (!value.isObject()) return false;
    const auto& properties = value.getDynamicObject()->getProperties();
    for (int i = 0; i < properties.size(); ++i) if (!allowed.contains(properties.getName(i).toString())) return false;
    return true;
}
bool endpointText(const juce::var& value) { return text(value) && value.toString().length() <= 1024; }
// Only an explicit empty string encodes an observed absent protected role.
// Missing/null values, query failures and empty ordinary playback remain invalid.
bool protectedRoleText(const juce::var& value)
{ return value.isString() && (value.toString().isEmpty() || endpointText(value)); }
// Shared by the live guardian, both recovery origins and their authority checks.
// Cleanup/stop is deliberately not evidence of a user's direct-output intent.
bool directRestorePermitted(bool holdOutputUntilExplicitRestore, bool explicitDirectRestore)
{ return !holdOutputUntilExplicitRestore || explicitDirectRestore; }
bool deviceReturnWaitPermitted(bool holdOutputUntilExplicitRestore, bool requested)
{ return !holdOutputUntilExplicitRestore && requested; }
bool parseDirectRestorePolicy(const juce::var& request, bool& hold)
{
    hold = false;
    if (request.hasProperty("holdOutputUntilExplicitRestore"))
    {
        if (!request["holdOutputUntilExplicitRestore"].isBool()) return false;
        hold = bool(request["holdOutputUntilExplicitRestore"]);
    }
    if (!hold) return !request.hasProperty("userRestoreEvent");
    return request["userRestoreEvent"].isString()
        && uuidName(request["userRestoreEvent"].toString(), "Local\\AuraDefaultUserRestore-")
        && request["userRestoreEvent"] != request["restoreEvent"];
}
bool validOutputSwitchCapability(const juce::var& request)
{
    if (!request.hasProperty("outputSwitchEvent")) return true;
    bool hold = false;
    return parseDirectRestorePolicy(request, hold) && !hold && leaseSourceMode(request) == "loopback"
        && request["asioSystemEntry"].isVoid() && !request.hasProperty("systemRecovery")
        && request["entryGate"].isString() && request["entryGate"].toString().isNotEmpty()
        && request["outputSwitchEvent"].isString()
        && uuidName(request["outputSwitchEvent"].toString(), "Local\\AuraDefaultOutputSwitch-")
        && request["outputSwitchEvent"] != request["restoreEvent"];
}
bool parseRoles(const juce::var& render, const juce::var& capture, Roles& result)
{
    if (!render.isArray() || render.size() != 3 || !capture.isArray() || capture.size() != 3) return false;
    for (int role = 0; role < 3; ++role)
    {
        if (!(role < 2 ? endpointText(render[role]) : protectedRoleText(render[role]))
            || !protectedRoleText(capture[role])) return false;
        result.render[size_t(role)] = render[role].toString().toWideCharPointer();
        result.capture[size_t(role)] = capture[role].toString().toWideCharPointer();
    }
    return true;
}
bool parseExpectedPlayback(const juce::var& request, std::optional<OrdinaryPlaybackDefaults>& expected)
{
    if (!request.hasProperty("expectedOrdinaryRenderIds")) return true;
    const auto ids = request["expectedOrdinaryRenderIds"];
    if (request.hasProperty("heldResume") || request.hasProperty("asioSystemEntry")
        || !ids.isArray() || ids.size() != 2 || !endpointText(ids[0]) || !endpointText(ids[1])) return false;
    expected = OrdinaryPlaybackDefaults{ids[0].toString().toWideCharPointer(), ids[1].toString().toWideCharPointer()};
    return true;
}
struct SystemRecoveryOptions
{
    bool waitForDeviceReturn = false, expected = false;
    uint64_t deadline = 0;
    Roles original;
};
bool parseSystemRecovery(const juce::var& request, SystemRecoveryOptions& result)
{
    if (!request.hasProperty("systemRecovery")) return true; // Legacy behavior.
    const auto value = request["systemRecovery"];
    if (!onlyKeys(value, {"waitForDeviceReturn", "expectedRenderIds", "expectedCaptureIds", "deadline"})) return false;
    if (value.hasProperty("waitForDeviceReturn"))
    {
        if (!value["waitForDeviceReturn"].isBool()) return false;
        result.waitForDeviceReturn = bool(value["waitForDeviceReturn"]);
    }
    result.expected = value.hasProperty("expectedRenderIds") || value.hasProperty("expectedCaptureIds") || value.hasProperty("deadline");
    if (result.expected && (!parseRoles(value["expectedRenderIds"], value["expectedCaptureIds"], result.original)
        || !(result.deadline = decimal(value["deadline"])) || result.waitForDeviceReturn)) return false;
    return value.hasProperty("waitForDeviceReturn") || result.expected;
}
bool allRolesSame(const Roles& a, const Roles& b) { return ordinarySame(a, b) && protectedSame(a, b); }
bool restorationRolesOwned(const Roles& original, const Roles& current, const std::wstring& target)
{
    return protectedSame(original, current)
        && (same(current.render[0], original.render[0]) || same(current.render[0], target))
        && (same(current.render[1], original.render[1]) || same(current.render[1], target));
}
bool validEntryName(const juce::String& name, DWORD routePid)
{
    const auto prefix = "Local\\AuraRouteEntry-" + juce::String(routePid) + "-";
    const auto suffix = name.substring(prefix.length());
    bool syntax = suffix.length() == 38 && suffix[0] == '{' && suffix[37] == '}';
    for (int i = 1; i < 37 && syntax; ++i)
    {
        const auto c = suffix[i];
        if (i == 9 || i == 14 || i == 19 || i == 24) syntax = c == '-';
        else syntax = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }
    GUID guid{};
    return name.startsWith(prefix) && syntax && SUCCEEDED(CLSIDFromString(suffix.toWideCharPointer(), &guid))
        && !IsEqualGUID(guid, GUID_NULL);
}
bool validLeaseOutputBinding(const juce::var& request)
{
    if (request["schema"].toString() == "aura-default-output-lease-v1") return !request.hasProperty("asioSystemEntry");
    const auto binding = request["asioSystemEntry"];
    bool hold = false;
    return request["schema"].toString() == "aura-default-output-lease-v2" && validAsioSystemEntry(binding)
        && leaseSourceMode(request) == asioSystemEntryLeaseMode(binding)
        && request["entryGate"].isString() && request["entryGate"].toString().isNotEmpty()
        && !request.hasProperty("systemRecovery") && parseDirectRestorePolicy(request, hold)
        && same(request["captureId"].toString().toWideCharPointer(), binding["captureId"].toString().toWideCharPointer())
        && same(request["targetRenderId"].toString().toWideCharPointer(), binding["targetRenderId"].toString().toWideCharPointer())
        && same(request["physicalId"].toString().toWideCharPointer(), binding["fallbackRenderId"].toString().toWideCharPointer());
}
bool entryOutputArmed(const juce::var& value, const juce::var& asio)
{
    return asio.isVoid() ? value["outputMode"].toString() == "exclusive"
        : value["outputMode"].toString() == "shared" && value["entryStage"].toString() == "asio-before-open"
            && sameAsioSystemEntry(asio, value["asioSystemEntry"]) && nativeAsioRouteIdentity(value, asio);
}
bool healthyAsioOutput(const juce::var& value, const juce::var& asio)
{
    if (asio.isVoid()) return true;
    const bool nativeInput = asioSystemEntrySourceMode(asio) == "asio-input";
    return sameAsioSystemEntry(asio, value["asioSystemEntry"])
        && nativeAsioRouteIdentity(value, asio)
        && value["sourceMode"].isString() && value["sourceMode"].toString() == asioSystemEntrySourceMode(asio)
        && value["outputClientRate"] == asio["sampleRate"] && value["actualPeriodFrames"] == asio["periodFrames"]
        && value["entryStage"].toString() == "asio-native" && value["captureEverStarted"].isBool() && bool(value["captureEverStarted"])
        && value["renderEverStarted"].isBool() && bool(value["renderEverStarted"])
        && (!nativeInput || (value["phase"] == juce::var("running")
            && (value["asioAcceptedInputFrames"].isInt() || value["asioAcceptedInputFrames"].isInt64()) && juce::int64(value["asioAcceptedInputFrames"]) > 0
            && (value["dspFramesSubmitted"].isInt() || value["dspFramesSubmitted"].isInt64()) && juce::int64(value["dspFramesSubmitted"]) > 0
            && value["keepAliveEverStarted"].isBool() && !bool(value["keepAliveEverStarted"])))
        && (asioSystemEntrySourceMode(asio) != "loopback" || (value["keepAliveEverStarted"].isBool() && bool(value["keepAliveEverStarted"])));
}
bool preparedEntryState(const juce::var& value, const juce::String& entryName, const juce::var& asioSystemEntry)
{
    // Native capture descriptors/buffers do not exist until the gate permits
    // open. The worker and armed output owner are the pre-open preparation.
    const bool nativeInput = asioSystemEntrySourceMode(asioSystemEntry) == "asio-input";
    if (value["entryGate"].toString() != entryName
            || value["phase"].toString() != "audio-starting" || !entryOutputArmed(value, asioSystemEntry)
            || !value["terminal"].isBool() || bool(value["terminal"])
            || !value["error"].isInt() || int(value["error"]) != 0
            || !value["captureError"].isInt() || int(value["captureError"]) != 0
            || !value["renderError"].isInt() || int(value["renderError"]) != 0
            || !value["externalFault"].isInt() || int(value["externalFault"]) != 0
            || !value["capturePrepared"].isBool() || bool(value["capturePrepared"]) == nativeInput
            || !value["renderArmed"].isBool() || !bool(value["renderArmed"])
            || !value["captureEverStarted"].isBool() || bool(value["captureEverStarted"])
            || !value["renderEverStarted"].isBool() || bool(value["renderEverStarted"])
            || (value["sourceMode"] == juce::var("loopback")
                && (!value["keepAliveEverStarted"].isBool() || bool(value["keepAliveEverStarted"])))
            || !value["capturePhase"].isInt() || int(value["capturePhase"]) != int(WasapiBackend::Phase::starting)
            || !value["renderPhase"].isInt() || int(value["renderPhase"]) != int(WasapiBackend::Phase::starting)
            || !value["workerPreparedRate"].isInt() || int(value["workerPreparedRate"]) <= 0
            || (!asioSystemEntry.isVoid() && (value["workerPreparedRate"] != asioSystemEntry["sampleRate"]
                || !value["sourceMode"].isString() || value["sourceMode"].toString() != asioSystemEntrySourceMode(asioSystemEntry)
                || ((asioSystemEntrySourceMode(asioSystemEntry) == "loopback" || nativeInput)
                    && (!value["keepAliveEverStarted"].isBool() || bool(value["keepAliveEverStarted"])))))) return false;
    return true;
}
bool sameRecord(const juce::var& first, const juce::var& second)
{ return juce::JSON::toString(first) == juce::JSON::toString(second); }
bool sameHeldSource(const juce::var& first, const juce::var& second)
{
    return leaseSourceMode(first) == leaseSourceMode(second)
        && same(first["captureId"].toString().toWideCharPointer(), second["captureId"].toString().toWideCharPointer())
        && same(first["targetRenderId"].toString().toWideCharPointer(), second["targetRenderId"].toString().toWideCharPointer())
        && (first["asioSystemEntry"].isVoid() && second["asioSystemEntry"].isVoid()
            ? true : sameAsioSystemEntry(first["asioSystemEntry"], second["asioSystemEntry"]));
}
bool sameHeldBinding(const juce::var& first, const juce::var& second)
{
    return sameHeldSource(first, second)
        && same(first["physicalId"].toString().toWideCharPointer(), second["physicalId"].toString().toWideCharPointer());
}
// Call intent, not journal presence, grants the narrow physical-output exception.
struct HeldOutputChange
{
    juce::String fromPhysicalId, toPhysicalId;
    bool requested = false;
};
bool sameHeldTransition(const juce::var& previous, const juce::var& next, const HeldOutputChange& change = {})
{
    if (!change.requested)
        return change.fromPhysicalId.isEmpty() && change.toPhysicalId.isEmpty() && sameHeldBinding(previous, next);
    return sameHeldSource(previous, next) && previous["asioSystemEntry"].isVoid() && next["asioSystemEntry"].isVoid()
        && endpointText(change.fromPhysicalId) && endpointText(change.toPhysicalId)
        && !same(change.fromPhysicalId.toWideCharPointer(), change.toPhysicalId.toWideCharPointer())
        && same(previous["physicalId"].toString().toWideCharPointer(), change.fromPhysicalId.toWideCharPointer())
        && same(next["physicalId"].toString().toWideCharPointer(), change.toPhysicalId.toWideCharPointer())
        && leaseEndpointBinding(leaseSourceMode(next), next["captureId"].toString().toWideCharPointer(),
            next["targetRenderId"].toString().toWideCharPointer(), change.toPhysicalId.toWideCharPointer());
}
juce::var heldOriginRecord(const Journal& journal)
{
    return journal.generation.isEmpty() ? journal.record : journal.record["originJournalRecord"];
}
bool parseJournalRecord(const juce::File& path, const juce::var& root, Journal& result, bool allowCurrent = true)
{
    const auto lease = path.getParentDirectory(), route = lease.getParentDirectory();
    const bool outputBound = root["schema"].toString() == "aura-default-output-journal-v4";
    const bool current = outputBound || root["schema"].toString() == "aura-default-output-journal-v3";
    juce::StringArray allowed{"schema", "request", "originalRenderIds", "originalCaptureIds", "adapter", "guardianPid", "guardianCreated"};
    if (current) { allowed.add("custodyGeneration"); allowed.add("originJournalRecord"); }
    if (outputBound) allowed.add("outputBindingIntent");
    result = {};
    if (path.getFileName() != "journal.json" || !uuidName(lease.getFileName(), "default-output-")
        || !uuidName(route.getFileName())
        || !onlyKeys(root, allowed)
        || (current ? !allowCurrent : root["schema"].toString() != "aura-default-output-journal-v1" && root["schema"].toString() != "aura-default-output-journal-v2") || !pid(root["guardianPid"])
        || !decimal(root["guardianCreated"]) || !text(root["adapter"])) return false;
    const auto request = root["request"];
    if (!onlyKeys(request, {"schema", "routeStatus", "restoreEvent", "routePid", "routeCreated", "desktopPid", "desktopCreated",
        "targetRenderId", "captureId", "physicalId", "startupDeadline", "entryGate", "sourceMode", "systemRecovery",
        "holdOutputUntilExplicitRestore", "userRestoreEvent", "asioSystemEntry", "outputSwitchEvent"}) || !validLeaseOutputBinding(request)
        || !validOutputSwitchCapability(request)
        || (!current && root["schema"].toString() != (request.hasProperty("asioSystemEntry") ? "aura-default-output-journal-v2" : "aura-default-output-journal-v1"))
        || !pid(request["routePid"]) || !pid(request["desktopPid"]) || !decimal(request["routeCreated"])
        || !decimal(request["desktopCreated"]) || !decimal(request["startupDeadline"]) || !endpointText(request["targetRenderId"])
        || !endpointText(request["captureId"]) || !endpointText(request["physicalId"]) || !text(request["restoreEvent"])
        || !text(request["routeStatus"]) || !juce::File::isAbsolutePath(request["routeStatus"].toString())) return false;
    const juce::File currentStatus(request["routeStatus"].toString());
    const auto currentRoute = currentStatus.getParentDirectory();
    if (current ? (currentStatus.getFileName() != "status.json" || !uuidName(currentRoute.getFileName())
                    || currentRoute.getParentDirectory() != route.getParentDirectory() || currentRoute == route)
                : !same(request["routeStatus"].toString().toWideCharPointer(), route.getChildFile("status.json").getFullPathName().toWideCharPointer())) return false;
    SystemRecoveryOptions recovery;
    if (!parseSystemRecovery(request, recovery) || !parseDirectRestorePolicy(request, result.holdOutputUntilExplicitRestore)) return false;
    const auto sourceMode = leaseSourceMode(request);
    if (sourceMode.isEmpty() || !leaseEntryGateAllowed(sourceMode, request["entryGate"].toString().isNotEmpty(), request["asioSystemEntry"])) return false;
    if (request.hasProperty("entryGate") && (!request["entryGate"].isString()
        || (request["entryGate"].toString().isNotEmpty()
            && !validEntryName(request["entryGate"].toString(), DWORD(static_cast<juce::int64>(request["routePid"])))))) return false;
    if (!parseRoles(root["originalRenderIds"], root["originalCaptureIds"], result.original)) return false;
    result.target = request["targetRenderId"].toString().toWideCharPointer();
    const std::wstring capture = request["captureId"].toString().toWideCharPointer(), physical = request["physicalId"].toString().toWideCharPointer();
    if (!leaseEndpointBinding(sourceMode, capture, result.target, physical)
        || same(result.original.render[0], result.target) || same(result.original.render[1], result.target)) return false;
    result.guardian = DWORD(static_cast<juce::int64>(root["guardianPid"])); result.guardianCreated = decimal(root["guardianCreated"]);
    if (recovery.expected && !allRolesSame(recovery.original, result.original)) return false;
    result.desktop = DWORD(static_cast<juce::int64>(request["desktopPid"])); result.desktopCreated = decimal(request["desktopCreated"]);
    result.route = DWORD(static_cast<juce::int64>(request["routePid"])); result.routeCreated = decimal(request["routeCreated"]);
    if (result.guardian == result.desktop || result.guardian == result.route || result.desktop == result.route) return false;
    if (current)
    {
        Journal origin;
        if (!root["custodyGeneration"].isString() || !uuidName(root["custodyGeneration"].toString())
            || request.hasProperty("systemRecovery") || request.hasProperty("asioSystemEntry")
            || !validEntryName(request["entryGate"].toString(), result.route)
            || !parseJournalRecord(path, root["originJournalRecord"], origin, false)
            || result.holdOutputUntilExplicitRestore != origin.holdOutputUntilExplicitRestore
            || (!result.holdOutputUntilExplicitRestore && (!outputBound || leaseSourceMode(request) != "loopback"
                || !request.hasProperty("outputSwitchEvent") || request["outputSwitchEvent"] != origin.record["request"]["outputSwitchEvent"]
                || request["restoreEvent"] != origin.record["request"]["restoreEvent"]
                || result.guardian != origin.guardian || result.guardianCreated != origin.guardianCreated
                || result.desktop != origin.desktop || result.desktopCreated != origin.desktopCreated))
            || !allRolesSame(result.original, origin.original)
            || !(outputBound ? sameHeldSource(request, origin.record["request"])
                             : sameHeldBinding(request, origin.record["request"]))) return false;
        if (outputBound)
        {
            const auto intent = root["outputBindingIntent"];
            if (!onlyKeys(intent, {"originPhysicalId", "currentPhysicalId"})
                || !endpointText(intent["originPhysicalId"]) || !endpointText(intent["currentPhysicalId"])
                || !same(intent["originPhysicalId"].toString().toWideCharPointer(), origin.record["request"]["physicalId"].toString().toWideCharPointer())
                || !same(intent["currentPhysicalId"].toString().toWideCharPointer(), physical)) return false;
        }
        result.generation = root["custodyGeneration"].toString();
    }
    result.record = root; result.path = path; return true;
}
bool readJournal(const juce::File& path, Journal& result, juce::MemoryBlock* raw = nullptr)
{
    juce::var record;
    return boundedJson(path, record, raw) && parseJournalRecord(path, record, result);
}
bool readHeldResume(const juce::var& descriptor, Journal& result, HeldOutputChange* outputChange = nullptr)
{
    if (outputChange) *outputChange = {};
    if (!onlyKeys(descriptor, {"journal", "record", "outputChange"}) || !descriptor["journal"].isString()
        || !juce::File::isAbsolutePath(descriptor["journal"].toString())
        || !readJournal(juce::File(descriptor["journal"].toString()), result)
        || !result.holdOutputUntilExplicitRestore || !result.record["request"]["asioSystemEntry"].isVoid()
        || !sameRecord(result.record, descriptor["record"])) return false;
    if (!descriptor.hasProperty("outputChange")) return true;
    if (!outputChange) return false; // Existing callers do not acquire new authority.
    const auto intent = descriptor["outputChange"];
    if (!onlyKeys(intent, {"fromPhysicalId", "toPhysicalId"})
        || !endpointText(intent["fromPhysicalId"]) || !endpointText(intent["toPhysicalId"])) return false;
    HeldOutputChange parsed{intent["fromPhysicalId"].toString(), intent["toPhysicalId"].toString(), true};
    auto selected = result.record["request"].clone();
    selected.getDynamicObject()->setProperty("physicalId", parsed.toPhysicalId);
    if (!sameHeldTransition(result.record["request"], selected, parsed)) return false;
    *outputChange = std::move(parsed); return true;
}
struct NormalOutputSwitchRequest
{
    juce::String token, physical;
    uint64_t deadline = 0;
};
bool parseNormalOutputSwitchRequest(const juce::var& value, const Journal& current, uint64_t now,
    NormalOutputSwitchRequest& result)
{
    result = {};
    const auto request = current.record["request"];
    if (current.holdOutputUntilExplicitRestore || leaseSourceMode(request) != "loopback"
        || !request.hasProperty("outputSwitchEvent") || !validOutputSwitchCapability(request)
        || !onlyKeys(value, {"schema", "token", "sourceJournalRecord", "toPhysicalId", "deadline"})
        || value["schema"] != juce::var("aura-normal-output-switch-v1") || !value["token"].isString()
        || !uuidName(value["token"].toString()) || !sameRecord(value["sourceJournalRecord"], current.record)
        || !endpointText(value["toPhysicalId"])) return false;
    const auto deadline = decimal(value["deadline"]);
    if (deadline <= now || deadline - now > outputSwitchMs) return false;
    auto selected = request.clone(); selected.getDynamicObject()->setProperty("physicalId", value["toPhysicalId"]);
    const HeldOutputChange change{request["physicalId"].toString(), value["toPhysicalId"].toString(), true};
    if (!sameHeldTransition(request, selected, change)) return false;
    result = {value["token"].toString(), value["toPhysicalId"].toString(), deadline}; return true;
}
bool validNormalOutputSwitchBinding(const juce::var& value, const NormalOutputSwitchRequest& change, const Journal& current)
{
    if (!onlyKeys(value, {"token", "routeStatus", "routePid", "routeCreated", "entryGate", "physicalId"})
        || value["token"] != juce::var(change.token) || !pid(value["routePid"]) || !decimal(value["routeCreated"])
        || !value["routeStatus"].isString() || !juce::File::isAbsolutePath(value["routeStatus"].toString())
        || !value["entryGate"].isString() || !validEntryName(value["entryGate"].toString(), DWORD(juce::int64(value["routePid"])))
        || !value["physicalId"].isString() || !value["physicalId"].toString().equalsIgnoreCase(change.physical)
        || DWORD(juce::int64(value["routePid"])) == current.desktop || DWORD(juce::int64(value["routePid"])) == current.guardian
        || DWORD(juce::int64(value["routePid"])) == current.route) return false;
    const juce::File nextStatus(value["routeStatus"].toString());
    const auto nextRoute = nextStatus.getParentDirectory(), originalRoute = current.path.getParentDirectory().getParentDirectory();
    return nextStatus.getFileName() == "status.json" && uuidName(nextRoute.getFileName())
        && nextRoute.getParentDirectory() == originalRoute.getParentDirectory() && nextRoute != originalRoute
        && nextStatus != juce::File(current.record["request"]["routeStatus"].toString());
}
juce::File currentOutcome(const Journal& journal)
{
    return journal.generation.isEmpty() ? journal.path.getSiblingFile("outcome.json")
        : journal.path.getParentDirectory().getChildFile("generation-" + journal.generation).getChildFile("outcome.json");
}
bool writeRawImmutable(const juce::File& path, const juce::MemoryBlock& bytes)
{
    if (!bytes.getSize() || bytes.getSize() >= 65536 || !noReparse(path.getParentDirectory())) return false;
    Handle file{CreateFileW(path.getFullPathName().toWideCharPointer(), GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    return WriteFile(file.value, bytes.getData(), DWORD(bytes.getSize()), &written, nullptr)
        && written == bytes.getSize() && FlushFileBuffers(file.value);
}
// Caller owns the same user mutex used by every guardian and recovery helper.
// Once replacement occurs, never roll authority back to an obsolete route.
bool commitHeldCustody(const Journal& previous, const juce::var& nextRecord, const juce::File& generationDirectory,
    const HeldOutputChange& outputChange = {}, bool normalOutputSwitch = false)
{
    Journal next, checked; juce::MemoryBlock beforeBytes, archiveBytes;
    const bool previousV4 = previous.record["schema"] == juce::var("aura-default-output-journal-v4");
    const bool nextV4 = nextRecord["schema"] == juce::var("aura-default-output-journal-v4");
    if ((!previous.holdOutputUntilExplicitRestore && !normalOutputSwitch)
        || (normalOutputSwitch && (previous.holdOutputUntilExplicitRestore || !outputChange.requested
            || leaseSourceMode(previous.record["request"]) != "loopback" || !previous.record["request"].hasProperty("outputSwitchEvent")))
        || nextV4 != (previousV4 || outputChange.requested)
        || !parseJournalRecord(previous.path, nextRecord, next) || next.generation.isEmpty()
        || generationDirectory != previous.path.getParentDirectory().getChildFile("generation-" + next.generation)
        || !noReparse(generationDirectory) || !allRolesSame(previous.original, next.original)
        || previous.holdOutputUntilExplicitRestore != next.holdOutputUntilExplicitRestore
        || !sameHeldTransition(previous.record["request"], next.record["request"], outputChange)
        || !sameRecord(heldOriginRecord(previous), next.record["originJournalRecord"])
        || (previousV4 && !outputChange.requested && !sameRecord(previous.record["outputBindingIntent"], next.record["outputBindingIntent"]))
        || !readJournal(previous.path, checked, &beforeBytes) || !sameRecord(previous.record, checked.record)) return false;
    const auto archive = generationDirectory.getChildFile("previous-journal.json");
    if (!writeRawImmutable(archive, beforeBytes)) return false;
    juce::var archived;
    if (!boundedJson(archive, archived, &archiveBytes) || archiveBytes != beforeBytes || !sameRecord(archived, previous.record)) return false;
    const auto staged = generationDirectory.getChildFile("authority.json");
    if (!writeJson(staged, nextRecord, true) || !readJournal(previous.path, checked, &archiveBytes)
        || archiveBytes != beforeBytes || !sameRecord(checked.record, previous.record)) return false;
    if (!MoveFileExW(staged.getFullPathName().toWideCharPointer(), previous.path.getFullPathName().toWideCharPointer(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return false;
    return readJournal(previous.path, checked) && sameRecord(checked.record, nextRecord);
}
enum class Liveness { gone, live, uncertain };
Liveness exactProcess(DWORD processId, uint64_t expected)
{
    Handle process{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId)};
    if (!process.value) return GetLastError() == ERROR_INVALID_PARAMETER ? Liveness::gone : Liveness::uncertain;
    const DWORD waited = WaitForSingleObject(process.value, 0);
    if (waited == WAIT_OBJECT_0) return Liveness::gone;
    if (waited != WAIT_TIMEOUT) return Liveness::uncertain;
    const auto actual = creation(process.value);
    if (!actual) return Liveness::uncertain;
    // PID reuse is a different process. Never signal, stop or kill it.
    return actual == expected ? Liveness::live : Liveness::gone;
}
Liveness owners(const Journal& journal)
{
    const auto guardian = exactProcess(journal.guardian, journal.guardianCreated);
    const auto desktop = exactProcess(journal.desktop, journal.desktopCreated);
    const auto route = exactProcess(journal.route, journal.routeCreated);
    if (guardian == Liveness::live || desktop == Liveness::live || route == Liveness::live) return Liveness::live;
    if (guardian == Liveness::uncertain || desktop == Liveness::uncertain || route == Liveness::uncertain) return Liveness::uncertain;
    return Liveness::gone;
}
bool oldAudioOwnersGone(const Journal& journal)
{
    return exactProcess(journal.guardian, journal.guardianCreated) == Liveness::gone
        && exactProcess(journal.route, journal.routeCreated) == Liveness::gone;
}
bool heldResumeOwnersReleased(const Journal& previous, DWORD desktop, uint64_t desktopCreated)
{
    return previous.desktop == desktop && previous.desktopCreated == desktopCreated
        ? oldAudioOwnersGone(previous) : owners(previous) == Liveness::gone;
}
bool journalIsCurrentDesktop(const Journal& journal)
{
    return journal.desktop == GetCurrentProcessId() && journal.desktopCreated == creation(GetCurrentProcess());
}
std::wstring processImage(HANDLE process)
{
    std::wstring result(32768, L'\0'); DWORD size = DWORD(result.size());
    if (!QueryFullProcessImageNameW(process, 0, result.data(), &size)) return {};
    result.resize(size); return result;
}
bool sameImageFile(const std::wstring& first, const std::wstring& second)
{
    if (first.empty() || second.empty()) return false;
    OwnedExecutableIdentity identity(juce::File(juce::String(first.c_str())),second.c_str());
    return identity.matches();
}

DWORD actualParentPid()
{
    Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    if (snapshot.value == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot.value, &entry)) do
    {
        if (entry.th32ProcessID == GetCurrentProcessId()) return entry.th32ParentProcessID;
    } while (Process32NextW(snapshot.value, &entry));
    return 0;
}
bool retainedDesktopLive(HANDLE desktop, const Journal& journal)
{
    return desktop && WaitForSingleObject(desktop, 0) == WAIT_TIMEOUT
        && creation(desktop) == journal.desktopCreated;
}
bool bindCurrentDesktop(const Journal& journal, Handle& desktop)
{
    if (!journal.desktopCreated || journal.desktopCreated >= creation(GetCurrentProcess())
        || actualParentPid() != journal.desktop) return false;
    desktop.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, journal.desktop);
    return retainedDesktopLive(desktop.value, journal)
        && sameImageFile(processImage(desktop.value), processImage(GetCurrentProcess()));
}
bool recoveryPermitted(const Journal& journal, DefaultRecoveryOrigin origin, HANDLE desktop)
{
    // Orphan recovery retains its all-owners-gone rule. Current-window recovery
    // binds an actual parent handle; no supplied PID or UI flag alone is authority.
    return origin == DefaultRecoveryOrigin::orphan ? owners(journal) == Liveness::gone
        : retainedDesktopLive(desktop, journal) && oldAudioOwnersGone(journal);
}
struct DirectoryEntry { juce::File path; uint64_t modified = 0; };
std::vector<DirectoryEntry> childDirectories(const juce::File& parent, const juce::String& prefix, size_t cap, bool& uncertain)
{
    std::vector<DirectoryEntry> result;
    if (!noReparse(parent)) { uncertain = true; return result; }
    WIN32_FIND_DATAW data{}; const auto pattern = parent.getChildFile("*").getFullPathName();
    HANDLE search = FindFirstFileW(pattern.toWideCharPointer(), &data);
    if (search == INVALID_HANDLE_VALUE) { if (GetLastError() != ERROR_FILE_NOT_FOUND) uncertain = true; return result; }
    size_t examined = 0;
    do
    {
        if (++examined > 8192) { uncertain = true; break; }
        const auto name = juce::String(data.cFileName);
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && uuidName(name, prefix))
        {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) uncertain = true;
            else
            {
                if (result.size() >= cap) { uncertain = true; break; }
                result.push_back({parent.getChildFile(name), (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime});
            }
        }
        if (!FindNextFileW(search, &data))
        { if (GetLastError() != ERROR_NO_MORE_FILES) uncertain = true; break; }
    } while (true);
    FindClose(search);
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.modified > b.modified; });
    return result;
}
bool terminalRestored(const juce::var& receipt)
{
    return receipt["schema"].toString() == "aura-default-output-guardian-v1" && receipt["phase"].toString() == "restored"
        && receipt["terminal"].isBool() && bool(receipt["terminal"]) && receipt["restorationComplete"].isBool()
        && bool(receipt["restorationComplete"]) && pid(receipt["ownerPid"]) && decimal(receipt["ownerCreated"])
        && (receipt["revision"].isInt() || receipt["revision"].isInt64()) && static_cast<juce::int64>(receipt["revision"]) > 0;
}
bool completedJournal(const Journal& journal, bool& uncertain, const juce::File& excludedAttempt = {})
{
    juce::var receipt; const auto originalOutcome = currentOutcome(journal);
    if (originalOutcome.exists())
    {
        if (!boundedJson(originalOutcome, receipt)) { uncertain = true; return false; }
        if (terminalRestored(receipt) && static_cast<juce::int64>(receipt["ownerPid"]) == journal.guardian
            && decimal(receipt["ownerCreated"]) == journal.guardianCreated
            && receipt["journal"].toString() == journal.path.getFullPathName()
            && (journal.generation.isEmpty() || (receipt["custodyGeneration"].toString() == journal.generation
                && sameRecord(receipt["sourceJournalRecord"], journal.record)))) return true;
    }
    auto recoveries = childDirectories(journal.path.getParentDirectory(), "recovery-", 128, uncertain);
    recoveries.erase(std::remove_if(recoveries.begin(), recoveries.end(),
        [&](const auto& recovery) { return recovery.path == excludedAttempt; }), recoveries.end());
    if (uncertain || recoveries.empty()) return false;
    // Only the latest attempt can complete this journal. Never follow a path
    // supplied by a receipt, or select an older success past a later failure.
    const auto outcome = recoveries.front().path.getChildFile("outcome.json");
    if (!outcome.exists()) return false;
    if (!boundedJson(outcome, receipt)) { uncertain = true; return false; }
    return terminalRestored(receipt) && receipt["journal"].toString() == journal.path.getFullPathName()
        && pid(receipt["sourceGuardianPid"]) && static_cast<juce::int64>(receipt["sourceGuardianPid"]) == journal.guardian
        && decimal(receipt["sourceGuardianCreated"]) == journal.guardianCreated
        && juce::JSON::toString(receipt["sourceJournalRecord"]) == juce::JSON::toString(journal.record);
}
template <typename Record, typename Permit>
bool restoreRoles(IMMDeviceEnumerator& enumerator, PolicyConfig& policy, const Roles& original,
    const std::wstring& target, Record&& record, Permit&& permit, juce::String& problem)
{
    std::array<std::wstring, 2> ownedIds{target, target};
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        for (int role = 0; role < 2; ++role)
        {
            Roles before;
            if (FAILED(readRoles(enumerator, before))) { problem = u("恢复时无法读取 Windows 默认角色。"); continue; }
            bool safePair = true;
            for (size_t i = 0; i < 2; ++i) safePair &= same(before.render[i], original.render[i]) || same(before.render[i], ownedIds[i]);
            if (!safePair) { problem = u("已保留外部默认输出选择；角色联动使自动恢复无法安全完成。"); return false; }
            if (!protectedSame(original, before)) { problem = u("通信或录音默认角色已发生变化；未继续写入。"); return false; }
            const auto& id = before.render[size_t(role)];
            if (same(id, original.render[size_t(role)])) continue;
            if (!activeEndpoint(enumerator, original.render[0], eRender) || !activeEndpoint(enumerator, original.render[1], eRender))
            { problem = u("原播放设备当前不可用；恢复记录已保留。"); return false; }
            if (!permit()) { problem = u("旧进程存活或身份核对不完整；默认设备未继续修改。"); return false; }
            const HRESULT hr = policy.SetDefaultEndpoint(original.render[size_t(role)].c_str(), ERole(role));
            record("restore", role, hr, id);
            if (FAILED(hr)) problem = u("默认输出恢复失败。HRESULT ") + juce::String::toHexString(uint32_t(hr));
            Roles coupled;
            if (SUCCEEDED(readRoles(enumerator, coupled)))
                for (size_t i = 0; i < 2; ++i)
                    if (same(before.render[i], ownedIds[i]) && same(coupled.render[i], original.render[size_t(role)])) ownedIds[i] = coupled.render[i];
        }
        Roles after;
        if (SUCCEEDED(readRoles(enumerator, after)) && ordinarySame(original, after) && protectedSame(original, after)) return true;
        if (attempt < 2) Sleep(100);
    }
    if (problem.isEmpty()) problem = u("默认角色最终核对未通过；恢复记录已保留。");
    return false;
}
}

DefaultOutputLease::~DefaultOutputLease()
{
    requestRestore();
    // Never kill this guardian: it may still have defaults to restore.
    if (process) CloseHandle(process);
    if (restoreEvent) CloseHandle(restoreEvent);
    if (userRestoreEvent) CloseHandle(userRestoreEvent);
    if (outputSwitchEvent) CloseHandle(outputSwitchEvent);
}
bool DefaultOutputLease::launch(const juce::File& exe, const juce::File& freshDirectory,
    const juce::File& routeStatus, DWORD routePid, uint64_t routeCreated, DWORD desktopPid,
    uint64_t desktopCreated, const std::wstring& target, const std::wstring& capture, const std::wstring& physical,
    const std::wstring& entryGate, const juce::String& sourceMode, const juce::var& systemRecovery,
    bool holdUntilExplicitRestore, const juce::var& asioSystemEntry, const juce::var& heldResume,
    const std::optional<OrdinaryPlaybackDefaults>& expectedPlayback)
{
    if (!canClose()) return false;
    if (process) { CloseHandle(process); process = nullptr; }
    if (restoreEvent) { CloseHandle(restoreEvent); restoreEvent = nullptr; }
    if (userRestoreEvent) { CloseHandle(userRestoreEvent); userRestoreEvent = nullptr; }
    if (outputSwitchEvent) { CloseHandle(outputSwitchEvent); outputSwitchEvent = nullptr; }
    outputSwitchToken.clear(); outputSwitchDirectory = juce::File{}; outputSwitchDeadline = 0; outputSwitchBound = false;
    holdOutputUntilExplicitRestore = holdUntilExplicitRestore;
    heldResumeAttempt = !heldResume.isVoid();
    recoveryJournal = juce::File{};
    latest = juce::var{}; phase = "starting"; detail.clear(); exited = true; restoreRequested = false; lastRevision = 0;
    Journal previous; HeldOutputChange outputChange;
    const auto expectedRoutes = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("AURA/Routes");
    if (heldResumeAttempt && (!holdUntilExplicitRestore || !asioSystemEntry.isVoid() || !systemRecovery.isVoid() || entryGate.empty()
        || !readHeldResume(heldResume, previous, &outputChange)
        || previous.path.getParentDirectory().getParentDirectory().getParentDirectory() != expectedRoutes
        || !heldResumeOwnersReleased(previous, desktopPid, desktopCreated)))
    { detail = u("保留入口接回记录、原音频释放或本窗口身份无法核对；未授权启动。"); return false; }
    const auto launchDirectory = heldResumeAttempt
        ? previous.path.getParentDirectory().getChildFile("generation-" + juce::Uuid().toString()) : freshDirectory;
    if (!exe.existsAsFile() || !routeStatus.existsAsFile() || launchDirectory.exists() || !routePid || !routeCreated
        || !desktopPid || !desktopCreated || routePid == desktopPid || target.empty() || capture.empty() || physical.empty()
        || !leaseEndpointBinding(sourceMode, capture, target, physical) || !leaseEntryGateAllowed(sourceMode, !entryGate.empty(), asioSystemEntry)
        || launchDirectory.createDirectory().failed())
    { detail = u("默认输出接管条件不完整；默认设备未修改。"); return false; }
    directory = launchDirectory; statusFile = directory.getChildFile("status.json");
    if (heldResumeAttempt) recoveryJournal = previous.path;
    const auto eventName = juce::String("Local\\AuraDefaultRestore-") + juce::Uuid().toString();
    restoreEvent = CreateEventW(nullptr, TRUE, FALSE, eventName.toWideCharPointer());
    if (!restoreEvent || GetLastError() == ERROR_ALREADY_EXISTS)
    { detail = u("无法建立本次默认输出恢复信号。"); return false; }
    auto* object = new juce::DynamicObject; juce::var config(object);
    object->setProperty("schema", asioSystemEntry.isVoid() ? "aura-default-output-lease-v1" : "aura-default-output-lease-v2");
    if (!asioSystemEntry.isVoid()) object->setProperty("asioSystemEntry", asioSystemEntry.clone());
    object->setProperty("routeStatus", routeStatus.getFullPathName()); object->setProperty("restoreEvent", eventName);
    if (holdOutputUntilExplicitRestore)
    {
        const auto userEventName = juce::String("Local\\AuraDefaultUserRestore-") + juce::Uuid().toString();
        userRestoreEvent = CreateEventW(nullptr, TRUE, FALSE, userEventName.toWideCharPointer());
        if (!userRestoreEvent || GetLastError() == ERROR_ALREADY_EXISTS)
        { detail = u("无法建立本次明确恢复原输出的独立信号；默认设备未修改。"); return false; }
        object->setProperty("holdOutputUntilExplicitRestore", true);
        object->setProperty("userRestoreEvent", userEventName);
    }
    object->setProperty("routePid", juce::int64(routePid)); object->setProperty("routeCreated", juce::String(routeCreated));
    object->setProperty("desktopPid", juce::int64(desktopPid)); object->setProperty("desktopCreated", juce::String(desktopCreated));
    object->setProperty("targetRenderId", juce::String(target.c_str())); object->setProperty("captureId", juce::String(capture.c_str()));
    object->setProperty("physicalId", juce::String(physical.c_str()));
    if (sourceMode == "loopback") object->setProperty("sourceMode", sourceMode);
    object->setProperty("entryGate", juce::String(entryGate.c_str()));
    if (!holdUntilExplicitRestore && sourceMode == "loopback" && !entryGate.empty()
        && asioSystemEntry.isVoid() && systemRecovery.isVoid() && !heldResumeAttempt)
    {
        const auto switchName = juce::String("Local\\AuraDefaultOutputSwitch-") + juce::Uuid().toString();
        outputSwitchEvent = CreateEventW(nullptr, TRUE, FALSE, switchName.toWideCharPointer());
        if (!outputSwitchEvent || GetLastError() == ERROR_ALREADY_EXISTS)
        { detail = u("无法建立本次输出切换信号；默认设备未修改。"); return false; }
        object->setProperty("outputSwitchEvent", switchName);
    }
    if (!validLeaseOutputBinding(config))
    { detail = u("ASIO 系统入口绑定或恢复策略无效；默认设备未修改。"); return false; }
    launchedAt = GetTickCount64(); object->setProperty("startupDeadline", juce::String(launchedAt + startupMs));
    if (!systemRecovery.isVoid()) object->setProperty("systemRecovery", systemRecovery);
    SystemRecoveryOptions recovery;
    if (!validLeaseOutputBinding(config) || !parseSystemRecovery(config, recovery) || (holdOutputUntilExplicitRestore && recovery.expected)
        || (recovery.expected && (recovery.deadline <= launchedAt || recovery.deadline - launchedAt > 30000)))
    { detail = u("系统接回条件无效或已过期；默认设备未修改。"); return false; }
    if (expectedPlayback)
    {
        if (heldResumeAttempt || !asioSystemEntry.isVoid() || recovery.expected)
        { detail = u("本次准备的 Windows 输出与启动方式不匹配。"); return false; }
        juce::Array<juce::var> expected{juce::String((*expectedPlayback)[0].c_str()), juce::String((*expectedPlayback)[1].c_str())};
        object->setProperty("expectedOrdinaryRenderIds", std::move(expected));
        std::optional<OrdinaryPlaybackDefaults> parsed;
        if (!parseExpectedPlayback(config, parsed) || parsed != expectedPlayback)
        { detail = u("本次准备的 Windows 输出未能核对。"); return false; }
    }
    if (recovery.expected) object->setProperty("startupDeadline", juce::String(std::min(launchedAt + startupMs, recovery.deadline)));
    if (heldResumeAttempt)
    {
        if (!sameHeldTransition(previous.record["request"], config, outputChange))
        { detail = u("保留入口对应的输入或输出已变化；未授权启动。"); return false; }
        object->setProperty("heldResume", heldResume.clone());
    }
    const auto configFile = directory.getChildFile("lease.json");
    if (!writeJson(configFile, config, true)) { detail = u("无法保存本次默认输出接管请求。"); return false; }
    auto command = quote(exe.getFullPathName()) + L" --default-output-guardian " + quote(configFile.getFullPathName()) + L" " + quote(statusFile.getFullPathName());
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (command.size() >= 32767 || !CreateProcessW(exe.getFullPathName().toWideCharPointer(), command.data(),
        nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
    { detail = u("无法启动独立恢复守护进程。Win32 ") + juce::String(GetLastError()); return false; }
    CloseHandle(child.hThread); process = child.hProcess; guardianPid = child.dwProcessId; guardianCreated = creation(process);
    exited = false;
    if (!guardianCreated) { detail = u("守护进程身份无法核对，已请求取消。"); requestRestore(); return false; }
    detail = u("正在准备默认输出接管；尚未确认 Windows 默认设备。"); return true;
}
bool DefaultOutputLease::recover(const juce::File& exe, const juce::File& source, const juce::File& freshDirectory,
    DefaultRecoveryOrigin origin, bool explicitDirectRestore)
{
    if (!canClose()) return false;
    Journal journal;
    if (!exe.existsAsFile() || !readJournal(source, journal) || freshDirectory.exists()
        || freshDirectory.getParentDirectory() != source.getParentDirectory()
        || !uuidName(freshDirectory.getFileName(), "recovery-") || !noReparse(freshDirectory.getParentDirectory()))
    { detail = u("恢复记录或新凭据目录无法核对；默认设备未修改。"); return false; }
    if (!directRestorePermitted(journal.holdOutputUntilExplicitRestore, explicitDirectRestore))
    { detail = u("本次保留入口要求明确选择“恢复原输出 · 绕过 MASTER”；普通停止或关闭不会恢复直出。"); return false; }
    if (origin == DefaultRecoveryOrigin::currentDesktop
        && (!journalIsCurrentDesktop(journal) || !oldAudioOwnersGone(journal)
            || !sameImageFile(exe.getFullPathName().toWideCharPointer(), processImage(GetCurrentProcess()))))
    { detail = u("本窗口身份或音频进程结束状态无法核对；默认设备未修改。"); return false; }
    if (process) { CloseHandle(process); process = nullptr; }
    if (restoreEvent) { CloseHandle(restoreEvent); restoreEvent = nullptr; }
    if (userRestoreEvent) { CloseHandle(userRestoreEvent); userRestoreEvent = nullptr; }
    if (outputSwitchEvent) { CloseHandle(outputSwitchEvent); outputSwitchEvent = nullptr; }
    outputSwitchToken.clear(); outputSwitchDirectory = juce::File{}; outputSwitchDeadline = 0; outputSwitchBound = false;
    holdOutputUntilExplicitRestore = journal.holdOutputUntilExplicitRestore;
    heldResumeAttempt = false;
    latest = juce::var{}; phase = "starting"; detail.clear(); exited = true; restoreRequested = false; lastRevision = 0;
    directory = freshDirectory; recoveryJournal = source; statusFile = directory.getChildFile("status.json");
    if (directory.createDirectory().failed() || !noReparse(directory))
    { detail = u("无法建立本次恢复凭据目录；默认设备未修改。"); return false; }
    auto command = quote(exe.getFullPathName())
        + (origin == DefaultRecoveryOrigin::currentDesktop ? L" --default-output-owned-recovery " : L" --default-output-recovery ")
        + quote(source.getFullPathName()) + L" " + quote(statusFile.getFullPathName());
    if (explicitDirectRestore) command += L" --confirm-direct-output";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    launchedAt = GetTickCount64();
    if (command.size() >= 32767 || !CreateProcessW(exe.getFullPathName().toWideCharPointer(), command.data(),
        nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child))
    { detail = u("无法启动输出恢复进程。Win32 ") + juce::String(GetLastError()); return false; }
    CloseHandle(child.hThread); process = child.hProcess; guardianPid = child.dwProcessId; guardianCreated = creation(process); exited = false;
    if (!guardianCreated) { detail = u("恢复进程身份尚未确认；等待其退出凭据。"); return false; }
    detail = u("正在核对上次接管记录；尚未确认默认输出恢复。"); return true;
}
void DefaultOutputLease::requestRestore()
{
    restoreRequested = true;
    if (restoreEvent && !SetEvent(restoreEvent)) detail = u("无法发送默认输出恢复信号。Win32 ") + juce::String(GetLastError());
}
bool DefaultOutputLease::outputSwitchPending() const
{
    if (outputSwitchToken.isEmpty() || restoreRequested || exited) return false;
    if (latest["outputSwitchToken"] != juce::var(outputSwitchToken)) return true;
    const auto state = latest["outputSwitchPhase"].toString();
    return state != "active" && state != "cancelled" && state != "failed";
}
bool DefaultOutputLease::beginOutputSwitch(const juce::String& physical)
{
    if (!active() || outputSwitchPending() || !outputSwitchEvent || latest["outputSwitchSupported"] != juce::var(true)
        || !process || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || creation(process) != guardianCreated) return false;
    Journal source;
    if (!readJournal(journal(), source) || source.guardian != guardianPid || source.guardianCreated != guardianCreated
        || source.desktop != GetCurrentProcessId() || source.desktopCreated != creation(GetCurrentProcess())
        || latest["routePid"] != source.record["request"]["routePid"] || latest["routeCreated"] != source.record["request"]["routeCreated"]
        || latest["physicalId"] != source.record["request"]["physicalId"]) return false;
    const auto token = juce::Uuid().toString(); const auto deadline = GetTickCount64() + outputSwitchMs;
    auto* fields = new juce::DynamicObject; juce::var request(fields);
    fields->setProperty("schema", "aura-normal-output-switch-v1"); fields->setProperty("token", token);
    fields->setProperty("sourceJournalRecord", source.record.clone()); fields->setProperty("toPhysicalId", physical);
    fields->setProperty("deadline", juce::String(deadline));
    NormalOutputSwitchRequest parsed;
    const auto transaction = source.path.getParentDirectory().getChildFile("generation-" + token);
    if (!parseNormalOutputSwitchRequest(request, source, GetTickCount64(), parsed) || transaction.exists()
        || transaction.createDirectory().failed() || !noReparse(transaction)
        || !writeJson(transaction.getChildFile("output-switch-request.json"), request, true)) return false;
    auto* notification = new juce::DynamicObject; notification->setProperty("token", token);
    const auto stagedMailbox = transaction.getChildFile("output-switch-mailbox.json");
    if (!writeJson(stagedMailbox, juce::var(notification), true)
        || !MoveFileExW(stagedMailbox.getFullPathName().toWideCharPointer(),
            source.path.getSiblingFile("output-switch-mailbox.json").getFullPathName().toWideCharPointer(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
        || !SetEvent(outputSwitchEvent)) return false;
    outputSwitchToken = token; outputSwitchDirectory = transaction; outputSwitchDeadline = deadline; outputSwitchBound = false;
    return true;
}
bool DefaultOutputLease::outputSwitchArmed() const
{
    return outputSwitchPending() && active() && !outputSwitchBound && GetTickCount64() < outputSwitchDeadline
        && latest["outputSwitchToken"] == juce::var(outputSwitchToken) && latest["outputSwitchPhase"] == juce::var("armed");
}
bool DefaultOutputLease::bindOutputSwitch(const juce::File& routeStatus, DWORD routePid, uint64_t routeCreated,
    const std::wstring& gate, const std::wstring& physical)
{
    if (!outputSwitchArmed()) return false;
    Journal source; NormalOutputSwitchRequest change; juce::var request;
    if (!readJournal(journal(), source) || !boundedJson(outputSwitchDirectory.getChildFile("output-switch-request.json"), request)
        || !parseNormalOutputSwitchRequest(request, source, GetTickCount64(), change)) return false;
    auto* fields = new juce::DynamicObject; juce::var binding(fields);
    fields->setProperty("token", outputSwitchToken); fields->setProperty("routeStatus", routeStatus.getFullPathName());
    fields->setProperty("routePid", juce::int64(routePid)); fields->setProperty("routeCreated", juce::String(routeCreated));
    fields->setProperty("entryGate", juce::String(gate.c_str())); fields->setProperty("physicalId", juce::String(physical.c_str()));
    if (!validNormalOutputSwitchBinding(binding, change, source)
        || !writeJson(outputSwitchDirectory.getChildFile("output-switch-binding.json"), binding, true)) return false;
    outputSwitchBound = true; return true;
}
void DefaultOutputLease::cancelOutputSwitch()
{
    if (!outputSwitchPending()) return;
    auto* fields = new juce::DynamicObject; fields->setProperty("token", outputSwitchToken);
    if (!writeJson(outputSwitchDirectory.getChildFile("output-switch-cancel.json"), juce::var(fields), true)) requestRestore();
}
bool DefaultOutputLease::requestUserRestore()
{
    // A stale/exited guardian cannot consume this one-lease consent. Recovery
    // after its exit uses the separately confirmed journal-recovery entry point.
    if (heldResumeAttempt)
    { detail = u("请先停止处理，再单独选择恢复原输出；接回守护不会写入直出角色。"); return false; }
    if (!process || exited || !guardianCreated || !restoreEvent
        || WaitForSingleObject(process, 0) != WAIT_TIMEOUT || creation(process) != guardianCreated) return false;
    if (holdOutputUntilExplicitRestore && (!userRestoreEvent || !SetEvent(userRestoreEvent)))
    { detail = u("无法发送明确恢复原输出的独立信号；尚未请求直出恢复。"); return false; }
    restoreRequested = true;
    if (!SetEvent(restoreEvent))
    { detail = u("无法发送默认输出恢复信号。Win32 ") + juce::String(GetLastError()); return false; }
    return true;
}
void DefaultOutputLease::poll()
{
    if (!process || exited) return;
    auto accept = [&](const juce::File& file)
    {
        juce::String error; const auto value = SystemRoute::readStatus(file, error);
        if (error.isNotEmpty() || value["schema"].toString() != "aura-default-output-guardian-v1"
            || static_cast<juce::int64>(value["ownerPid"]) != guardianPid || value["ownerCreated"].toString() != juce::String(guardianCreated)
            || !(value["revision"].isInt() || value["revision"].isInt64()) || static_cast<juce::int64>(value["revision"]) <= 0
            || (heldResumeAttempt && (value["journal"].toString() != recoveryJournal.getFullPathName()
                || value["custodyGeneration"].toString() != directory.getFileName().substring(11)))) return;
        if (value.hasProperty("custodyGeneration") && (!heldResumeAttempt || value.hasProperty("sourceJournalRecord")))
        {
            Journal published;
            if (!parseJournalRecord(journal(), value["sourceJournalRecord"], published)
                || published.guardian != guardianPid || published.guardianCreated != guardianCreated
                || published.generation != value["custodyGeneration"].toString()) return;
        }
        const auto revision = uint64_t(static_cast<juce::int64>(value["revision"]));
        if (revision > lastRevision)
        { lastRevision = revision; latest = value; phase = value["phase"].toString(); detail = value["message"].toString(); }
    };
    accept(statusFile);
    const DWORD wait = WaitForSingleObject(process, 0);
    if (wait == WAIT_OBJECT_0)
    {
        // A producer can publish and exit after our first read. Its separate
        // immutable outcome has no live writer; accept the exact final receipt.
        accept(directory.getChildFile("outcome.json"));
        Journal finalAuthority;
        if (readJournal(journal(), finalAuthority) && finalAuthority.guardian == guardianPid
            && finalAuthority.guardianCreated == guardianCreated && finalAuthority.generation.isNotEmpty())
            accept(currentOutcome(finalAuthority));
        const auto held = [&] { return phase == "stopped-held" && latest["terminal"].isBool() && bool(latest["terminal"])
            && latest["holdOutputUntilExplicitRestore"].isBool() && bool(latest["holdOutputUntilExplicitRestore"])
            && latest["restorationComplete"].isBool() && !bool(latest["restorationComplete"]); };
        if (phase != "restored" && phase != "faulted" && !held()) accept(statusFile);
        exited = true;
        if (phase != "restored" && phase != "faulted" && !held())
        { phase = "faulted"; detail = u("恢复守护进程已退出，但没有可信恢复结果。请核对 ") + journal().getFullPathName(); }
    }
    else if (wait == WAIT_FAILED)
    { detail = u("无法核对守护进程是否退出；默认设备恢复尚未确认。"); requestRestore(); }
    else if (phase == "starting" && GetTickCount64() - launchedAt >= startupMs)
    {
        if (recoveryJournal != juce::File{} && !heldResumeAttempt) detail = u("上次输出恢复核对未及时完成；等待实际结果。");
        else { requestRestore(); detail = u("恢复守护进程启动超时，已请求取消；等待实际恢复结果。"); }
    }
}
bool DefaultOutputLease::restorationConfirmedForShutdown() const
{
    if (!process) return guardianPid == 0 && latest.isVoid();
    DWORD code = STILL_ACTIVE;
    return exited && WaitForSingleObject(process, 0) == WAIT_OBJECT_0
        && GetExitCodeProcess(process, &code) && code == 0 && phase == "restored"
        && latest["terminal"].isBool() && bool(latest["terminal"])
        && latest["restorationComplete"].isBool() && bool(latest["restorationComplete"]);
}

bool systemDeviceLossFault(const juce::var& value) noexcept
{
    const auto reason = value["reason"].toString();
    if (reason != "capture-fault" && reason != "render-fault") return false;
    const auto error = value["error"], endpointError = value[reason == "capture-fault" ? "captureError" : "renderError"];
    if ((!error.isInt() && !error.isInt64()) || (!endpointError.isInt() && !endpointError.isInt64())) return false;
    const auto code = static_cast<juce::int64>(error);
    return code >= INT32_MIN && code < 0 && code == static_cast<juce::int64>(endpointError)
        && (uint32_t(code) == 0x88890004u || uint32_t(code) == 0x88890026u);
}

bool validSystemRecoveryRoles(const juce::var& value)
{
    Roles roles;
    return parseRoles(value["originalRenderIds"], value["originalCaptureIds"], roles);
}
juce::var querySystemRecoveryRoles()
{
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Apartment { HRESULT value; ~Apartment() { if (SUCCEEDED(value)) CoUninitialize(); } } com{apartment};
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return {};
    ComPtr<IMMDeviceEnumerator> enumerator; Roles roles;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))
        || FAILED(readRoles(*enumerator.Get(), roles))) return {};
    auto* value = new juce::DynamicObject;
    value->setProperty("originalRenderIds", ids(roles.render)); value->setProperty("originalCaptureIds", ids(roles.capture));
    return juce::var(value);
}

juce::var DefaultOutputLease::systemRecoveryBaseline() const
{
    Roles original;
    if (holdOutputUntilExplicitRestore || !active() || !latest["systemRecoveryWaitEnabled"].isBool() || !bool(latest["systemRecoveryWaitEnabled"])
        || !parseRoles(latest["originalRenderIds"], latest["originalCaptureIds"], original)
        || latest["journal"].toString() != journal().getFullPathName()) return {};
    return latest;
}
bool DefaultOutputLease::systemRecoveryRestored(const juce::var& baseline) const
{
    Roles original, restoredRoles;
    return exited && terminalRestored(latest) && latest["journal"].toString() == journal().getFullPathName()
        && baseline["journal"] == latest["journal"] && baseline["ownerPid"] == latest["ownerPid"]
        && baseline["ownerCreated"] == latest["ownerCreated"]
        && parseRoles(baseline["originalRenderIds"], baseline["originalCaptureIds"], original)
        && parseRoles(latest["originalRenderIds"], latest["originalCaptureIds"], restoredRoles)
        && allRolesSame(original, restoredRoles);
}

int runDefaultOutputGuardian(const juce::File& configFile, const juce::File& statusFile)
{
    const auto directory = configFile.getParentDirectory();
    if (!configFile.existsAsFile() || configFile.getSize() <= 0 || configFile.getSize() >= 65536
        || statusFile.exists() || statusFile.getParentDirectory() != directory || configFile == statusFile) return 2;
    auto config = juce::JSON::parse(configFile); uint64_t revision = 0; bool changed = false, restored = false;
    const bool resumingHeld = config.hasProperty("heldResume");
    const auto resumeDescriptor = config["heldResume"];
    const auto authority = resumingHeld && resumeDescriptor["journal"].isString()
        && juce::File::isAbsolutePath(resumeDescriptor["journal"].toString())
        ? juce::File(resumeDescriptor["journal"].toString()) : directory.getChildFile("journal.json");
    auto generation = resumingHeld ? directory.getFileName().substring(11) : juce::String{};
    Journal previous; HeldOutputChange outputChange; juce::var currentAuthorityRecord;
    bool inheritedCustody = false, custodyCommitUncertain = false;
    bool holdOutputUntilExplicitRestore = false, directRestoreRequested = false, releaseConfirmed = false;
    juce::String switchToken, switchPhase;
    uint64_t switchDeadline = 0;
    bool switchSupported = false, switchOtherReleased = true;
    juce::String problem; juce::Array<juce::var> operations;
    Roles original; bool originalKnown = false; uint64_t recoveryWaitDeadline = 0;
    SystemRecoveryOptions recovery;
    const auto ownerCreated = creation(GetCurrentProcess());
    auto publish = [&](const char* phase, const juce::String& message, bool terminal, const char* reason = nullptr)
    {
        auto* object = new juce::DynamicObject; juce::var report(object);
        object->setProperty("schema", "aura-default-output-guardian-v1"); object->setProperty("revision", juce::int64(++revision));
        object->setProperty("ownerPid", juce::int64(GetCurrentProcessId())); object->setProperty("ownerCreated", juce::String(ownerCreated));
        object->setProperty("phase", phase); object->setProperty("message", message); object->setProperty("terminal", terminal);
        if (reason) object->setProperty("reason", reason);
        object->setProperty("takeoverApplied", changed); object->setProperty("restorationComplete", restored);
        object->setProperty("journal", authority.getFullPathName()); object->setProperty("operations", operations);
        if (!generation.isEmpty())
        {
            object->setProperty("custodyGeneration", generation);
            object->setProperty("custodyInherited", inheritedCustody);
            if (custodyCommitUncertain) object->setProperty("custodyCommitUncertain", true);
            if (!currentAuthorityRecord.isVoid()) object->setProperty("sourceJournalRecord", currentAuthorityRecord);
        }
        object->setProperty("nonAtomicWindowsRoles", true);
        object->setProperty("outputSwitchSupported", switchSupported);
        if (switchToken.isNotEmpty())
        {
            object->setProperty("outputSwitchToken", switchToken); object->setProperty("outputSwitchPhase", switchPhase);
            object->setProperty("outputSwitchDeadline", juce::String(switchDeadline));
        }
        if (holdOutputUntilExplicitRestore)
        {
            object->setProperty("holdOutputUntilExplicitRestore", true);
            object->setProperty("directRestoreExplicitlyRequested", directRestoreRequested);
            object->setProperty("directRestoreConfirmationRequired", !directRestoreRequested
                && (changed || inheritedCustody || custodyCommitUncertain) && !restored);
            object->setProperty("routeReleaseConfirmed", releaseConfirmed);
        }
        if (originalKnown || reason)
        {
            object->setProperty("routePid", config["routePid"]); object->setProperty("routeCreated", config["routeCreated"]);
        }
        if (originalKnown)
        {
            object->setProperty("originalRenderIds", ids(original.render)); object->setProperty("originalCaptureIds", ids(original.capture));
            object->setProperty("targetRenderId", config["targetRenderId"]); object->setProperty("captureId", config["captureId"]);
            object->setProperty("physicalId", config["physicalId"]); object->setProperty("sourceMode", leaseSourceMode(config));
            object->setProperty("systemRecoveryWaitEnabled", recovery.waitForDeviceReturn);
            if (recoveryWaitDeadline) object->setProperty("systemRecoveryDeadlineTick", juce::String(recoveryWaitDeadline));
        }
        // The final receipt is separate and immutable, so a contended live
        // status file cannot erase the restoration result or failure details.
        const auto outcomeDirectory = generation.isEmpty() ? directory : authority.getParentDirectory().getChildFile("generation-" + generation);
        const bool durable = !terminal || writeJson(outcomeDirectory.getChildFile("outcome.json"), report, true);
        const bool status = writeJson(statusFile, report, false);
        return durable && status;
    };
    auto fail = [&](const juce::String& message) { publish("faulted", message, true); return 2; };
    if (resumingHeld && (!uuidName(directory.getFileName(), "generation-")
        || !readHeldResume(resumeDescriptor, previous, &outputChange) || authority != previous.path
        || directory.getParentDirectory() != authority.getParentDirectory()
        || authority.getParentDirectory().getParentDirectory().getParentDirectory()
            != juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("AURA/Routes")
        || !noReparse(directory))) return fail(u("保留入口记录或本次代际目录无法核对；未授权启动。"));
    if (!ownerCreated || !config.isObject() || !validLeaseOutputBinding(config) || !validOutputSwitchCapability(config)
        || !text(config["routeStatus"]) || !text(config["restoreEvent"]) || !text(config["routeCreated"])
        || !text(config["desktopCreated"]) || !text(config["startupDeadline"]) || !text(config["targetRenderId"])
        || !text(config["captureId"]) || !text(config["physicalId"])) return fail(u("默认输出接管请求无效；默认设备未修改。"));
    if (config.hasProperty("entryGate") && !config["entryGate"].isString())
        return fail(u("启动信号无效；默认设备未修改。"));
    const auto recoveryCheckAt = GetTickCount64();
    if (!parseDirectRestorePolicy(config, holdOutputUntilExplicitRestore) || !parseSystemRecovery(config, recovery)
        || (holdOutputUntilExplicitRestore && recovery.expected) || (recovery.expected &&
        (recovery.deadline <= recoveryCheckAt || recovery.deadline - recoveryCheckAt > 30000)))
        return fail(u("系统接回条件无效或已过期；默认设备未修改。"));
    std::optional<OrdinaryPlaybackDefaults> expectedPlayback;
    if (!parseExpectedPlayback(config, expectedPlayback) || (expectedPlayback && recovery.expected))
        return fail(u("本次准备的 Windows 输出未能核对。"));
    // The verified pair lives in originalRenderIds in all existing journals.
    // This launch condition must not be inherited by later lease generations.
    config.getDynamicObject()->removeProperty("expectedOrdinaryRenderIds");
    // Holding is terminal, never a device-return wait or automatic re-entry.
    recovery.waitForDeviceReturn = deviceReturnWaitPermitted(holdOutputUntilExplicitRestore, recovery.waitForDeviceReturn);
    const auto sourceMode = leaseSourceMode(config);
    const auto asioSystemEntry = config["asioSystemEntry"];
    if (sourceMode.isEmpty() || !leaseEntryGateAllowed(sourceMode, config["entryGate"].toString().isNotEmpty(), asioSystemEntry))
        return fail(u("入口模式或启动信号无效；默认设备未修改。"));
    const auto number = [](const juce::var& v)
    {
        const auto parsed = v.toString().getLargeIntValue();
        return parsed > 0 && v.toString() == juce::String(parsed) ? uint64_t(parsed) : uint64_t(0);
    };
    const auto routePid64 = static_cast<juce::int64>(config["routePid"]), desktopPid64 = static_cast<juce::int64>(config["desktopPid"]);
    if (routePid64 <= 0 || routePid64 > MAXDWORD || desktopPid64 <= 0 || desktopPid64 > MAXDWORD || routePid64 == desktopPid64)
        return fail(u("接管进程身份无效；默认设备未修改。"));
    DWORD routePid = DWORD(routePid64); const DWORD desktopPid = DWORD(desktopPid64);
    auto entryName = config["entryGate"].toString();
    const bool staged = entryName.isNotEmpty();
    if (resumingHeld && (!holdOutputUntilExplicitRestore || !staged || !asioSystemEntry.isVoid()
        || config.hasProperty("systemRecovery") || !sameHeldTransition(previous.record["request"], config, outputChange)))
        return fail(u("接回必须保留原声路和手动恢复策略，并等待独占启动授权。"));
    Handle entryGate;
    if (staged)
    {
        if (!validEntryName(entryName, routePid)) return fail(u("启动信号身份不匹配；默认设备未修改。"));
        entryGate.value = OpenEventW(EVENT_MODIFY_STATE, FALSE, entryName.toWideCharPointer());
        if (!entryGate.value) return fail(u("无法打开本次启动信号；默认设备未修改。"));
    }
    uint64_t routeCreated = number(config["routeCreated"]);
    const uint64_t desktopCreated = number(config["desktopCreated"]), deadline = number(config["startupDeadline"]);
    const std::wstring target = config["targetRenderId"].toString().toWideCharPointer(), capture = config["captureId"].toString().toWideCharPointer();
    std::wstring physical = config["physicalId"].toString().toWideCharPointer();
    if (!routeCreated || !desktopCreated || !deadline || deadline > GetTickCount64() + startupMs
        || !leaseEndpointBinding(sourceMode, capture, target, physical))
        return fail(u("设备或进程身份不完整；默认设备未修改。"));
    Handle route{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, routePid)};
    Handle desktop{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, desktopPid)};
    Handle restoreEvent{OpenEventW(SYNCHRONIZE, FALSE, config["restoreEvent"].toString().toWideCharPointer())};
    Handle userRestoreEvent;
    Handle switchEvent;
    if (config.hasProperty("outputSwitchEvent"))
    {
        switchEvent.value = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, config["outputSwitchEvent"].toString().toWideCharPointer());
        if (!switchEvent.value) return fail(u("无法核对本次输出切换信号；默认设备未修改。"));
        switchSupported = true;
    }
    if (holdOutputUntilExplicitRestore)
    {
        userRestoreEvent.value = OpenEventW(SYNCHRONIZE, FALSE, config["userRestoreEvent"].toString().toWideCharPointer());
        if (!userRestoreEvent.value) return fail(u("无法核对本次明确恢复原输出的独立信号；默认设备未修改。"));
    }
    auto restorePermitted = [&]
    {
        // A resume transfers held custody only. Direct restoration is a later
        // stopped recovery action, never a write by this resume helper.
        if (resumingHeld) { directRestoreRequested = false; return false; }
        directRestoreRequested = holdOutputUntilExplicitRestore && userRestoreEvent.value
            && WaitForSingleObject(userRestoreEvent.value, 0) == WAIT_OBJECT_0;
        return directRestorePermitted(holdOutputUntilExplicitRestore, directRestoreRequested);
    };
    if (!route.value || !desktop.value || !restoreEvent.value || creation(route.value) != routeCreated || creation(desktop.value) != desktopCreated)
        return fail(u("无法核对本次桌面与路由进程身份；默认设备未修改。"));
    Handle retainedParent;
    if (resumingHeld)
    {
        Journal parent; parent.desktop = desktopPid; parent.desktopCreated = desktopCreated;
        if (!bindCurrentDesktop(parent, retainedParent)) return fail(u("接回助手的实际父窗口无法核对；未授权启动。"));
    }
    const auto name = mutexName(); if (name.isEmpty()) return fail(u("无法核对当前用户；默认设备未修改。"));
    Handle mutex{CreateMutexW(nullptr, FALSE, name.toWideCharPointer())};
    if (!mutex.value) return fail(u("无法建立本次接管互斥锁；默认设备未修改。"));
    const DWORD locked = WaitForSingleObject(mutex.value, 0);
    if (locked != WAIT_OBJECT_0 && locked != WAIT_ABANDONED) return fail(u("当前用户已有默认输出接管；本次未修改设备。"));
    // Process exit releases this mutex, including all early failure paths.
    if (resumingHeld)
    {
        Journal checked; bool uncertain = false;
        if (!readJournal(authority, checked) || !sameRecord(checked.record, previous.record)
            || !heldResumeOwnersReleased(previous, desktopPid, desktopCreated)
            || completedJournal(previous, uncertain) || uncertain)
            return fail(u("取得接管锁后原记录、旧进程或恢复状态已变化；未授权启动。"));
    }
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Apartment { HRESULT result; ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); } } com{apartment};
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return fail(u("无法初始化恢复守护进程；默认设备未修改。"));
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<PolicyConfig> policy;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr) && !resumingHeld) hr = CoCreateInstance(policyClass, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy));
    if (FAILED(hr)) return fail(u("Windows 默认输出兼容接口不可用。HRESULT ") + juce::String::toHexString(uint32_t(hr)));
    if (!activeEndpoint(*enumerator.Get(), target, eRender)
        || !activeEndpoint(*enumerator.Get(), capture, sourceMode == "loopback" ? eRender : eCapture)
        || !activeEndpoint(*enumerator.Get(), physical, eRender)) return fail(u("所选精确设备当前不可用；默认设备未修改。"));
    juce::File routeStatus(config["routeStatus"].toString());
    uint64_t routeRevision = 0, highestRouteRevision = 0, advancedAt = GetTickCount64(); bool routeAdvanced = false;
    juce::var lastRouteStatus;
    auto alive = [&] { return WaitForSingleObject(route.value, 0) == WAIT_TIMEOUT && WaitForSingleObject(desktop.value, 0) == WAIT_TIMEOUT
        && WaitForSingleObject(restoreEvent.value, 0) == WAIT_TIMEOUT; };
    auto healthy = [&]
    {
        juce::String error; const auto value = SystemRoute::readStatus(routeStatus, error);
        if (error.isNotEmpty())
            return (error == "Status file busy; retry." || error == "Status file unavailable.")
                && routeAdvanced && GetTickCount64() - advancedAt < freshnessMs;
        lastRouteStatus = value;
        const auto next = matchingRouteRevision(value, routePid, routeCreated, capture, physical, sourceMode, asioSystemEntry);
        const bool regressed = next && next < highestRouteRevision;
        highestRouteRevision = std::max(highestRouteRevision, next);
        if (!next || regressed || !value["terminal"].isBool() || bool(value["terminal"]) || !value["error"].isInt() || int(value["error"]) != 0
            || !value["captureError"].isInt() || int(value["captureError"]) < 0
            || !value["renderError"].isInt() || int(value["renderError"]) < 0
            || !value["externalFault"].isInt() || int(value["externalFault"]) < 0
            || (value["phase"].toString() != "priming" && value["phase"].toString() != "running")
            || !value["capturePhase"].isInt() || !value["renderPhase"].isInt()
            || int(value["capturePhase"]) != int(WasapiBackend::Phase::active) || int(value["renderPhase"]) != int(WasapiBackend::Phase::active)
            || !healthyAsioOutput(value, asioSystemEntry)) return false;
        if (next < routeRevision) return false;
        if (next > routeRevision)
        { routeAdvanced = routeRevision != 0; routeRevision = next; advancedAt = GetTickCount64(); }
        return routeAdvanced && GetTickCount64() - advancedAt < freshnessMs;
    };
    uint64_t armedRevision = 0, armedAt = GetTickCount64(); bool armedAdvanced = false;
    auto armed = [&]
    {
        juce::String error; const auto value = SystemRoute::readStatus(routeStatus, error);
        // Admission never infers readiness from a contended status file.
        if (error.isNotEmpty()) return false;
        lastRouteStatus = value;
        const auto next = matchingRouteRevision(value, routePid, routeCreated, capture, physical, sourceMode, asioSystemEntry);
        const bool regressed = next && next < highestRouteRevision;
        highestRouteRevision = std::max(highestRouteRevision, next);
        if (!next || regressed || !preparedEntryState(value, entryName, asioSystemEntry)) return false;
        if (next < armedRevision) return false;
        if (next > armedRevision)
        { armedAdvanced = armedRevision != 0; armedRevision = next; armedAt = GetTickCount64(); }
        return armedAdvanced && GetTickCount64() - armedAt < freshnessMs;
    };
    auto admitted = [&] { return staged ? armed() : healthy(); };
    if (!publish("starting", u("正在核对本次路由与独立恢复进程；默认设备未修改。"), false)) return 2;
    HANDLE waits[]{restoreEvent.value, route.value, desktop.value};
    while (alive() && GetTickCount64() < deadline && !admitted()) WaitForMultipleObjects(3, waits, FALSE, 100);
    if (!alive() || GetTickCount64() >= deadline || !admitted())
    {
        if (resumingHeld) return fail(u("接回准备已取消；原入口与原恢复记录保持，未授权音频启动。"));
        restored = true; publish("restored", u("接管已取消；默认设备未修改。"), true); return 0;
    }
    Roles beforeCustody;
    if (FAILED(readRoles(*enumerator.Get(), beforeCustody))) return fail(u("无法核对播放与录音的全部默认角色；默认设备未修改。"));
    if (expectedPlayback && (!same((*expectedPlayback)[0], beforeCustody.render[0])
        || !same((*expectedPlayback)[1], beforeCustody.render[1])))
    {
        publish("faulted", u("启动期间 Windows 默认播放设备已变化。请核对输出后重新接通。"),
            true, "ordinary-playback-changed");
        return 2;
    }
    original = resumingHeld ? previous.original : beforeCustody;
    originalKnown = true;
    // Check inside the guardian after admission, not just before helper launch.
    if (recovery.expected && (!allRolesSame(recovery.original, original) || GetTickCount64() >= recovery.deadline))
        return fail(u("等待期间 Windows 默认角色已变化或接回已过期；未接管输出。"));
    if (!resumingHeld && (same(original.render[0], target) || same(original.render[1], target)))
        return fail(asioSystemEntry.isVoid()
            ? u("Windows 已默认使用所选接管播放端。请先设回原播放设备，再启动接管以便停止后恢复。")
            : u("Windows 已默认使用所选接管播放端。请先显式处理已有恢复记录，或手动设回日常输出，再启动接管；不会将虚拟入口当作本次原输出。"));
    auto* baseline = new juce::DynamicObject; juce::var journal(baseline);
    auto durableRequest = config.clone(); durableRequest.getDynamicObject()->removeProperty("heldResume");
    const bool outputBound = resumingHeld && (outputChange.requested
        || previous.record["schema"] == juce::var("aura-default-output-journal-v4"));
    baseline->setProperty("schema", resumingHeld ? (outputBound ? "aura-default-output-journal-v4" : "aura-default-output-journal-v3")
        : asioSystemEntry.isVoid() ? "aura-default-output-journal-v1" : "aura-default-output-journal-v2");
    baseline->setProperty("request", durableRequest);
    baseline->setProperty("originalRenderIds", ids(original.render)); baseline->setProperty("originalCaptureIds", ids(original.capture));
    baseline->setProperty("adapter", "Undocumented PolicyConfig; separately read/written roles are not atomic CAS.");
    baseline->setProperty("guardianPid", juce::int64(GetCurrentProcessId())); baseline->setProperty("guardianCreated", juce::String(ownerCreated));
    if (resumingHeld)
    {
        if (!same(beforeCustody.render[0], target) || !same(beforeCustody.render[1], target)
            || !protectedSame(original, beforeCustody) || !heldResumeOwnersReleased(previous, desktopPid, desktopCreated))
            return fail(u("保留入口或受保护角色已变化，或旧音频尚未释放；未授权启动。"));
        baseline->setProperty("custodyGeneration", generation);
        baseline->setProperty("originJournalRecord", heldOriginRecord(previous).clone());
        if (outputBound)
        {
            auto* intent = new juce::DynamicObject;
            intent->setProperty("originPhysicalId", heldOriginRecord(previous)["request"]["physicalId"]);
            intent->setProperty("currentPhysicalId", config["physicalId"]);
            baseline->setProperty("outputBindingIntent", juce::var(intent));
        }
        if (!commitHeldCustody(previous, journal, directory, outputChange))
        {
            // Replacement can succeed before its final read fails. Resolve the
            // actual authority without reverting or granting the entry gate.
            Journal observed;
            if (readJournal(authority, observed))
            {
                if (sameRecord(observed.record, journal))
                { currentAuthorityRecord = observed.record; inheritedCustody = true; }
                else custodyCommitUncertain = !sameRecord(observed.record, previous.record);
            }
            else custodyCommitUncertain = true;
            return fail(u("接管记录提交未能完整核对；保持停止，请重新发现当前恢复记录。未回滚到旧身份。"));
        }
        currentAuthorityRecord = journal; inheritedCustody = true;
        auto* entry = new juce::DynamicObject;
        entry->setProperty("action", "held-custody-committed"); entry->setProperty("custodyGeneration", generation);
        entry->setProperty("previousGuardianPid", juce::int64(previous.guardian));
        entry->setProperty("previousGuardianCreated", juce::String(previous.guardianCreated));
        entry->setProperty("previousRoutePid", juce::int64(previous.route));
        entry->setProperty("previousRouteCreated", juce::String(previous.routeCreated));
        entry->setProperty("routePid", juce::int64(routePid)); entry->setProperty("routeCreated", juce::String(routeCreated));
        entry->setProperty("previousJournalArchive", directory.getChildFile("previous-journal.json").getFullPathName());
        entry->setProperty("defaultRoleWrites", 0); operations.add(juce::var(entry));
    }
    else
    {
        if (!writeJson(authority, journal, true)) return fail(u("无法完整保存原默认设备恢复记录；默认设备未修改。"));
        // The same owned record must remain usable for handback. A readable file
        // on a volume without verifiable ownership is insufficient authority.
        Journal installed;
        if (!readJournal(authority, installed) || !sameRecord(installed.record, journal))
            return fail(u("无法验证原默认设备的恢复记录。Windows 默认输出未修改。"));
    }
    currentAuthorityRecord = journal;
    auto record = [&](const char* action, int role, HRESULT result, const std::wstring& before)
    {
        auto* entry = new juce::DynamicObject; entry->setProperty("action", action); entry->setProperty("role", role);
        entry->setProperty("hresult", int(result)); entry->setProperty("before", juce::String(before.c_str())); operations.add(juce::var(entry));
    };
    // Ordinary roles may couple on this tested Windows build. Accept only an
    // original role ID or our explicit target, never a third party's choice.
    for (int role = 0; !resumingHeld && role < 2; ++role)
    {
        Roles current;
        if (!alive() || !admitted() || GetTickCount64() >= deadline
            || (recovery.expected && GetTickCount64() >= recovery.deadline) || FAILED(readRoles(*enumerator.Get(), current))
            || !protectedSame(original, current)) { problem = u("本次路由已停止、状态过期，或通信/录音默认设备发生变化。"); break; }
        bool allowed = true;
        for (size_t i = 0; i < 2; ++i) allowed &= same(current.render[i], original.render[i]) || (changed && same(current.render[i], target));
        if (!allowed) { problem = u("Windows 默认设备已被外部修改；保留外部选择。"); break; }
        if (same(current.render[size_t(role)], target)) continue;
        hr = policy->SetDefaultEndpoint(target.c_str(), ERole(role));
        // Even a failed HRESULT may follow a mutation: always inspect/restore.
        changed = true; record("takeover", role, hr, current.render[size_t(role)]);
        if (FAILED(hr)) { problem = u("默认输出接管失败。HRESULT ") + juce::String::toHexString(uint32_t(hr)); break; }
    }
    Roles current;
    if (problem.isEmpty() && (FAILED(readRoles(*enumerator.Get(), current)) || !same(current.render[0], target)
        || !same(current.render[1], target) || !protectedSame(original, current))) problem = u("默认输出接管结果未能核对。");
    if (staged && problem.isEmpty())
    {
        Journal installed; Roles gateRoles;
        if (!alive() || GetTickCount64() >= deadline || !armed()
            || (resumingHeld && (!readJournal(authority, installed) || !sameRecord(installed.record, currentAuthorityRecord)
                || FAILED(readRoles(*enumerator.Get(), gateRoles)) || !same(gateRoles.render[0], target)
                || !same(gateRoles.render[1], target) || !protectedSame(original, gateRoles))))
            problem = u("启动前路由、接管身份或默认角色状态失效。");
        else
        {
            auto* entry = new juce::DynamicObject;
            entry->setProperty("action", "entry-gate-opened"); entry->setProperty("routePid", juce::int64(routePid));
            entry->setProperty("routeCreated", juce::String(routeCreated)); entry->setProperty("routeRevision", juce::int64(armedRevision));
            entry->setProperty("capturePrepared", lastRouteStatus["capturePrepared"]); entry->setProperty("renderArmed", true);
            entry->setProperty("captureEverStarted", false); entry->setProperty("renderEverStarted", false);
            if (sourceMode == "loopback") entry->setProperty("keepAliveEverStarted", lastRouteStatus["keepAliveEverStarted"]);
            entry->setProperty("observedTickMs", juce::String(GetTickCount64()));
            const BOOL opened = SetEvent(entryGate.value);
            entry->setProperty("signaled", opened != FALSE); operations.add(juce::var(entry));
            if (!opened) problem = u("本次启动信号未能发送。");
        }
        // Default switching alone is not an active audio route. Require the
        // existing advancing, real capture/render predicate after the grant.
        while (problem.isEmpty() && alive() && GetTickCount64() < deadline && !healthy())
            WaitForMultipleObjects(3, waits, FALSE, 100);
        if (problem.isEmpty() && (!alive() || GetTickCount64() >= deadline || !healthy()))
            problem = u("独占输出启动未获确认；正在等待路由停止并恢复原输出。");
    }
    if (problem.isEmpty() && !publish("active", u("常规/媒体默认输出已指向所选播放端。"), false))
        problem = u("无法保存接管状态；正在恢复原默认设备。");
    auto performOutputSwitch = [&]() -> bool
    {
        Journal source; juce::var mailbox, request; NormalOutputSwitchRequest change;
        if (!ResetEvent(switchEvent.value))
        { problem = u("输出切换信号无法复位；正在恢复原输出。"); return false; }
        Handle parent;
        if (!readJournal(authority, source) || !sameRecord(source.record, currentAuthorityRecord)
            || source.guardian != GetCurrentProcessId() || source.guardianCreated != ownerCreated
            || !bindCurrentDesktop(source, parent) || !healthy()
            || !boundedJson(authority.getSiblingFile("output-switch-mailbox.json"), mailbox)
            || !onlyKeys(mailbox, {"token"}) || !mailbox["token"].isString() || !uuidName(mailbox["token"].toString()))
        { problem = u("输出切换的原守护、声路或窗口身份无法核对；正在恢复原输出。"); return false; }
        const auto transaction = authority.getParentDirectory().getChildFile("generation-" + mailbox["token"].toString());
        if (!boundedJson(transaction.getChildFile("output-switch-request.json"), request)
            || !parseNormalOutputSwitchRequest(request, source, GetTickCount64(), change)
            || change.token != mailbox["token"].toString()
            || !activeEndpoint(*enumerator.Get(), change.physical.toWideCharPointer(), eRender))
        { problem = u("输出切换目标、期限或原恢复记录已变化；正在恢复原输出。"); return false; }
        switchToken = change.token; switchDeadline = change.deadline; switchPhase = "armed";
        if (!publish("active", u("输出切换已核对；等待保存并释放原声路，系统入口保持。"), false))
        { problem = u("无法保存输出切换授权；正在恢复原输出。"); return false; }
        const auto bindingFile = transaction.getChildFile("output-switch-binding.json");
        const auto cancelFile = transaction.getChildFile("output-switch-cancel.json");
        Handle candidate, candidateGate;
        juce::var binding; juce::File candidateStatus;
        DWORD candidatePid = 0; uint64_t candidateCreated = 0, candidateRevision = 0, candidateHighest = 0, candidateAdvancedAt = 0;
        bool candidateAdvanced = false, candidateKnown = false, candidateGone = false, committed = false;
        RouteReleaseReceiptState oldRelease; oldRelease.revision = highestRouteRevision;
        auto sourceReleased = [&]
        {
            const auto wait = WaitForSingleObject(route.value, 0);
            if (wait == WAIT_OBJECT_0) return true;
            if (wait != WAIT_TIMEOUT || creation(route.value) != routeCreated) return false;
            juce::String error; const auto value = SystemRoute::readStatus(routeStatus, error);
            return error.isEmpty() && routeReleaseReceipt(value, routePid, routeCreated, capture, physical, oldRelease, sourceMode);
        };
        auto transactionAlive = [&]
        { return WaitForSingleObject(desktop.value, 0) == WAIT_TIMEOUT && creation(desktop.value) == desktopCreated
            && WaitForSingleObject(restoreEvent.value, 0) == WAIT_TIMEOUT; };
        auto rolesRetained = [&]
        {
            Roles value;
            return SUCCEEDED(readRoles(*enumerator.Get(), value)) && same(value.render[0], target)
                && same(value.render[1], target) && protectedSame(original, value);
        };
        auto acquireCandidate = [&]() -> bool
        {
            if (candidateKnown) return true;
            if (candidate.value) { CloseHandle(candidate.value); candidate.value = nullptr; }
            if (candidateGate.value) { CloseHandle(candidateGate.value); candidateGate.value = nullptr; }
            if (!boundedJson(bindingFile, binding) || !validNormalOutputSwitchBinding(binding, change, source)) return false;
            candidatePid = DWORD(juce::int64(binding["routePid"])); candidateCreated = decimal(binding["routeCreated"]);
            candidateStatus = juce::File(binding["routeStatus"].toString());
            candidate.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, candidatePid);
            if (!candidate.value)
            {
                candidateGone = exactProcess(candidatePid, candidateCreated) == Liveness::gone;
                candidateKnown = candidateGone; return candidateKnown;
            }
            if (creation(candidate.value) != candidateCreated) return false;
            if (WaitForSingleObject(candidate.value, 0) == WAIT_OBJECT_0)
            { candidateGone = candidateKnown = true; return true; }
            if (WaitForSingleObject(candidate.value, 0) != WAIT_TIMEOUT
                || !sameImageFile(processImage(candidate.value), processImage(GetCurrentProcess()))) return false;
            candidateKnown = true;
            candidateGate.value = OpenEventW(EVENT_MODIFY_STATE, FALSE, binding["entryGate"].toString().toWideCharPointer());
            return candidateGate.value != nullptr;
        };
        auto candidateArmed = [&]
        {
            if (!candidateKnown || candidateGone || WaitForSingleObject(candidate.value, 0) != WAIT_TIMEOUT || creation(candidate.value) != candidateCreated) return false;
            juce::String error; const auto value = SystemRoute::readStatus(candidateStatus, error);
            if (error.isNotEmpty()) return false;
            const auto next = matchingRouteRevision(value, candidatePid, candidateCreated, capture, change.physical.toWideCharPointer(), sourceMode);
            const bool regressed = next && next < candidateHighest; candidateHighest = std::max(candidateHighest, next);
            if (!next || regressed || !preparedEntryState(value, binding["entryGate"].toString(), {})) return false;
            if (next > candidateRevision)
            { candidateAdvanced = candidateRevision != 0; candidateRevision = next; candidateAdvancedAt = GetTickCount64(); }
            return candidateAdvanced && GetTickCount64() - candidateAdvancedAt < freshnessMs;
        };
        auto stopExact = [&](const juce::File& file)
        {
            juce::String ignored;
            return SystemRoute::signalStop(file, juce::File(juce::String(processImage(GetCurrentProcess()).c_str())), ignored);
        };
        const HANDLE cancellation[]{restoreEvent.value, desktop.value};
        uint64_t lastSwitchPublish = GetTickCount64();
        while (transactionAlive() && GetTickCount64() < change.deadline)
        {
            juce::var cancellationRecord;
            if (cancelFile.existsAsFile())
            {
                if (!boundedJson(cancelFile, cancellationRecord) || !onlyKeys(cancellationRecord, {"token"})
                    || cancellationRecord["token"] != juce::var(change.token))
                { problem = u("输出切换取消凭据无法核对；正在恢复原输出。"); break; }
                if (!bindingFile.existsAsFile() && healthy())
                {
                    switchPhase = "cancelled";
                    return publish("active", u("输出切换已取消；原声路继续。"), false);
                }
                problem = u("输出切换已取消；正在释放声路并恢复原输出。"); break;
            }
            if (!rolesRetained()) { problem = u("切换期间默认角色发生变化；未授权新声路。"); break; }
            if (bindingFile.existsAsFile())
            {
                if (!acquireCandidate()) { problem = u("新声路的原生身份或启动信号无法核对；未授权启动。"); break; }
                if (sourceReleased() && candidateArmed())
                {
                    Journal checked;
                    if (!transactionAlive() || cancelFile.existsAsFile() || GetTickCount64() >= change.deadline || !rolesRetained()
                        || !readJournal(authority, checked) || !sameRecord(checked.record, source.record)
                        || !sourceReleased() || !candidateArmed())
                    { problem = u("提交输出切换前原声路、默认角色或恢复权限失效。"); break; }
                    auto nextRequest = config.clone(); auto* nextFields = nextRequest.getDynamicObject();
                    for (const auto* key : {"routeStatus", "routePid", "routeCreated", "entryGate", "physicalId"})
                        nextFields->setProperty(key, binding[key]);
                    nextFields->setProperty("startupDeadline", juce::String(change.deadline));
                    auto nextRecord = source.record.clone(); auto* next = nextRecord.getDynamicObject();
                    next->setProperty("schema", "aura-default-output-journal-v4"); next->setProperty("request", nextRequest);
                    next->setProperty("custodyGeneration", change.token); next->setProperty("originJournalRecord", heldOriginRecord(source).clone());
                    auto* intent = new juce::DynamicObject;
                    intent->setProperty("originPhysicalId", heldOriginRecord(source)["request"]["physicalId"]);
                    intent->setProperty("currentPhysicalId", binding["physicalId"]); next->setProperty("outputBindingIntent", juce::var(intent));
                    const HeldOutputChange outputIntent{config["physicalId"].toString(), change.physical, true};
                    const bool complete = commitHeldCustody(source, nextRecord, transaction, outputIntent, true);
                    Journal observed;
                    if (!readJournal(authority, observed)) custodyCommitUncertain = true;
                    else if (sameRecord(observed.record, nextRecord)) committed = true;
                    else custodyCommitUncertain = !sameRecord(observed.record, source.record);
                    if (!committed) { problem = u("输出切换权限提交未能核对；未授权新声路，恢复记录保留。"); break; }
                    // Authority changes before the entry gate. From this point every
                    // health/release/restore check follows the new exact route.
                    CloseHandle(route.value); route.value = candidate.value; candidate.value = nullptr;
                    if (entryGate.value) CloseHandle(entryGate.value);
                    entryGate.value = candidateGate.value; candidateGate.value = nullptr;
                    config = nextRequest; routePid = candidatePid; routeCreated = candidateCreated;
                    routeStatus = candidateStatus; physical = change.physical.toWideCharPointer(); entryName = binding["entryGate"].toString();
                    waits[1] = route.value; generation = change.token; currentAuthorityRecord = nextRecord; inheritedCustody = true;
                    routeRevision = 0; highestRouteRevision = candidateHighest; routeAdvanced = false; advancedAt = GetTickCount64();
                    armedRevision = candidateRevision; armedAdvanced = candidateAdvanced; armedAt = candidateAdvancedAt;
                    switchPhase = "binding";
                    auto* operation = new juce::DynamicObject;
                    operation->setProperty("action", "normal-output-custody-committed"); operation->setProperty("custodyGeneration", generation);
                    operation->setProperty("previousRoutePid", source.record["request"]["routePid"]);
                    operation->setProperty("routePid", juce::int64(routePid)); operation->setProperty("routeCreated", juce::String(routeCreated));
                    operation->setProperty("defaultRoleWrites", 0); operations.add(juce::var(operation));
                    if (!complete || !transactionAlive() || cancelFile.existsAsFile() || GetTickCount64() >= change.deadline || !armed() || !rolesRetained()
                        || !readJournal(authority, checked) || !sameRecord(checked.record, currentAuthorityRecord)
                        || !publish("active", u("新输出身份已提交；正在授权准备好的声路。"), false) || !SetEvent(entryGate.value))
                    { problem = u("新输出提交后的启动条件失效；正在释放新声路并恢复原输出。"); break; }
                    while (transactionAlive() && GetTickCount64() < change.deadline && !healthy())
                        WaitForMultipleObjects(3, waits, FALSE, 50);
                    if (!transactionAlive() || GetTickCount64() >= change.deadline || !healthy() || !rolesRetained())
                    { problem = u("新输出未确认正常处理；正在释放新声路并恢复原输出。"); break; }
                    switchPhase = "active";
                    return publish("active", u("输出已切换；原停止及崩溃恢复策略保持。"), false);
                }
            }
            if (GetTickCount64() - lastSwitchPublish >= 250)
            {
                if (!publish("active", u("正在保存并切换输出；系统入口保持，原恢复策略未改变。"), false))
                { problem = u("输出切换等待凭据保存失败。"); break; }
                lastSwitchPublish = GetTickCount64();
            }
            WaitForMultipleObjects(2, cancellation, FALSE, 50);
        }
        switchPhase = "failed";
        if (problem.isEmpty()) problem = u("输出切换已取消或超时；正在释放声路并恢复原输出。");
        // Defensively retire the verified prepared candidate before restore.
        // In generic WASAPI its exclusive Initialize still waits for the gate;
        // a deadline or desktop death nevertheless is never release evidence.
        if (!committed && bindingFile.existsAsFile())
        {
            if (!candidateKnown) acquireCandidate();
            switchOtherReleased = candidateKnown;
            if (candidateKnown && !candidateGone)
            {
                stopExact(candidateStatus); RouteReleaseReceiptState release;
                const auto releaseDeadline = GetTickCount64() + handbackMs;
                for (;;)
                {
                    const auto waited = WaitForSingleObject(candidate.value, 0);
                    if (waited == WAIT_OBJECT_0) { switchOtherReleased = true; break; }
                    juce::String error; const auto value = SystemRoute::readStatus(candidateStatus, error);
                    switchOtherReleased = waited == WAIT_TIMEOUT && creation(candidate.value) == candidateCreated && error.isEmpty()
                        && routeReleaseReceipt(value, candidatePid, candidateCreated, capture, change.physical.toWideCharPointer(), release, sourceMode);
                    if (switchOtherReleased || GetTickCount64() >= releaseDeadline || waited == WAIT_FAILED) break;
                    WaitForSingleObject(candidate.value, 50);
                }
            }
        }
        stopExact(routeStatus);
        return false;
    };
    const char* handbackReason = nullptr;
    while (problem.isEmpty() && alive())
    {
        if (switchSupported && WaitForSingleObject(switchEvent.value, 0) == WAIT_OBJECT_0)
        {
            if (!performOutputSwitch()) break;
            if (!problem.isEmpty() || !alive()) break;
        }
        if (!healthy()) break;
        const auto rolesRead = readRoles(*enumerator.Get(), current);
        const bool playbackMoved = SUCCEEDED(rolesRead)
            && (!same(current.render[0], target) || !same(current.render[1], target));
        if (FAILED(rolesRead) || playbackMoved || !protectedSame(original, current))
        {
            if (playbackMoved) handbackReason = playbackLeftIngressReason;
            problem = FAILED(rolesRead) ? u("无法核对 Windows 默认设备；正在安全停止并检查恢复。")
                : u("默认设备被外部修改；仅恢复仍属本次接管的角色。");
            break;
        }
        if (!publish("active", u("常规/媒体默认输出已指向所选播放端。"), false))
        { problem = u("恢复进程状态保存失败；正在恢复原默认设备。"); break; }
        WaitForMultipleObjects(3, waits, FALSE, 250);
    }
    if (problem.isEmpty() && alive())
    {
        const auto stoppedPhase = lastRouteStatus["phase"].toString();
        const auto next = matchingRouteRevision(lastRouteStatus, routePid, routeCreated, capture, physical, sourceMode, asioSystemEntry);
        const bool normalDrain = next && next >= highestRouteRevision && lastRouteStatus["error"].isInt()
            && int(lastRouteStatus["error"]) == 0
            && (stoppedPhase == "draining" || stoppedPhase == "stopping" || stoppedPhase == "stopped");
        if (!normalDrain) problem = u("本次路由故障、状态无效或停止推进；正在核对播放设备释放。");
    }
    // A route may exit before the active loop reads its final fault. Only an
    // exact published endpoint error plus positively observed unavailability
    // of its own leg enables this opt-in wait. Invalidation with an active or
    // uncertain endpoint (including exclusive takeover) keeps legacy handback.
    if (recovery.waitForDeviceReturn && changed && WaitForSingleObject(restoreEvent.value, 0) == WAIT_TIMEOUT
        && WaitForSingleObject(desktop.value, 0) == WAIT_TIMEOUT)
    {
        juce::String error; const auto finalStatus = SystemRoute::readStatus(routeStatus, error);
        const auto finalRevision = matchingRouteRevision(finalStatus, routePid, routeCreated, capture, physical, sourceMode, asioSystemEntry);
        if (error.isEmpty() && finalRevision && finalRevision >= highestRouteRevision
            && deviceReturnFaultUnavailable(*enumerator.Get(), finalStatus, capture, physical, sourceMode))
            recoveryWaitDeadline = GetTickCount64() + 30000;
    }
    const auto handbackMessage = holdOutputUntilExplicitRestore
        ? u("正在等待 AURA 释放播放设备；未明确确认时将保留入口并结束守护。")
        : u("正在等待 AURA 释放播放设备，随后恢复原默认输出。");
    publish("restoring", handbackMessage, false, handbackReason);
    const auto handbackDeadline = GetTickCount64() + handbackMs;
    RouteReleaseReceiptState releaseState; releaseState.revision = highestRouteRevision;
    const char* releaseProof = nullptr;
    auto released = [&]
    {
        releaseProof = nullptr;
        if (!switchOtherReleased) return false;
        const auto wait = WaitForSingleObject(route.value, 0);
        if (wait == WAIT_OBJECT_0) { releaseProof = "route-exited"; return true; }
        if (wait != WAIT_TIMEOUT || creation(route.value) != routeCreated) return false;
        juce::String error; const auto value = SystemRoute::readStatus(routeStatus, error);
        if (error.isNotEmpty() || !routeReleaseReceipt(value, routePid, routeCreated, capture, physical, releaseState, sourceMode, asioSystemEntry))
            return false;
        releaseProof = "backend-stop-completed"; return true;
    };
    juce::String restoreProblem;
    const bool ownsDefaultRoles = changed || inheritedCustody;
    releaseConfirmed = !ownsDefaultRoles;
    uint64_t lastHandbackPublish = GetTickCount64();
    while (!releaseConfirmed)
    {
        releaseConfirmed = released();
        if (releaseConfirmed) break;
        const auto now = GetTickCount64();
        if (now >= handbackDeadline || WaitForSingleObject(route.value, 0) == WAIT_FAILED)
        { restoreProblem = u("未能核对本次路由已释放播放设备；未继续写入默认输出，恢复记录已保留。"); break; }
        if (now - lastHandbackPublish >= 250)
        {
            if (!publish("restoring", handbackMessage, false, handbackReason) && problem.isEmpty())
                problem = u("释放等待状态保存失败。");
            lastHandbackPublish = now;
        }
        // A signaled restore/desktop event is a request or a crash, never
        // release evidence. Waiting on those events here would also spin.
        WaitForSingleObject(route.value, 50);
    }
    auto permitRestore = [&]
    {
        // Re-read the exact owner/endpoint receipt immediately before EVERY
        // default write. Neither the initial wait nor a timeout is permission.
        Journal installed;
        if (custodyCommitUncertain || !restorePermitted() || !released()
            || !readJournal(authority, installed) || !sameRecord(installed.record, currentAuthorityRecord)) return false;
        auto* entry = new juce::DynamicObject;
        entry->setProperty("action", "release-verified"); entry->setProperty("proof", releaseProof);
        entry->setProperty("routePid", juce::int64(routePid)); entry->setProperty("routeCreated", juce::String(routeCreated));
        if (juce::String(releaseProof) == "backend-stop-completed")
            entry->setProperty("routeRevision", juce::int64(releaseState.revision));
        entry->setProperty("observedTickMs", juce::String(GetTickCount64())); operations.add(juce::var(entry));
        return true;
    };
    if (!ownsDefaultRoles)
    {
        // No default write was even attempted, so there is nothing we own to
        // restore. In particular, do not undo a foreign choice of our target.
        Roles untouched;
        restored = SUCCEEDED(readRoles(*enumerator.Get(), untouched)) && ordinarySame(original, untouched)
            && protectedSame(original, untouched);
        if (!restored) restoreProblem = u("接管前默认角色已发生变化；保留外部选择，未写入默认输出。");
    }
    else if (releaseConfirmed)
    {
        // Includes partial takeovers and failed takeover HRESULTs: once a role
        // write was attempted, no automatic rollback may bypass this policy.
        if (!restorePermitted())
        {
            const auto heldMessage = (problem.isEmpty() ? juce::String{} : problem + " ")
                + u("AURA 已释放播放设备，未写入恢复角色。当前默认选择已保留，原角色记录已保存；请明确选择“恢复原输出 · 绕过 MASTER”后再恢复。外部切换或设备失效时不保证静音。 ")
                + authority.getFullPathName();
            const bool receipt = publish("stopped-held", heldMessage, true, handbackReason);
            ReleaseMutex(mutex.value);
            return receipt ? 0 : 2;
        }
        bool waitingSafe = true;
        uint64_t lastWaitPublish = 0;
        while (recoveryWaitDeadline && GetTickCount64() < recoveryWaitDeadline
            && WaitForSingleObject(restoreEvent.value, 0) == WAIT_TIMEOUT
            && WaitForSingleObject(desktop.value, 0) == WAIT_TIMEOUT)
        {
            Roles before;
            if (FAILED(readRoles(*enumerator.Get(), before)) || !restorationRolesOwned(original, before, target))
            {
                waitingSafe = false;
                restoreProblem = u("等待设备返回时默认角色无法核对或已发生外部变化；未继续写入，恢复记录保留。");
                break;
            }
            if (!released())
            { waitingSafe = false; restoreProblem = u("等待期间无法再次确认原声路释放；恢复记录保留。"); break; }
            if (activeEndpoint(*enumerator.Get(), original.render[0], eRender)
                && activeEndpoint(*enumerator.Get(), original.render[1], eRender)) break;
            const auto now = GetTickCount64();
            if (now >= recoveryWaitDeadline) break;
            if (!lastWaitPublish || now - lastWaitPublish >= 250)
            {
                if (!publish("waiting-device", u("原播放设备暂不可用；本次明确选择的接回最多等待 30 秒，期间未写入默认输出。停止或关闭可取消。"), false))
                { waitingSafe = false; restoreProblem = u("设备等待状态保存失败；恢复记录保留。"); break; }
                lastWaitPublish = now;
            }
            // Route has often exited already: do not wait on its signaled
            // handle. Desktop/restore events make explicit cancellation prompt.
            const HANDLE cancel[]{restoreEvent.value, desktop.value};
            WaitForMultipleObjects(2, cancel, FALSE, DWORD(std::min<uint64_t>(50, recoveryWaitDeadline - now)));
        }
        if (waitingSafe)
            restored = restoreRoles(*enumerator.Get(), *policy.Get(), original, target, record, permitRestore, restoreProblem);
    }
    const auto message = restored ? (problem.isEmpty() ? juce::String(u("已恢复原 Windows 默认设备。")) : problem + u(" 已恢复原 Windows 默认设备。"))
        : (problem.isEmpty() ? juce::String() : problem + " ") + restoreProblem
            + u(" 请核对 ") + authority.getFullPathName();
    const bool receipt = publish(restored ? "restored" : "faulted", message, true, handbackReason);
    ReleaseMutex(mutex.value);
    return restored && receipt ? 0 : 2;
}

PendingDefaultRecovery findPendingDefaultRecovery(const juce::File& stateRoot)
{
    PendingDefaultRecovery result;
    const auto expected = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("AURA/Routes");
    if (stateRoot != expected)
    { result.message = u("恢复记录扫描仅限当前用户的 AURA/Routes 目录。"); return result; }
    if (!stateRoot.exists()) return result;
    bool uncertain = false; std::vector<Journal> journals; size_t journalCount = 0;
    const auto routes = childDirectories(stateRoot, {}, 4096, uncertain);
    for (const auto& route : routes)
    {
        const auto leases = childDirectories(route.path, "default-output-", 128, uncertain);
        for (const auto& lease : leases)
        {
            const auto path = lease.path.getChildFile("journal.json");
            if (!path.exists()) continue;
            if (++journalCount > 512) { uncertain = true; break; }
            Journal journal;
            if (!readJournal(path, journal)) { uncertain = true; continue; }
            bool receiptUncertain = false;
            if (!completedJournal(journal, receiptUncertain)) journals.push_back(std::move(journal));
            uncertain |= receiptUncertain;
        }
        if (uncertain) break;
    }
    if (uncertain)
    { result.message = u("恢复记录存在不可核对文件、链接或扫描上限；请手动核对 Windows 声音设置与 AURA/Routes。"); return result; }
    if (journals.empty()) return result;
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Apartment { HRESULT value; ~Apartment() { if (SUCCEEDED(value)) CoUninitialize(); } } com{apartment};
    ComPtr<IMMDeviceEnumerator> enumerator; Roles current;
    const HRESULT hr = (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) ? apartment
        : CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(readRoles(*enumerator.Get(), current)))
    { result.message = u("当前 Windows 默认角色无法核对；未提供自动恢复。"); return result; }
    size_t candidates = 0;
    for (const auto& journal : journals)
    {
        // A missing receipt alone is not a leftover. At least one ordinary
        // role must still point to this journal's target. Historical baseline
        // or unrelated current choices are never presented as owned defaults.
        if (!same(current.render[0], journal.target) && !same(current.render[1], journal.target)) continue;
        ++candidates; result.journal = journal.path;
        result.originalPlayback = OrdinaryPlaybackDefaults{journal.original.render[0], journal.original.render[1]};
        result.custodyGeneration = journal.generation;
        // The immutable request is authoritative even if the guardian died
        // before it could publish a held outcome. Discovery grants no consent.
        result.directRestoreConfirmationRequired = journal.holdOutputUntilExplicitRestore;
        const auto live = owners(journal);
        bool safePair = true;
        for (size_t i = 0; i < 2; ++i) safePair &= same(current.render[i], journal.original.render[i]) || same(current.render[i], journal.target);
        result.currentDesktop = journalIsCurrentDesktop(journal);
        const bool released = result.currentDesktop ? oldAudioOwnersGone(journal) : live == Liveness::gone;
        result.recoverable = released && safePair
            && activeEndpoint(*enumerator.Get(), journal.original.render[0], eRender)
            && activeEndpoint(*enumerator.Get(), journal.original.render[1], eRender);
        const auto request = journal.record["request"];
        if (journal.holdOutputUntilExplicitRestore && released && request["asioSystemEntry"].isVoid()
            && same(current.render[0], journal.target) && same(current.render[1], journal.target)
            && protectedSame(journal.original, current)
            && activeEndpoint(*enumerator.Get(), journal.target, eRender)
            && activeEndpoint(*enumerator.Get(), request["captureId"].toString().toWideCharPointer(),
                leaseSourceMode(request) == "loopback" ? eRender : eCapture))
        {
            auto* descriptor = new juce::DynamicObject;
            descriptor->setProperty("journal", journal.path.getFullPathName()); descriptor->setProperty("record", journal.record.clone());
            result.heldOutputChange = juce::var(descriptor);
            result.heldResume = activeEndpoint(*enumerator.Get(), request["physicalId"].toString().toWideCharPointer(), eRender)
                ? result.heldOutputChange.clone() : juce::var{};
        }
        else { result.heldResume = juce::var{}; result.heldOutputChange = juce::var{}; }
        if (!released && live == Liveness::live) result.message = u("接管的守护、桌面或路由进程仍在运行；请在原窗口停止后再恢复。");
        else if (!released) result.message = u("接管进程身份无法完整核对；禁止恢复，请手动核对。");
        else if (!safePair) result.message = u("默认输出含外部设备选择；为避免角色联动覆盖该选择，请手动核对。");
        else if (!result.heldResume.isVoid())
            result.message = u("处理已停止，系统入口仍保留。可明确按电源接回同一处理链；恢复原输出需单独确认，直出会绕过 MASTER。");
        else if (!result.heldOutputChange.isVoid())
            result.message = u("处理已停止，系统入口与恢复记录仍保留；当前记录的输出不可用，请核对并重新连接设备。恢复原输出需单独确认。");
        else if (!result.recoverable) result.message = u("上次原播放设备不可用；请打开 Windows 声音设置并手动选择输出。");
        else if (result.directRestoreConfirmationRequired)
            result.message = u("停止后已保留虚拟入口。点「恢复直出…」核对常规与媒体的原设备，再选择「确认恢复直出」。直出绕过 MASTER，可能更响。当前通信与录音选择保留。");
        else result.message = result.currentDesktop
            ? u("本次音频与守护进程已结束，默认输出仍指向本次接管目标；点击恢复将设回接管前的原常规/媒体输出，保留当前通信与录音选择。")
            : u("默认输出仍指向上次接管目标，可能是遗留，也可能是你的手动选择；点击恢复将设回记录的原常规/媒体输出。");
    }
    if (candidates > 1)
    {
        result.journal = juce::File{}; result.recoverable = false; result.currentDesktop = false;
        result.directRestoreConfirmationRequired = false;
        result.originalPlayback.reset(); result.custodyGeneration.clear();
        result.heldResume = juce::var{}; result.heldOutputChange = juce::var{};
        result.message = u("有多份记录与当前默认输出吻合；无法判断原设备，请手动核对 AURA/Routes 与 Windows 声音设置。");
    }
    return result;
}

int runDefaultRecoveryAuthorityChecks(const juce::File& report, DWORD desktopPid, uint64_t desktopCreated)
{
    // Deliberately isolated from recovery: this entry point cannot enumerate
    // defaults, create PolicyConfig, or call SetDefaultEndpoint.
    if (!desktopPid)
    {
        const auto exe = processImage(GetCurrentProcess());
        const auto identity = creation(GetCurrentProcess());
        auto command = quote(juce::String(exe.c_str())) + L" --default-output-recovery-authority-test "
            + quote(report.getFullPathName()) + L" " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(identity);
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        if (!identity || exe.empty() || !CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) return 2;
        Handle process{child.hProcess}; CloseHandle(child.hThread);
        if (WaitForSingleObject(process.value, 10000) != WAIT_OBJECT_0)
        { TerminateProcess(process.value, 2); WaitForSingleObject(process.value, 5000); return 2; }
        DWORD code = 2; GetExitCodeProcess(process.value, &code); return int(code);
    }
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const char* name, bool passed)
    {
        auto* entry = new juce::DynamicObject; entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry)); if (!passed) ++failed;
    };
    {
        // Real IMMDeviceEnumerator/IMMDevice/IMMEndpoint vtables, entirely
        // in-process fakes. Exercise production readers and recovery permission
        // without querying or changing defaults or opening audio streams.
        class FakeDevice final : public IMMDevice, public IMMEndpoint
        {
        public:
            std::wstring id; HRESULT idResult = S_OK; ULONG references = 1;
            HRESULT endpointResult = S_OK, stateResult = S_OK, flowResult = S_OK;
            DWORD state = DEVICE_STATE_ACTIVE; EDataFlow flow = eRender;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
            {
                if (!out) return E_POINTER;
                *out = nullptr;
                if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMDevice)) *out = static_cast<IMMDevice*>(this);
                else if (iid == __uuidof(IMMEndpoint))
                {
                    if (endpointResult != S_OK) return endpointResult;
                    *out = static_cast<IMMEndpoint*>(this);
                }
                else return E_NOINTERFACE;
                AddRef(); return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
            ULONG STDMETHODCALLTYPE Release() override { const auto left = --references; if (!left) delete this; return left; }
            HRESULT STDMETHODCALLTYPE Activate(REFIID, DWORD, PROPVARIANT*, void**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetState(DWORD* out) override { *out = state; return stateResult; }
            HRESULT STDMETHODCALLTYPE GetDataFlow(EDataFlow* out) override { *out = flow; return flowResult; }
            HRESULT STDMETHODCALLTYPE GetId(LPWSTR* out) override
            {
                *out = nullptr;
                if (FAILED(idResult)) return idResult;
                *out = static_cast<LPWSTR>(CoTaskMemAlloc((id.size() + 1) * sizeof(wchar_t)));
                if (!*out) return E_OUTOFMEMORY;
                std::copy(id.begin(), id.end(), *out); (*out)[id.size()] = 0; return idResult;
            }
        };
        class FakeEnumerator final : public IMMDeviceEnumerator
        {
        public:
            std::array<HRESULT, 6> results{}, idResults{};
            std::array<std::wstring, 6> names{L"console", L"media", L"communications", L"mic0", L"mic1", L"mic2"};
            std::wstring lookupId = L"physical", lastLookupId;
            HRESULT lookupResult = S_OK, endpointResult = S_OK, stateResult = S_OK, flowResult = S_OK;
            DWORD state = DEVICE_STATE_ACTIVE; EDataFlow endpointFlow = eRender;
            bool returnLookupDevice = true; int lookupReads = 0;
            int reads = 0;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { if (out) *out = nullptr; return E_NOINTERFACE; }
            ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
            ULONG STDMETHODCALLTYPE Release() override { return 1; }
            HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow, DWORD, IMMDeviceCollection**) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override
            {
                ++lookupReads; lastLookupId = id; *out = nullptr;
                if (lastLookupId != lookupId) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
                if (returnLookupDevice)
                {
                    auto* device = new FakeDevice; device->id = id;
                    device->endpointResult = endpointResult; device->stateResult = stateResult;
                    device->flowResult = flowResult; device->state = state; device->flow = endpointFlow;
                    *out = device;
                }
                return lookupResult;
            }
            HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient*) override { return E_NOTIMPL; }
            HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** out) override
            {
                ++reads; *out = nullptr; const auto index = size_t(flow == eCapture ? 3 : 0) + size_t(role);
                if (FAILED(results[index])) return results[index];
                auto* device = new FakeDevice; device->id = names[index]; device->idResult = idResults[index];
                *out = device; return results[index];
            }
        };
        FakeEnumerator reader; Roles populated;
        check("role reader accepts all six present endpoints", readRoles(reader, populated) == S_OK && reader.reads == 6);
        for (size_t at = 3; at < 6; ++at) reader.results[at] = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        Roles absent = populated;
        check("playback-only role reader admits explicitly absent microphones", readRoles(reader, absent) == S_OK
            && absent.capture == std::array<std::wstring, 3>{} && ordinarySame(populated, absent));
        reader.results[2] = HRESULT_FROM_WIN32(ERROR_NOT_FOUND); Roles noProtected;
        check("role reader admits absent protected communications too", readRoles(reader, noProtected) == S_OK
            && noProtected.render[2].empty() && noProtected.capture == std::array<std::wstring, 3>{});
        auto expected = populated; expected.render[2].clear(); expected.capture = {};
        check("protected equality preserves explicit absence", protectedSame(expected, expected));
        auto changed = expected; changed.capture[1] = L"new-microphone";
        check("microphone arrival revokes protected equality", !protectedSame(expected, changed));
        changed = populated; changed.capture[1].clear();
        check("microphone departure revokes protected equality", !protectedSame(populated, changed));
        reader.results[0] = HRESULT_FROM_WIN32(ERROR_NOT_FOUND); Roles rejected;
        check("missing ordinary playback is still rejected", FAILED(readRoles(reader, rejected)));
        reader.results[0] = S_OK; reader.results[3] = E_ACCESSDENIED;
        check("capture access failure is not absence", FAILED(readRoles(reader, rejected)));
        reader.results[3] = S_OK; reader.idResults[3] = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        check("GetId failure is not absent default", FAILED(readRoles(reader, rejected)));
        Roles parsed;
        check("role arrays round-trip absent protected endpoints", parseRoles(ids(expected.render), ids(expected.capture), parsed)
            && allRolesSame(expected, parsed));
        auto invalidRender = ids(expected.render); invalidRender.set(0, "");
        check("role arrays reject empty ordinary playback", !parseRoles(juce::var(invalidRender), ids(expected.capture), parsed));
        auto invalidCapture = ids(expected.capture); invalidCapture.set(1, juce::var{});
        check("null capture entry is not explicit absence", !parseRoles(ids(expected.render), juce::var(invalidCapture), parsed));

        FakeEnumerator availability;
        juce::var fault(new juce::DynamicObject);
        fault.getDynamicObject()->setProperty("reason", "render-fault");
        fault.getDynamicObject()->setProperty("error", int32_t(0x88890004u));
        fault.getDynamicObject()->setProperty("renderError", int32_t(0x88890004u));
        const auto originalFault = juce::JSON::toString(fault);
        auto permits = [&] (const juce::String& mode = "capture")
        { return deviceReturnFaultUnavailable(availability, fault, L"source", L"physical", mode); };
        check("active invalidated render and unrelated missing source do not grant device return", !permits()
            && availability.lookupReads == 1 && availability.lastLookupId == L"physical");
        for (const auto state : {DEVICE_STATE_DISABLED, DEVICE_STATE_NOTPRESENT, DEVICE_STATE_UNPLUGGED})
        {
            availability.state = state;
            check("known inactive exact render grants device return", permits());
        }
        availability.lookupResult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND); availability.returnLookupDevice = false;
        check("exact not-found render without device grants device return", permits());
        availability.returnLookupDevice = true;
        check("not-found with inconsistent returned device cannot grant", !permits());
        bool queryFailuresRefused = true;
        for (const auto result : {E_ACCESSDENIED, E_FAIL, S_FALSE})
        { availability.lookupResult = result; queryFailuresRefused &= !permits(); }
        check("failed or noncanonical lookup cannot stand in for absence", queryFailuresRefused);
        availability.lookupResult = S_OK; availability.returnLookupDevice = false;
        check("successful lookup without device cannot grant", !permits());
        availability.returnLookupDevice = true;
        availability.endpointResult = E_NOINTERFACE;
        check("unavailable endpoint direction interface cannot grant", !permits());
        availability.endpointResult = S_FALSE;
        check("noncanonical direction interface success cannot grant", !permits());
        availability.endpointResult = S_OK; availability.endpointFlow = eCapture;
        check("known inactive endpoint in wrong direction cannot grant", !permits());
        availability.endpointFlow = eRender;
        bool metadataFailuresRefused = true;
        for (const auto result : {E_FAIL, S_FALSE})
        {
            availability.flowResult = result; metadataFailuresRefused &= !permits(); availability.flowResult = S_OK;
            availability.stateResult = result; metadataFailuresRefused &= !permits(); availability.stateResult = S_OK;
        }
        check("failed or noncanonical flow and state queries cannot grant", metadataFailuresRefused);
        bool unknownStatesRefused = true;
        for (const DWORD state : std::array<DWORD, 3>{0, 0x10, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED})
        { availability.state = state; unknownStatesRefused &= !permits(); }
        check("zero unknown or mixed active state cannot grant", unknownStatesRefused);
        check("availability admission leaves the original fault status and HRESULT unchanged", juce::JSON::toString(fault) == originalFault);

        fault.getDynamicObject()->setProperty("reason", "capture-fault");
        fault.getDynamicObject()->setProperty("captureError", int32_t(0x88890004u));
        availability.lookupId = L"source"; availability.state = DEVICE_STATE_ACTIVE; availability.lookupReads = 0;
        availability.endpointFlow = eCapture;
        check("active capture and unrelated missing physical output cannot grant", !permits()
            && availability.lookupReads == 1 && availability.lastLookupId == L"source");
        availability.state = DEVICE_STATE_UNPLUGGED;
        check("removed physical capture uses capture direction", permits());
        check("loopback capture refuses a capture-direction endpoint", !permits("loopback"));
        availability.endpointFlow = eRender;
        check("removed loopback capture uses render direction", permits("loopback"));
        availability.lookupResult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND); availability.returnLookupDevice = false;
        check("exact missing capture grants without consulting unrelated output", permits()
            && availability.lastLookupId == L"source");
        availability.lookupResult = S_OK; availability.returnLookupDevice = true; availability.endpointFlow = eCapture;
        fault.getDynamicObject()->setProperty("error", int32_t(0x88890026u));
        fault.getDynamicObject()->setProperty("captureError", int32_t(0x88890026u));
        check("resource invalidation still requires and accepts known inactive faulted capture", permits());
        const auto beforeMismatch = availability.lookupReads;
        fault.getDynamicObject()->setProperty("error", int32_t(0x8889000au));
        fault.getDynamicObject()->setProperty("captureError", int32_t(0x8889000au));
        const auto originalFirstError = juce::JSON::toString(fault);
        check("occupied first error is neither overridden nor authorized by later endpoint loss", !permits()
            && availability.lookupReads == beforeMismatch && juce::JSON::toString(fault) == originalFirstError);
    }
    Journal journal; journal.desktop = desktopPid; journal.desktopCreated = desktopCreated;
    journal.guardian = journal.route = GetCurrentProcessId();
    journal.guardianCreated = journal.routeCreated = creation(GetCurrentProcess()) + 1;
    Handle desktop;
    check("native helper binds its actual parent creation and image", bindCurrentDesktop(journal, desktop));
    check("retained parent is live", retainedDesktopLive(desktop.value, journal));
    check("foreign desktop is not the caller", !journalIsCurrentDesktop(journal));
    check("exact running identity is live", exactProcess(GetCurrentProcessId(), creation(GetCurrentProcess())) == Liveness::live);
    check("reused PID is a different identity", exactProcess(journal.guardian, journal.guardianCreated) == Liveness::gone);
    check("owned recovery permits only released audio identities", recoveryPermitted(journal, DefaultRecoveryOrigin::currentDesktop, desktop.value));
    check("orphan mode still refuses a live desktop", !recoveryPermitted(journal, DefaultRecoveryOrigin::orphan, nullptr));
    check("owned mode refuses a missing retained handle", !recoveryPermitted(journal, DefaultRecoveryOrigin::currentDesktop, nullptr));
    auto wrong = journal; ++wrong.desktopCreated; Handle wrongCreation;
    check("wrong parent creation is refused", !bindCurrentDesktop(wrong, wrongCreation));
    check("retained creation is rechecked at permit", !recoveryPermitted(wrong, DefaultRecoveryOrigin::currentDesktop, desktop.value));
    wrong = journal; wrong.desktop = GetCurrentProcessId(); wrong.desktopCreated = creation(GetCurrentProcess()); Handle wrongParent;
    check("supplied identity cannot replace actual parent", !bindCurrentDesktop(wrong, wrongParent));
    wrong = journal; wrong.guardianCreated = creation(GetCurrentProcess());
    check("live guardian refuses owned recovery", !recoveryPermitted(wrong, DefaultRecoveryOrigin::currentDesktop, desktop.value));
    wrong = journal; wrong.routeCreated = creation(GetCurrentProcess());
    check("live audio route refuses owned recovery", !recoveryPermitted(wrong, DefaultRecoveryOrigin::currentDesktop, desktop.value));
    wrong = journal; wrong.desktop = GetCurrentProcessId(); wrong.desktopCreated = creation(GetCurrentProcess());
    check("current desktop identity is exact", journalIsCurrentDesktop(wrong));
    ++wrong.desktopCreated;
    check("current desktop creation mismatch is refused", !journalIsCurrentDesktop(wrong));
    const auto releaseFixture = []
    {
        return juce::JSON::parse(R"({"schema":"aura-system-route-v1","ownerPid":1234,"ownerCreated":"5678",
            "sourceMode":"capture","sourceId":"capture","outputId":"physical","revision":12,"backendStopCompleted":true})");
    };
    auto releaseState = RouteReleaseReceiptState{}; releaseState.revision = 11;
    const auto permitsReceipt = [&](const juce::var& value, RouteReleaseReceiptState& state)
    { return routeReleaseReceipt(value, 1234, 5678, L"capture", L"physical", state); };
    const auto validRelease = releaseFixture();
    check("matched backend release receipt permits handback", permitsReceipt(validRelease, releaseState));
    check("second role independently accepts unchanged monotone release", permitsReceipt(validRelease, releaseState));
    auto* asioFields = new juce::DynamicObject;
    asioFields->setProperty("captureId", "capture"); asioFields->setProperty("targetRenderId", "virtual-playback");
    asioFields->setProperty("fallbackRenderId", "physical"); asioFields->setProperty("asioDriverId", "{01234567-89AB-CDEF-0123-456789ABCDEF}");
    asioFields->setProperty("asioLeftChannel", 0); asioFields->setProperty("asioRightChannel", 1);
    asioFields->setProperty("sampleRate", 48000); asioFields->setProperty("periodFrames", 512);
    const juce::var asioPair(asioFields);
    auto asioRelease = releaseFixture(); auto* asioStatus = asioRelease.getDynamicObject();
    asioStatus->setProperty("outputId", ""); asioStatus->setProperty("outputBackend", "asio"); asioStatus->setProperty("asioSystemEntry", asioPair);
    for (const auto* key : {"asioDriverId", "asioLeftChannel", "asioRightChannel"}) asioStatus->setProperty(key, asioPair[key]);
    const auto permitsAsio = [&](const juce::var& value, RouteReleaseReceiptState& state)
    { return routeReleaseReceipt(value, 1234, 5678, L"capture", L"physical", state, "capture", asioPair); };
    RouteReleaseReceiptState asioReleaseState;
    check("typed ASIO release verifies empty outputId and independent MM reference", permitsAsio(asioRelease, asioReleaseState));
    for (const auto* key : {"captureId", "targetRenderId", "fallbackRenderId", "asioDriverId", "asioLeftChannel", "asioRightChannel", "sampleRate", "periodFrames"})
    {
        auto changed = asioRelease.clone(); changed["asioSystemEntry"].getDynamicObject()->setProperty(key,
            asioPair[key].isString() ? juce::var("different-identity") : juce::var(7));
        RouteReleaseReceiptState denied;
        check((juce::String("ASIO release rejects changed ") + key).toRawUTF8(), !permitsAsio(changed, denied));
    }
    auto wrongOwner = asioRelease.clone(); wrongOwner.getDynamicObject()->setProperty("ownerCreated", "5679");
    RouteReleaseReceiptState wrongOwnerState;
    check("ASIO release rejects another route creation", !permitsAsio(wrongOwner, wrongOwnerState));
    auto regressedAsio = asioRelease.clone(); regressedAsio.getDynamicObject()->setProperty("revision", 11);
    check("ASIO release cannot replay an older revision", !permitsAsio(regressedAsio, asioReleaseState));
    auto armedAsio = asioRelease.clone(); auto* stage = armedAsio.getDynamicObject();
    stage->setProperty("phase", "audio-starting"); stage->setProperty("outputMode", "shared"); stage->setProperty("entryStage", "asio-before-open");
    stage->setProperty("entryGate", "gate"); stage->setProperty("terminal", false);
    for (const auto* key : {"error", "captureError", "renderError", "externalFault"}) stage->setProperty(key, 0);
    stage->setProperty("capturePrepared", true); stage->setProperty("renderArmed", true);
    stage->setProperty("captureEverStarted", false); stage->setProperty("renderEverStarted", false);
    stage->setProperty("capturePhase", int(WasapiBackend::Phase::starting)); stage->setProperty("renderPhase", int(WasapiBackend::Phase::starting));
    stage->setProperty("workerPreparedRate", 48000);
    check("ASIO staged predicate accepts preparation before native open", preparedEntryState(armedAsio, "gate", asioPair));
    for (const auto* key : {"captureEverStarted", "renderEverStarted"})
    {
        auto started = armedAsio.clone(); started.getDynamicObject()->setProperty(key, true);
        check((juce::String("ASIO grant rejects already started ") + key).toRawUTF8(), !preparedEntryState(started, "gate", asioPair));
    }
    auto lateStage = armedAsio.clone(); lateStage.getDynamicObject()->setProperty("entryStage", "asio-native");
    check("ASIO stage cannot claim a native-opened path as pre-open permission", !preparedEntryState(lateStage, "gate", asioPair));
    auto loopPair = asioPair.clone();
    loopPair.getDynamicObject()->setProperty("sourceMode", "loopback");
    loopPair.getDynamicObject()->setProperty("captureId", asioPair["targetRenderId"]);
    auto loopAsioRelease = asioRelease.clone();
    loopAsioRelease.getDynamicObject()->setProperty("sourceMode", "loopback");
    loopAsioRelease.getDynamicObject()->setProperty("sourceId", loopPair["captureId"]);
    loopAsioRelease.getDynamicObject()->setProperty("asioSystemEntry", loopPair);
    const auto permitsLoopAsio = [&](const juce::var& value)
    { RouteReleaseReceiptState state; return routeReleaseReceipt(value, 1234, 5678, L"virtual-playback", L"physical", state, "loopback", loopPair); };
    check("typed loopback ASIO release binds source mode and exact owner", permitsLoopAsio(loopAsioRelease));
    for (const auto* key : {"sourceMode", "sourceId", "ownerCreated"})
    {
        auto changed = loopAsioRelease.clone(); changed.getDynamicObject()->setProperty(key, "capture");
        check((juce::String("loopback ASIO release refuses substituted ") + key).toRawUTF8(), !permitsLoopAsio(changed));
    }
    auto missingLoopMode = loopAsioRelease.clone(); missingLoopMode["asioSystemEntry"].getDynamicObject()->removeProperty("sourceMode");
    check("loopback ASIO release cannot downgrade its binding to legacy capture", !permitsLoopAsio(missingLoopMode));
    auto loopArmed = armedAsio.clone();
    loopArmed.getDynamicObject()->setProperty("sourceMode", "loopback");
    loopArmed.getDynamicObject()->setProperty("sourceId", loopPair["captureId"]);
    loopArmed.getDynamicObject()->setProperty("asioSystemEntry", loopPair);
    loopArmed.getDynamicObject()->setProperty("keepAliveEverStarted", false);
    check("loopback ASIO permission accepts prepared source with unstarted keepalive", preparedEntryState(loopArmed, "gate", loopPair));
    auto wasapiLoopArmed = loopArmed.clone();
    wasapiLoopArmed.getDynamicObject()->removeProperty("asioSystemEntry");
    wasapiLoopArmed.getDynamicObject()->setProperty("outputMode", "exclusive");
    wasapiLoopArmed.getDynamicObject()->setProperty("outputBackend", "wasapi");
    wasapiLoopArmed.getDynamicObject()->setProperty("outputId", "physical");
    check("exclusive WASAPI loopback permission accepts preparation before any stream Start",
        preparedEntryState(wasapiLoopArmed, "gate", {}));
    for (const auto& flag : {juce::var(true), juce::var(0), juce::var{}})
    {
        auto changed = loopArmed.clone(); changed.getDynamicObject()->setProperty("keepAliveEverStarted", flag);
        check("loopback ASIO permission requires explicit false keepalive start evidence", !preparedEntryState(changed, "gate", loopPair));
        auto changedWasapi = wasapiLoopArmed.clone(); changedWasapi.getDynamicObject()->setProperty("keepAliveEverStarted", flag);
        check("WASAPI loopback permission requires explicit false keepalive start evidence", !preparedEntryState(changedWasapi, "gate", {}));
    }
    for (const auto* key : {"captureEverStarted", "renderEverStarted"})
    {
        auto started = wasapiLoopArmed.clone(); started.getDynamicObject()->setProperty(key, true);
        check((juce::String("WASAPI loopback permission rejects started ") + key).toRawUTF8(), !preparedEntryState(started, "gate", {}));
    }
    auto sharedLoopArmed = wasapiLoopArmed.clone(); sharedLoopArmed.getDynamicObject()->setProperty("outputMode", "shared");
    check("WASAPI loopback gate cannot claim shared output", !preparedEntryState(sharedLoopArmed, "gate", {}));
    auto modeChanged = loopArmed.clone(); modeChanged.getDynamicObject()->setProperty("sourceMode", "capture");
    check("loopback ASIO armed mode cannot substitute capture", !preparedEntryState(modeChanged, "gate", loopPair));
    auto loopHealthy = loopArmed.clone(); auto* healthy = loopHealthy.getDynamicObject();
    healthy->setProperty("entryStage", "asio-native"); healthy->setProperty("outputClientRate", 48000); healthy->setProperty("actualPeriodFrames", 512);
    healthy->setProperty("captureEverStarted", true); healthy->setProperty("renderEverStarted", true); healthy->setProperty("keepAliveEverStarted", true);
    check("loopback ASIO healthy admission requires all three started streams", healthyAsioOutput(loopHealthy, loopPair));
    auto unhealthy = loopHealthy.clone(); unhealthy.getDynamicObject()->setProperty("keepAliveEverStarted", false);
    check("loopback ASIO healthy admission refuses an unstarted keepalive", !healthyAsioOutput(unhealthy, loopPair));
    unhealthy = loopHealthy.clone(); unhealthy.getDynamicObject()->setProperty("sourceMode", "capture");
    check("loopback ASIO healthy admission refuses substituted source mode", !healthyAsioOutput(unhealthy, loopPair));
    auto nativePair = loopPair.clone(); auto* nativeFields = nativePair.getDynamicObject();
    nativeFields->setProperty("sourceMode", "asio-input");
    nativeFields->setProperty("asioInputLeftChannel", 4); nativeFields->setProperty("asioInputRightChannel", 5);
    auto nativeRelease = loopAsioRelease.clone(); auto* nativeReceipt = nativeRelease.getDynamicObject();
    nativeReceipt->setProperty("sourceMode", "asio-input"); nativeReceipt->setProperty("sourceId", "");
    nativeReceipt->setProperty("asioSystemEntry", nativePair); nativeReceipt->setProperty("outputRate", 48000);
    nativeReceipt->setProperty("actualPeriodFrames", 512);
    nativeReceipt->setProperty("asioInputLeftChannel", 4); nativeReceipt->setProperty("asioInputRightChannel", 5);
    const auto permitsNativeAsio = [&](const juce::var& value, RouteReleaseReceiptState& state)
    { return routeReleaseReceipt(value, 1234, 5678, L"virtual-playback", L"physical", state, "loopback", nativePair); };
    RouteReleaseReceiptState nativeReleaseState;
    check("native ASIO release binds logical loopback lease to empty native source and the full independent tuple",
        permitsNativeAsio(nativeRelease, nativeReleaseState));
    for (const auto* key : {"sourceMode", "sourceId", "ownerCreated", "asioDriverId", "asioLeftChannel", "asioRightChannel", "asioInputLeftChannel", "asioInputRightChannel", "outputRate", "actualPeriodFrames"})
    {
        auto changed = nativeRelease.clone(); changed.getDynamicObject()->setProperty(key,
            changed[key].isString() ? juce::var("different-identity") : juce::var(7));
        RouteReleaseReceiptState denied;
        check((juce::String("native ASIO release refuses substituted ") + key).toRawUTF8(), !permitsNativeAsio(changed, denied));
    }
    for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel"})
    {
        auto changed = nativeRelease.clone(); changed["asioSystemEntry"].getDynamicObject()->setProperty(key, 7);
        RouteReleaseReceiptState denied;
        check("native release refuses a changed input pair in its retained typed binding", !permitsNativeAsio(changed, denied));
    }
    auto olderNative = nativeRelease.clone(); olderNative.getDynamicObject()->setProperty("revision", 11);
    check("native release cannot replay an older revision", !permitsNativeAsio(olderNative, nativeReleaseState));
    RouteReleaseReceiptState wrongLeaseMode;
    check("native route source mode is never accepted as a guardian lease mode",
        !routeReleaseReceipt(nativeRelease, 1234, 5678, L"virtual-playback", L"physical", wrongLeaseMode, "asio-input", nativePair));
    auto nativeArmed = armedAsio.clone(); auto* nativeStage = nativeArmed.getDynamicObject();
    nativeStage->setProperty("sourceMode", "asio-input"); nativeStage->setProperty("sourceId", "");
    nativeStage->setProperty("asioSystemEntry", nativePair); nativeStage->setProperty("outputRate", 48000);
    nativeStage->setProperty("actualPeriodFrames", 0); nativeStage->setProperty("capturePrepared", false);
    nativeStage->setProperty("keepAliveEverStarted", false);
    nativeStage->setProperty("asioInputLeftChannel", 4); nativeStage->setProperty("asioInputRightChannel", 5);
    check("native pre-open grant requires an armed renderer and truthfully unprepared native capture",
        preparedEntryState(nativeArmed, "gate", nativePair));
    for (const auto* key : {"capturePrepared", "captureEverStarted", "renderEverStarted", "keepAliveEverStarted"})
    {
        auto changed = nativeArmed.clone(); changed.getDynamicObject()->setProperty(key, true);
        check((juce::String("native pre-open permission refuses ") + key).toRawUTF8(), !preparedEntryState(changed, "gate", nativePair));
    }
    for (const auto* key : {"asioInputLeftChannel", "asioInputRightChannel", "asioLeftChannel", "asioRightChannel", "workerPreparedRate", "outputRate"})
    {
        auto changed = nativeArmed.clone(); changed.getDynamicObject()->setProperty(key, 7);
        check((juce::String("native pre-open permission refuses mismatched ") + key).toRawUTF8(), !preparedEntryState(changed, "gate", nativePair));
    }
    auto nativeHealthy = nativeArmed.clone(); auto* nativeRunning = nativeHealthy.getDynamicObject();
    nativeRunning->setProperty("entryStage", "asio-native"); nativeRunning->setProperty("phase", "running");
    nativeRunning->setProperty("outputClientRate", 48000); nativeRunning->setProperty("actualPeriodFrames", 512);
    nativeRunning->setProperty("capturePrepared", true); nativeRunning->setProperty("renderArmed", false);
    nativeRunning->setProperty("captureEverStarted", true); nativeRunning->setProperty("renderEverStarted", true);
    nativeRunning->setProperty("capturePhase", int(WasapiBackend::Phase::active)); nativeRunning->setProperty("renderPhase", int(WasapiBackend::Phase::active));
    nativeRunning->setProperty("asioAcceptedInputFrames", juce::int64(1024)); nativeRunning->setProperty("dspFramesSubmitted", juce::int64(512));
    check("native healthy admission requires actual input and DSP progress without a keepalive stream", healthyAsioOutput(nativeHealthy, nativePair));
    for (const auto* key : {"asioAcceptedInputFrames", "dspFramesSubmitted"})
    {
        for (const auto& value : {juce::var(0), juce::var(-1), juce::var(true), juce::var("512"), juce::var{}})
        {
            auto changed = nativeHealthy.clone(); changed.getDynamicObject()->setProperty(key, value);
            check("native healthy admission rejects absent zero negative or coerced progress", !healthyAsioOutput(changed, nativePair));
        }
    }
    auto badNativeHealthy = nativeHealthy.clone(); badNativeHealthy.getDynamicObject()->setProperty("phase", "priming");
    check("native default admission waits for running rather than start flags alone", !healthyAsioOutput(badNativeHealthy, nativePair));
    badNativeHealthy = nativeHealthy.clone(); badNativeHealthy.getDynamicObject()->setProperty("keepAliveEverStarted", true);
    check("native healthy admission refuses an unexpected Windows keepalive", !healthyAsioOutput(badNativeHealthy, nativePair));
    auto rejectsField = [&](const char* key, juce::var value)
    {
        auto receipt = releaseFixture(); receipt.getDynamicObject()->setProperty(key, value);
        RouteReleaseReceiptState state; state.revision = 11;
        return !permitsReceipt(receipt, state);
    };
    check("foreign release schema is refused", rejectsField("schema", "foreign-route"));
    check("foreign release owner is refused", rejectsField("ownerPid", 1235));
    check("floating point release PID is refused", rejectsField("ownerPid", 1234.0));
    check("foreign release creation is refused", rejectsField("ownerCreated", "5679"));
    check("nonstring release creation is refused", rejectsField("ownerCreated", 5678));
    check("different release source mode is refused", rejectsField("sourceMode", "loopback"));
    check("different release capture endpoint is refused", rejectsField("sourceId", "foreign-capture"));
    check("different release physical endpoint is refused", rejectsField("outputId", "foreign-physical"));
    check("unreleased backend receipt is refused", rejectsField("backendStopCompleted", false));
    check("numeric backend release flag is refused", rejectsField("backendStopCompleted", 1));
    check("zero release revision is refused", rejectsField("revision", 0));
    check("floating point release revision is refused", rejectsField("revision", 12.0));
    check("release revision older than active receipt is refused", rejectsField("revision", 10));
    auto missingRelease = releaseFixture(); missingRelease.getDynamicObject()->removeProperty("backendStopCompleted");
    RouteReleaseReceiptState missingState;
    check("missing release flag is refused", !permitsReceipt(missingRelease, missingState));
    auto unreleased = releaseFixture(); unreleased.getDynamicObject()->setProperty("backendStopCompleted", false);
    unreleased.getDynamicObject()->setProperty("revision", 13);
    RouteReleaseReceiptState unreleasedState; unreleasedState.revision = 11;
    check("newer unreleased receipt blocks replay of an older release", !permitsReceipt(unreleased, unreleasedState)
        && !permitsReceipt(validRelease, unreleasedState));
    auto laterRelease = releaseFixture(); laterRelease.getDynamicObject()->setProperty("revision", 14);
    check("first release may follow newer unreleased status", permitsReceipt(laterRelease, unreleasedState));
    check("release flag regression revokes later role permission", !permitsReceipt(unreleased, releaseState)
        && !permitsReceipt(laterRelease, releaseState));
    auto loopbackRelease = releaseFixture(); loopbackRelease.getDynamicObject()->setProperty("sourceMode", "loopback");
    loopbackRelease.getDynamicObject()->setProperty("sourceId", "render-source");
    const auto permitsLoopback = [&](const juce::var& value, RouteReleaseReceiptState& state)
    { return routeReleaseReceipt(value, 1234, 5678, L"render-source", L"physical", state, "loopback"); };
    RouteReleaseReceiptState loopbackState; loopbackState.revision = 11;
    check("matched loopback backend release permits both handback roles", permitsLoopback(loopbackRelease, loopbackState)
        && permitsLoopback(loopbackRelease, loopbackState));
    auto changedLoopback = loopbackRelease.clone(); changedLoopback.getDynamicObject()->setProperty("sourceMode", "capture");
    check("loopback handback refuses a changed actual route mode", !permitsLoopback(changedLoopback, loopbackState));
    changedLoopback = loopbackRelease.clone(); changedLoopback.getDynamicObject()->setProperty("ownerCreated", "5679");
    check("loopback handback retains exact owner creation", !permitsLoopback(changedLoopback, loopbackState));
    changedLoopback = loopbackRelease.clone(); changedLoopback.getDynamicObject()->setProperty("backendStopCompleted", false);
    changedLoopback.getDynamicObject()->setProperty("revision", 13);
    check("loopback release regression revokes later role permission", !permitsLoopback(changedLoopback, loopbackState)
        && !permitsLoopback(loopbackRelease, loopbackState));
    // Parse the actual durable recovery format, without opening endpoints or
    // running recovery. Legacy journals remain capture; loopback is explicit.
    const auto fixtureRoute = report.getParentDirectory().getChildFile(juce::Uuid().toString());
    const auto fixtureLease = fixtureRoute.getChildFile("default-output-" + juce::Uuid().toString());
    const auto fixtureJournal = fixtureLease.getChildFile("journal.json");
    auto* requestFields = new juce::DynamicObject(); juce::var request(requestFields);
    requestFields->setProperty("schema", "aura-default-output-lease-v1");
    requestFields->setProperty("routeStatus", fixtureRoute.getChildFile("status.json").getFullPathName());
    requestFields->setProperty("restoreEvent", "fixture-restore-event");
    auto fixtureRoutePid = GetCurrentProcessId() + 1; if (fixtureRoutePid == desktopPid) ++fixtureRoutePid;
    requestFields->setProperty("routePid", juce::int64(fixtureRoutePid)); requestFields->setProperty("routeCreated", "1");
    requestFields->setProperty("desktopPid", juce::int64(desktopPid)); requestFields->setProperty("desktopCreated", juce::String(desktopCreated));
    requestFields->setProperty("startupDeadline", "1"); requestFields->setProperty("captureId", "capture-source");
    requestFields->setProperty("targetRenderId", "render-source"); requestFields->setProperty("physicalId", "physical-output");
    auto* journalFields = new juce::DynamicObject(); juce::var journalRecord(journalFields);
    journalFields->setProperty("schema", "aura-default-output-journal-v1"); journalFields->setProperty("request", request);
    journalFields->setProperty("adapter", "fixture"); journalFields->setProperty("guardianPid", juce::int64(GetCurrentProcessId()));
    journalFields->setProperty("guardianCreated", juce::String(creation(GetCurrentProcess())));
    journalFields->setProperty("originalRenderIds", ids({L"original-console", L"original-media", L"original-communications"}));
    journalFields->setProperty("originalCaptureIds", ids({L"capture-console", L"capture-media", L"capture-communications"}));
    const bool fixtureReady = fixtureLease.createDirectory().wasOk();
    {
        const auto image = processImage(GetCurrentProcess());
        const std::wstring logicalImage = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
            .getFullPathName().toWideCharPointer();
        check("logical executable and native process image require the same actual file identity",
            sameImageFile(logicalImage, image));
        Handle imageFile{CreateFileW(image.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        const auto resolvedImage = imageFile.value == INVALID_HANDLE_VALUE ? juce::String{} : finalPath(imageFile.value);
        check("opened physical image alias preserves exact executable authority",
            sameImageFile(logicalImage, resolvedImage.toWideCharPointer()));
        const auto firstFolder = fixtureLease.getChildFile("image-first"), secondFolder = fixtureLease.getChildFile("image-second");
        const auto firstFile = firstFolder.getChildFile("same-name.bin"), secondFile = secondFolder.getChildFile("same-name.bin");
        const bool imageFixtureReady = fixtureReady && firstFolder.createDirectory().wasOk() && secondFolder.createDirectory().wasOk()
            && firstFile.replaceWithText("identical authority fixture bytes") && secondFile.replaceWithText("identical authority fixture bytes");
        check("same pathname identifies its opened regular file", imageFixtureReady
            && sameImageFile(firstFile.getFullPathName().toWideCharPointer(), firstFile.getFullPathName().toWideCharPointer()));
        check("same basename and identical bytes cannot replace executable file identity", imageFixtureReady
            && !sameImageFile(firstFile.getFullPathName().toWideCharPointer(), secondFile.getFullPathName().toWideCharPointer()));
        if (imageFixtureReady)
        {
            bool pinnedIdentity=false, deleteDenied=false;
            {
                OwnedExecutableIdentity pinned(firstFile,firstFile.getFullPathName().toWideCharPointer());
                pinnedIdentity=pinned.matches();
                // Open for DELETE access only; do not delete/rename the fixture.
                Handle removal{CreateFileW(firstFile.getFullPathName().toWideCharPointer(),DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
                deleteDenied=removal.value==INVALID_HANDLE_VALUE && GetLastError()==ERROR_SHARING_VIOLATION;
            }
            check("same-file authority retains both pins against removal through its scope",pinnedIdentity && deleteDenied);
            Handle released{CreateFileW(firstFile.getFullPathName().toWideCharPointer(),DELETE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
            check("identity scope releases only its own file pins",released.value!=INVALID_HANDLE_VALUE);
        }
        check("missing executable cannot fall back to pathname equality",
            !sameImageFile(fixtureLease.getChildFile("missing.exe").getFullPathName().toWideCharPointer(), image));
        check("directories and empty paths grant no executable authority", !sameImageFile({}, image)
            && !sameImageFile(fixtureLease.getFullPathName().toWideCharPointer(), fixtureLease.getFullPathName().toWideCharPointer()));
    }
    const auto parsesJournal = [&](const juce::var& value)
    { Journal parsed; return fixtureReady && writeJson(fixtureJournal, value, false) && readJournal(fixtureJournal, parsed); };
    check("legacy journal without source mode retains capture binding", parsesJournal(journalRecord));
    auto absentJournal = journalRecord.clone();
    absentJournal.getDynamicObject()->setProperty("originalCaptureIds", ids({L"", L"", L""}));
    absentJournal.getDynamicObject()->setProperty("originalRenderIds", ids({L"original-console", L"original-media", L""}));
    check("actual durable journal accepts explicit protected absence", parsesJournal(absentJournal));
    auto asioJournal = journalRecord.clone(); auto* asioRequest = asioJournal["request"].getDynamicObject();
    auto journalPair = asioPair.clone();
    journalPair.getDynamicObject()->setProperty("captureId", request["captureId"]);
    journalPair.getDynamicObject()->setProperty("targetRenderId", request["targetRenderId"]);
    journalPair.getDynamicObject()->setProperty("fallbackRenderId", request["physicalId"]);
    asioRequest->setProperty("schema", "aura-default-output-lease-v2"); asioRequest->setProperty("asioSystemEntry", journalPair);
    asioRequest->setProperty("entryGate", "Local\\AuraRouteEntry-" + request["routePid"].toString() + "-{01234567-89AB-CDEF-0123-456789ABCDEF}");
    asioJournal.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v2");
    check("ASIO v2 journal preserves original role baseline and typed pairing", parsesJournal(asioJournal)
        && juce::JSON::toString(asioJournal["originalRenderIds"]) == juce::JSON::toString(journalRecord["originalRenderIds"])
        && juce::JSON::toString(asioJournal["originalCaptureIds"]) == juce::JSON::toString(journalRecord["originalCaptureIds"]));
    auto mislabeledAsioJournal = asioJournal.clone(); mislabeledAsioJournal.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v1");
    check("v1 journal cannot disguise typed ASIO identity", !parsesJournal(mislabeledAsioJournal));
    auto heldAsioJournal = asioJournal.clone(); heldAsioJournal["request"].getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", true);
    check("ASIO held journal still refuses missing independent consent event", !parsesJournal(heldAsioJournal));
    auto loopAsioJournal = asioJournal.clone(); auto loopJournalPair = journalPair.clone();
    loopJournalPair.getDynamicObject()->setProperty("sourceMode", "loopback");
    loopJournalPair.getDynamicObject()->setProperty("captureId", request["targetRenderId"]);
    loopAsioJournal["request"].getDynamicObject()->setProperty("sourceMode", "loopback");
    loopAsioJournal["request"].getDynamicObject()->setProperty("captureId", request["targetRenderId"]);
    loopAsioJournal["request"].getDynamicObject()->setProperty("asioSystemEntry", loopJournalPair);
    check("typed loopback v2 journal retains all six original role identities", parsesJournal(loopAsioJournal)
        && juce::JSON::toString(loopAsioJournal["originalRenderIds"]) == juce::JSON::toString(journalRecord["originalRenderIds"])
        && juce::JSON::toString(loopAsioJournal["originalCaptureIds"]) == juce::JSON::toString(journalRecord["originalCaptureIds"]));
    auto changedLoopJournal = loopAsioJournal.clone(); changedLoopJournal["request"].getDynamicObject()->setProperty("sourceMode", "capture");
    check("typed loopback journal refuses request mode substitution", !parsesJournal(changedLoopJournal));
    changedLoopJournal = loopAsioJournal.clone(); changedLoopJournal["request"]["asioSystemEntry"].getDynamicObject()->removeProperty("sourceMode");
    check("typed loopback journal refuses absent binding source mode", !parsesJournal(changedLoopJournal));
    changedLoopJournal = loopAsioJournal.clone(); changedLoopJournal.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v1");
    check("typed loopback cannot enter the legacy v1 journal boundary", !parsesJournal(changedLoopJournal));
    auto nativeAsioJournal = loopAsioJournal.clone(); auto nativeJournalPair = loopJournalPair.clone();
    nativeJournalPair.getDynamicObject()->setProperty("sourceMode", "asio-input");
    nativeJournalPair.getDynamicObject()->setProperty("asioInputLeftChannel", 4);
    nativeJournalPair.getDynamicObject()->setProperty("asioInputRightChannel", 5);
    nativeAsioJournal["request"].getDynamicObject()->setProperty("asioSystemEntry", nativeJournalPair);
    check("native v2 journal preserves logical render lease and all six original roles with independent native input identity",
        parsesJournal(nativeAsioJournal) && leaseSourceMode(nativeAsioJournal["request"]) == "loopback"
        && asioSystemEntrySourceMode(nativeAsioJournal["request"]["asioSystemEntry"]) == "asio-input"
        && juce::JSON::toString(nativeAsioJournal["originalRenderIds"]) == juce::JSON::toString(journalRecord["originalRenderIds"])
        && juce::JSON::toString(nativeAsioJournal["originalCaptureIds"]) == juce::JSON::toString(journalRecord["originalCaptureIds"]));
    auto badNativeJournal = nativeAsioJournal.clone(); badNativeJournal["request"].getDynamicObject()->setProperty("sourceMode", "asio-input");
    check("native journal refuses a native source token in its logical guardian lease", !parsesJournal(badNativeJournal));
    badNativeJournal = nativeAsioJournal.clone(); badNativeJournal["request"].getDynamicObject()->setProperty("captureId", "");
    check("native journal cannot replace its logical Windows render bus with empty native source identity", !parsesJournal(badNativeJournal));
    badNativeJournal = nativeAsioJournal.clone(); badNativeJournal["request"]["asioSystemEntry"].getDynamicObject()->removeProperty("asioInputRightChannel");
    check("native journal refuses incomplete native input identity", !parsesJournal(badNativeJournal));
    badNativeJournal = nativeAsioJournal.clone(); badNativeJournal["request"].getDynamicObject()->setProperty("systemRecovery", juce::var(new juce::DynamicObject()));
    check("native journal cannot opt into automatic system recovery", !parsesJournal(badNativeJournal));
    badNativeJournal = nativeAsioJournal.clone(); badNativeJournal.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v1");
    check("native typed journal cannot downgrade to the legacy recovery schema", !parsesJournal(badNativeJournal));
    for (const auto& ordinaryJournal : {asioJournal, loopAsioJournal, nativeAsioJournal})
    {
        auto held = ordinaryJournal.clone(); auto* fields = held["request"].getDynamicObject();
        fields->setProperty("holdOutputUntilExplicitRestore", true);
        const auto consentName = "Local\\AuraDefaultUserRestore-" + juce::Uuid().toString();
        fields->setProperty("userRestoreEvent", consentName);
        Journal parsed;
        const bool readsHeld = fixtureReady && writeJson(fixtureJournal, held, false) && readJournal(fixtureJournal, parsed);
        check("typed ASIO capture loopback or native held journal retains full binding and six roles", readsHeld && parsed.holdOutputUntilExplicitRestore
            && sameAsioSystemEntry(parsed.record["request"]["asioSystemEntry"], ordinaryJournal["request"]["asioSystemEntry"])
            && juce::JSON::toString(parsed.record["originalRenderIds"]) == juce::JSON::toString(journalRecord["originalRenderIds"])
            && juce::JSON::toString(parsed.record["originalCaptureIds"]) == juce::JSON::toString(journalRecord["originalCaptureIds"]));
        check("ASIO held stop close and native failure require separate direct-restore consent", readsHeld
            && !directRestorePermitted(parsed.holdOutputUntilExplicitRestore, false)
            && directRestorePermitted(parsed.holdOutputUntilExplicitRestore, true)
            && !deviceReturnWaitPermitted(parsed.holdOutputUntilExplicitRestore, true));
        for (const auto origin : {DefaultRecoveryOrigin::currentDesktop, DefaultRecoveryOrigin::orphan})
        {
            DefaultOutputLease recovery;
            const auto attempt = fixtureLease.getChildFile("recovery-" + juce::Uuid().toString());
            check("public ASIO held recovery refuses missing consent before creating a helper or recovery directory", readsHeld
                && !recovery.recover(juce::File::getSpecialLocation(juce::File::currentExecutableFile), fixtureJournal, attempt, origin, false)
                && recovery.canClose() && !attempt.exists());
        }
        for (const auto& event : {juce::var{}, juce::var(false), juce::var(1), juce::var(""), juce::var("foreign-event"),
            juce::var("Local\\AuraDefaultUserRestore-not-a-uuid"), juce::var(fields->getProperty("restoreEvent"))})
        {
            auto malformed = held.clone(); malformed["request"].getDynamicObject()->setProperty("userRestoreEvent", event);
            check("ASIO held consent cannot be null numeric foreign or cleanup alias", !parsesJournal(malformed));
        }
        auto malformed = held.clone(); malformed["request"].getDynamicObject()->removeProperty("userRestoreEvent");
        check("both ASIO held source modes require a separate consent event", !parsesJournal(malformed));
        for (const auto& flag : {juce::var{}, juce::var(1), juce::var("true"), juce::var(false)})
        {
            malformed = held.clone(); malformed["request"].getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", flag);
            check("ASIO held policy is strict boolean and false cannot carry consent", !parsesJournal(malformed));
        }
        malformed = held.clone(); malformed["request"].getDynamicObject()->setProperty("systemRecovery", juce::var(new juce::DynamicObject));
        check("ASIO held output cannot enable system recovery", !parsesJournal(malformed));
        malformed = held.clone(); malformed["request"]["asioSystemEntry"].getDynamicObject()->setProperty("fallbackRenderId", "foreign-output");
        check("ASIO held journal cannot substitute its independent MM reference", !parsesJournal(malformed));
        malformed = held.clone(); malformed.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v1");
        check("ASIO held journal cannot cross the v1 journal boundary", !parsesJournal(malformed));
        auto* receipt = new juce::DynamicObject;
        receipt->setProperty("schema", "aura-default-output-guardian-v1"); receipt->setProperty("phase", "stopped-held");
        receipt->setProperty("terminal", true); receipt->setProperty("restorationComplete", false); receipt->setProperty("revision", 1);
        receipt->setProperty("ownerPid", juce::int64(parsed.guardian)); receipt->setProperty("ownerCreated", juce::String(parsed.guardianCreated));
        receipt->setProperty("journal", fixtureJournal.getFullPathName());
        const juce::var heldOutcome(receipt);
        bool uncertainReceipt = false;
        check("ASIO stopped-held is not a completed recovery journal", readsHeld
            && writeJson(fixtureJournal.getSiblingFile("outcome.json"), heldOutcome, false)
            && !completedJournal(parsed, uncertainReceipt) && !uncertainReceipt);
    }
    auto explicitCapture = journalRecord.clone(); explicitCapture["request"].getDynamicObject()->setProperty("sourceMode", "capture");
    check("explicit capture journal retains three different endpoints", parsesJournal(explicitCapture));
    auto loopbackJournal = journalRecord.clone(); auto* loopbackRequest = loopbackJournal["request"].getDynamicObject();
    loopbackRequest->setProperty("sourceMode", "loopback"); loopbackRequest->setProperty("captureId", "render-source");
    check("explicit same-render loopback journal can be read for recovery", parsesJournal(loopbackJournal));
    const auto rejectsLoopbackJournalField = [&](const char* key, const juce::var& value)
    { auto changed = loopbackJournal.clone(); changed["request"].getDynamicObject()->setProperty(key, value); return !parsesJournal(changed); };
    check("journal refuses unknown source mode", rejectsLoopbackJournalField("sourceMode", "unknown"));
    check("journal refuses nonstring source mode", rejectsLoopbackJournalField("sourceMode", 1));
    check("loopback journal refuses a different default target", rejectsLoopbackJournalField("targetRenderId", "other-render"));
    check("loopback journal refuses source equal to final output", rejectsLoopbackJournalField("physicalId", "render-source"));
    auto gatedLoopbackJournal = loopbackJournal.clone();
    gatedLoopbackJournal["request"].getDynamicObject()->setProperty("entryGate",
        "Local\\AuraRouteEntry-" + juce::String(fixtureRoutePid) + "-{12345678-1234-1234-1234-123456789abc}");
    check("loopback recovery journal retains its exact startup gate", parsesJournal(gatedLoopbackJournal));
    {
        // Ordinary-policy succession uses the same exact guardian, not held
        // resume authority. These isolated files cannot open audio or roles.
        const auto normalRoute = fixtureRoute.getSiblingFile(juce::Uuid().toString());
        const auto normalLease = normalRoute.getChildFile("default-output-" + juce::Uuid().toString());
        const auto normalPath = normalLease.getChildFile("journal.json");
        auto normalRecord = gatedLoopbackJournal.clone(); auto* normalRequest = normalRecord["request"].getDynamicObject();
        normalRequest->setProperty("routeStatus", normalRoute.getChildFile("status.json").getFullPathName());
        normalRequest->setProperty("outputSwitchEvent", "Local\\AuraDefaultOutputSwitch-" + juce::Uuid().toString());
        Journal normal;
        const bool normalReady = normalLease.createDirectory().wasOk() && writeJson(normalPath, normalRecord, true)
            && readJournal(normalPath, normal);
        check("ordinary loopback journal explicitly advertises native output-switch capability", normalReady
            && !normal.holdOutputUntilExplicitRestore && validOutputSwitchCapability(normal.record["request"]));
        auto malformedCapability = normalRecord.clone();
        malformedCapability["request"].getDynamicObject()->setProperty("sourceMode", "capture");
        Journal refused;
        check("capture cannot acquire generic loopback output-switch capability", !parseJournalRecord(normalPath, malformedCapability, refused));
        malformedCapability = normalRecord.clone();
        malformedCapability["request"].getDynamicObject()->setProperty("outputSwitchEvent", "foreign-event");
        check("output-switch event requires its exact per-lease namespace", !parseJournalRecord(normalPath, malformedCapability, refused));
        malformedCapability = normalRecord.clone();
        malformedCapability["request"].getDynamicObject()->setProperty("entryGate", "");
        check("ordinary output-switch capability cannot grant an ungated route", !parseJournalRecord(normalPath, malformedCapability, refused));
        const auto now = GetTickCount64(); const auto token = juce::Uuid().toString();
        auto* changeFields = new juce::DynamicObject; juce::var changeRequest(changeFields);
        changeFields->setProperty("schema", "aura-normal-output-switch-v1"); changeFields->setProperty("token", token);
        changeFields->setProperty("sourceJournalRecord", normalRecord.clone()); changeFields->setProperty("toPhysicalId", "next-physical-output");
        changeFields->setProperty("deadline", juce::String(now + outputSwitchMs));
        NormalOutputSwitchRequest parsedChange;
        check("ordinary switch request binds original authority and a finite explicit physical change", normalReady
            && parseNormalOutputSwitchRequest(changeRequest, normal, now, parsedChange));
        const auto rejectsChange = [&](const char* key, const juce::var& value)
        { auto bad = changeRequest.clone(); bad.getDynamicObject()->setProperty(key, value); NormalOutputSwitchRequest result;
            return !parseNormalOutputSwitchRequest(bad, normal, now, result); };
        check("ordinary switch refuses expired deadlines", rejectsChange("deadline", juce::String(now)));
        check("ordinary switch cannot extend its lease beyond thirty seconds", rejectsChange("deadline", juce::String(now + outputSwitchMs + 1)));
        check("ordinary switch refuses numeric deadlines", rejectsChange("deadline", juce::int64(now + 1000)));
        check("ordinary switch token cannot supply a file path", rejectsChange("token", "../other"));
        check("ordinary switch cannot replay a different original journal", rejectsChange("sourceJournalRecord", journalRecord));
        check("ordinary switch refuses a no-op physical change", rejectsChange("toPhysicalId", normalRequest->getProperty("physicalId")));
        check("ordinary switch cannot select its system ingress as physical output", rejectsChange("toPhysicalId", "render-source"));
        DWORD nextPid = fixtureRoutePid + 111;
        while (nextPid == desktopPid || nextPid == GetCurrentProcessId() || nextPid == fixtureRoutePid) ++nextPid;
        const auto nextRoute = fixtureRoute.getSiblingFile(juce::Uuid().toString());
        auto* bindFields = new juce::DynamicObject; juce::var binding(bindFields);
        bindFields->setProperty("token", token); bindFields->setProperty("routeStatus", nextRoute.getChildFile("status.json").getFullPathName());
        bindFields->setProperty("routePid", juce::int64(nextPid)); bindFields->setProperty("routeCreated", "1");
        bindFields->setProperty("entryGate", "Local\\AuraRouteEntry-" + juce::String(nextPid) + "-{12345678-1234-1234-1234-123456789abc}");
        bindFields->setProperty("physicalId", "next-physical-output");
        check("ordinary successor binding is exact native identity and armed-gate shaped", normalReady
            && validNormalOutputSwitchBinding(binding, parsedChange, normal));
        const auto rejectsBinding = [&](const char* key, const juce::var& value)
        { auto bad = binding.clone(); bad.getDynamicObject()->setProperty(key, value); return !validNormalOutputSwitchBinding(bad, parsedChange, normal); };
        check("ordinary successor cannot use an earlier transaction token", rejectsBinding("token", juce::Uuid().toString()));
        check("ordinary successor cannot change the selected physical target", rejectsBinding("physicalId", "third-output"));
        check("ordinary successor refuses a floating native PID", rejectsBinding("routePid", double(nextPid)));
        check("ordinary successor refuses a numeric creation identity", rejectsBinding("routeCreated", 1));
        check("ordinary successor cannot reuse the old route status", rejectsBinding("routeStatus", normalRequest->getProperty("routeStatus")));
        check("ordinary successor cannot bind an ungated route", rejectsBinding("entryGate", ""));
        auto nextRecord = normalRecord.clone(); auto* nextFields = nextRecord.getDynamicObject();
        nextFields->setProperty("schema", "aura-default-output-journal-v4"); nextFields->setProperty("custodyGeneration", token);
        nextFields->setProperty("originJournalRecord", normalRecord.clone());
        auto* nextRequest = nextRecord["request"].getDynamicObject();
        for (const auto* key : {"routeStatus", "routePid", "routeCreated", "entryGate", "physicalId"}) nextRequest->setProperty(key, binding[key]);
        auto* outputIntent = new juce::DynamicObject;
        outputIntent->setProperty("originPhysicalId", normalRequest->getProperty("physicalId")); outputIntent->setProperty("currentPhysicalId", "next-physical-output");
        nextFields->setProperty("outputBindingIntent", juce::var(outputIntent));
        Journal successor;
        check("ordinary v4 preserves same guardian and original six roles with normal restoration", normalReady
            && parseJournalRecord(normalPath, nextRecord, successor) && successor.guardian == normal.guardian
            && successor.guardianCreated == normal.guardianCreated && !successor.holdOutputUntilExplicitRestore
            && allRolesSame(successor.original, normal.original) && directRestorePermitted(successor.holdOutputUntilExplicitRestore, false));
        auto badNext = nextRecord.clone(); badNext.getDynamicObject()->setProperty("guardianCreated", "1");
        check("ordinary v4 cannot silently replace the original guardian", !parseJournalRecord(normalPath, badNext, refused));
        badNext = nextRecord.clone(); badNext["request"].getDynamicObject()->setProperty("outputSwitchEvent", "Local\\AuraDefaultOutputSwitch-" + juce::Uuid().toString());
        check("ordinary v4 cannot replace the output-switch consent channel", !parseJournalRecord(normalPath, badNext, refused));
        badNext = nextRecord.clone(); badNext["request"].getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", true);
        badNext["request"].getDynamicObject()->setProperty("userRestoreEvent", "Local\\AuraDefaultUserRestore-" + juce::Uuid().toString());
        badNext["request"].getDynamicObject()->removeProperty("outputSwitchEvent");
        check("ordinary v4 cannot turn final restoration into held policy", !parseJournalRecord(normalPath, badNext, refused));
        const auto generationDirectory = normalLease.getChildFile("generation-" + token);
        const HeldOutputChange explicitChange{normalRequest->getProperty("physicalId").toString(), "next-physical-output", true};
        const bool generationReady = generationDirectory.createDirectory().wasOk();
        check("held succession entrypoint cannot grant ordinary live custody", normalReady && generationReady
            && !commitHeldCustody(normal, nextRecord, generationDirectory, explicitChange));
        const bool committed = normalReady && generationReady && commitHeldCustody(normal, nextRecord, generationDirectory, explicitChange, true);
        Journal installed;
        check("ordinary atomic custody replaces authority while preserving the raw predecessor", committed
            && readJournal(normalPath, installed) && sameRecord(installed.record, nextRecord)
            && sameRecord(juce::JSON::parse(generationDirectory.getChildFile("previous-journal.json")), normalRecord));
        check("ordinary predecessor cannot replay over a committed successor", committed
            && !commitHeldCustody(normal, nextRecord, generationDirectory, explicitChange, true));
        auto* descriptor = new juce::DynamicObject; descriptor->setProperty("journal", normalPath.getFullPathName()); descriptor->setProperty("record", nextRecord);
        Journal heldRefused;
        check("ordinary current authority never becomes a held-resume grant", committed && !readHeldResume(juce::var(descriptor), heldRefused));
        auto* receiptFields = new juce::DynamicObject; juce::var receipt(receiptFields);
        receiptFields->setProperty("schema", "aura-default-output-guardian-v1"); receiptFields->setProperty("phase", "restored");
        receiptFields->setProperty("revision", 1); receiptFields->setProperty("terminal", true); receiptFields->setProperty("restorationComplete", true);
        receiptFields->setProperty("ownerPid", nextRecord["guardianPid"]); receiptFields->setProperty("ownerCreated", nextRecord["guardianCreated"]);
        receiptFields->setProperty("journal", normalPath.getFullPathName()); receiptFields->setProperty("custodyGeneration", token);
        receiptFields->setProperty("sourceJournalRecord", nextRecord);
        bool uncertain = false;
        check("ordinary final outcome must be written in the exact current generation", committed
            && writeJson(normalLease.getChildFile("outcome.json"), receipt, true) && !completedJournal(installed, uncertain) && !uncertain);
        check("ordinary current-generation restoration is discoverably complete", committed
            && writeJson(currentOutcome(installed), receipt, true) && completedJournal(installed, uncertain) && !uncertain);
    }
    check("loopback journal refuses a gate belonging to another process", rejectsLoopbackJournalField("entryGate",
        "Local\\AuraRouteEntry-" + juce::String(fixtureRoutePid + 1) + "-{12345678-1234-1234-1234-123456789abc}"));
    auto aliasedCapture = explicitCapture.clone(); aliasedCapture["request"].getDynamicObject()->setProperty("captureId", "render-source");
    check("capture journal still refuses source equal to target", !parsesJournal(aliasedCapture));
    {
        bool hold = true;
        check("legacy request omits hold policy and permits ordinary restoration",
            parseDirectRestorePolicy(request, hold) && !hold && directRestorePermitted(hold, false));
        auto disabledRequest = request.clone();
        disabledRequest.getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", false);
        check("explicit false policy retains legacy restoration without a consent event",
            parseDirectRestorePolicy(disabledRequest, hold) && !hold && directRestorePermitted(hold, false));
        auto heldJournal = journalRecord.clone(); auto* heldRequest = heldJournal["request"].getDynamicObject();
        heldRequest->setProperty("holdOutputUntilExplicitRestore", true);
        check("protected journal refuses a missing separate consent event", !parsesJournal(heldJournal));
        const auto consentName = "Local\\AuraDefaultUserRestore-" + juce::Uuid().toString();
        heldRequest->setProperty("userRestoreEvent", consentName);
        Journal parsedHeld;
        const bool readsHeld = fixtureReady && writeJson(fixtureJournal, heldJournal, false)
            && readJournal(fixtureJournal, parsedHeld) && parsedHeld.holdOutputUntilExplicitRestore;
        check("immutable journal request retains explicit hold policy", readsHeld);
        check("ordinary stop close fault and owner exit grant no direct-output consent",
            !directRestorePermitted(true, false));
        check("explicit direct-output consent permits protected restoration policy",
            directRestorePermitted(true, true));
        check("hold forbids device-return wait even if requested",
            !deviceReturnWaitPermitted(true, true) && !deviceReturnWaitPermitted(true, false));
        check("disabled hold preserves the legacy device-return opt-in",
            deviceReturnWaitPermitted(false, true) && !deviceReturnWaitPermitted(false, false));
        check("consent cannot replace current-window owner authority",
            directRestorePermitted(true, true)
                && !recoveryPermitted(wrong, DefaultRecoveryOrigin::currentDesktop, desktop.value));
        auto liveAudio = journal; liveAudio.routeCreated = creation(GetCurrentProcess());
        check("consent cannot replace released-audio-owner authority",
            directRestorePermitted(true, true)
                && !recoveryPermitted(liveAudio, DefaultRecoveryOrigin::currentDesktop, desktop.value));
        check("consent cannot replace orphan owner authority",
            directRestorePermitted(true, true) && !recoveryPermitted(journal, DefaultRecoveryOrigin::orphan, nullptr));
        auto invalidPolicy = heldJournal.clone();
        invalidPolicy["request"].getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", 1);
        check("hold policy refuses numeric truth values", !parsesJournal(invalidPolicy));
        invalidPolicy = heldJournal.clone();
        invalidPolicy["request"].getDynamicObject()->setProperty("userRestoreEvent", "foreign-event");
        check("hold policy refuses an unbound consent event name", !parsesJournal(invalidPolicy));
        invalidPolicy = heldJournal.clone();
        invalidPolicy["request"].getDynamicObject()->setProperty("restoreEvent", consentName);
        check("cleanup signal cannot alias explicit direct-output consent", !parsesJournal(invalidPolicy));
        invalidPolicy = heldJournal.clone();
        invalidPolicy["request"].getDynamicObject()->setProperty("holdOutputUntilExplicitRestore", false);
        check("disabled policy cannot smuggle a separate consent event", !parsesJournal(invalidPolicy));
        auto* heldReceiptFields = new juce::DynamicObject; juce::var heldReceipt(heldReceiptFields);
        heldReceiptFields->setProperty("schema", "aura-default-output-guardian-v1");
        heldReceiptFields->setProperty("phase", "stopped-held"); heldReceiptFields->setProperty("terminal", true);
        heldReceiptFields->setProperty("restorationComplete", false); heldReceiptFields->setProperty("revision", 1);
        heldReceiptFields->setProperty("ownerPid", juce::int64(parsedHeld.guardian));
        heldReceiptFields->setProperty("ownerCreated", juce::String(parsedHeld.guardianCreated));
        heldReceiptFields->setProperty("journal", fixtureJournal.getFullPathName());
        bool receiptUncertain = false;
        check("held terminal receipt does not complete or erase its recovery journal",
            readsHeld && writeJson(fixtureJournal.getSiblingFile("outcome.json"), heldReceipt, false)
                && !completedJournal(parsedHeld, receiptUncertain) && !receiptUncertain && !terminalRestored(heldReceipt));
        // Isolated on-disk authority fixtures only: no endpoints, role-writing
        // adapter, route launch, signals or process termination are involved.
        const auto nextRoute = fixtureRoute.getSiblingFile(juce::Uuid().toString());
        const auto generation = juce::Uuid().toString();
        const auto generationDirectory = fixtureLease.getChildFile("generation-" + generation);
        auto successor = heldJournal.clone(); auto* successorFields = successor.getDynamicObject();
        successorFields->setProperty("schema", "aura-default-output-journal-v3");
        successorFields->setProperty("custodyGeneration", generation);
        successorFields->setProperty("originJournalRecord", heldJournal.clone());
        successorFields->setProperty("guardianPid", juce::int64(fixtureRoutePid)); successorFields->setProperty("guardianCreated", "1");
        auto* successorRequest = successor["request"].getDynamicObject();
        successorRequest->setProperty("routeStatus", nextRoute.getChildFile("status.json").getFullPathName());
        successorRequest->setProperty("routePid", juce::int64(GetCurrentProcessId()));
        successorRequest->setProperty("routeCreated", juce::String(creation(GetCurrentProcess())));
        successorRequest->setProperty("entryGate", "Local\\AuraRouteEntry-" + juce::String(GetCurrentProcessId())
            + "-{12345678-1234-1234-1234-123456789abc}");
        Journal parsedSuccessor;
        check("v3 custody preserves original roles while binding a new exact route", parseJournalRecord(fixtureJournal, successor, parsedSuccessor)
            && allRolesSame(parsedSuccessor.original, parsedHeld.original) && parsedSuccessor.route == GetCurrentProcessId()
            && parsedSuccessor.guardian == fixtureRoutePid && currentOutcome(parsedSuccessor) == generationDirectory.getChildFile("outcome.json"));
        check("legacy-only parsing refuses the new authority schema", !parseJournalRecord(fixtureJournal, successor, parsedSuccessor, false));
        const auto rejectsSuccessor = [&](const juce::var& value)
        { Journal refused; return !parseJournalRecord(fixtureJournal, value, refused); };
        auto malformedSuccessor = successor.clone(); malformedSuccessor.getDynamicObject()->setProperty("custodyGeneration", "../foreign");
        check("v3 generation cannot supply a receipt path", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor.getDynamicObject()->setProperty("originJournalRecord", successor);
        check("v3 cannot recursively embed another custody generation", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor.getDynamicObject()->setProperty("originalCaptureIds", ids({L"foreign", L"capture-media", L"capture-communications"}));
        check("v3 cannot replace the original protected role baseline", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor["request"].getDynamicObject()->setProperty("physicalId", "foreign-physical");
        check("v3 cannot substitute the held physical output", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor["request"].getDynamicObject()->setProperty("routeStatus",
            fixtureRoute.getParentDirectory().getSiblingFile("foreign-routes").getChildFile(juce::Uuid().toString()).getChildFile("status.json").getFullPathName());
        check("v3 route status must remain under the same Routes root", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor["request"].getDynamicObject()->setProperty("entryGate", "");
        check("v3 cannot admit an ungated successor route", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor["request"].getDynamicObject()->setProperty("heldResume", juce::var(new juce::DynamicObject));
        check("v3 current request cannot retain a recursive resume descriptor", rejectsSuccessor(malformedSuccessor));
        malformedSuccessor = successor.clone(); malformedSuccessor.getDynamicObject()->setProperty("guardianPid", successor["request"]["routePid"]);
        check("v3 route and guardian must retain different exact native owners", rejectsSuccessor(malformedSuccessor));
        check("same desktop resume still requires all previous audio identities gone",
            heldResumeOwnersReleased(journal, journal.desktop, journal.desktopCreated)
                && !heldResumeOwnersReleased(liveAudio, liveAudio.desktop, liveAudio.desktopCreated));
        check("a different desktop cannot adopt custody from a live original desktop",
            !heldResumeOwnersReleased(journal, 0, 0));
        juce::MemoryBlock originalBytes, archivedBytes;
        Journal previousHeld;
        const bool sourceReady = fixtureJournal.replaceWithText(" \n" + juce::JSON::toString(heldJournal, true) + "\n")
            && readJournal(fixtureJournal, previousHeld, &originalBytes) && generationDirectory.createDirectory().wasOk();
        const bool committed = sourceReady && commitHeldCustody(previousHeld, successor, generationDirectory);
        Journal installed;
        check("atomic custody replacement installs the new native owner authority", committed && readJournal(fixtureJournal, installed)
            && sameRecord(installed.record, successor));
        juce::var archiveRecord;
        check("custody archive preserves the exact original raw bytes", committed
            && boundedJson(generationDirectory.getChildFile("previous-journal.json"), archiveRecord, &archivedBytes)
            && archivedBytes == originalBytes && sameRecord(archiveRecord, previousHeld.record));
        auto* descriptorFields = new juce::DynamicObject; juce::var descriptor(descriptorFields);
        descriptorFields->setProperty("journal", fixtureJournal.getFullPathName()); descriptorFields->setProperty("record", previousHeld.record);
        Journal descriptorJournal;
        check("a helper that cached the prior record cannot reuse it after custody moved", committed && !readHeldResume(descriptor, descriptorJournal));
        descriptorFields->setProperty("record", successor);
        check("fresh resume descriptor resolves only the exact current source record", committed && readHeldResume(descriptor, descriptorJournal));
        check("current and orphan recovery refuse the successor route while its native identity is live", committed
            && !recoveryPermitted(installed, DefaultRecoveryOrigin::currentDesktop, desktop.value)
            && !recoveryPermitted(installed, DefaultRecoveryOrigin::orphan, nullptr));
        const auto laterGeneration = juce::Uuid().toString();
        const auto laterDirectory = fixtureLease.getChildFile("generation-" + laterGeneration);
        auto later = successor.clone(); later.getDynamicObject()->setProperty("custodyGeneration", laterGeneration);
        check("stale authority cannot overwrite a committed successor", committed && laterDirectory.createDirectory().wasOk()
            && !commitHeldCustody(previousHeld, later, laterDirectory) && readJournal(fixtureJournal, installed)
            && sameRecord(installed.record, successor));
        check("archive or stage collision fails closed without reverting current custody", committed
            && laterDirectory.getChildFile("authority.json").replaceWithText("occupied")
            && !commitHeldCustody(installed, later, laterDirectory) && readJournal(fixtureJournal, installed)
            && sameRecord(installed.record, successor));
        auto receipt = heldReceipt.clone(); auto* receiptFields = receipt.getDynamicObject();
        receiptFields->setProperty("ownerPid", successor["guardianPid"]); receiptFields->setProperty("ownerCreated", successor["guardianCreated"]);
        receiptFields->setProperty("phase", "restored"); receiptFields->setProperty("restorationComplete", true);
        bool generationUncertain = false;
        check("an old root outcome cannot complete a v3 authority generation", committed
            && writeJson(fixtureJournal.getSiblingFile("outcome.json"), receipt, false)
            && !completedJournal(installed, generationUncertain) && !generationUncertain);
        check("a generation outcome must carry the exact generation and full current record", committed
            && writeJson(currentOutcome(installed), receipt, false) && !completedJournal(installed, generationUncertain));
        receiptFields->setProperty("custodyGeneration", generation);
        receiptFields->setProperty("sourceJournalRecord", previousHeld.record);
        check("a previous source record cannot complete successor custody", committed
            && writeJson(currentOutcome(installed), receipt, false) && !completedJournal(installed, generationUncertain));
        receiptFields->setProperty("sourceJournalRecord", installed.record);
        receiptFields->setProperty("phase", "stopped-held"); receiptFields->setProperty("restorationComplete", false);
        check("a current held outcome stays pending after successor backend release", committed
            && writeJson(currentOutcome(installed), receipt, false) && !completedJournal(installed, generationUncertain));
        receiptFields->setProperty("phase", "restored"); receiptFields->setProperty("restorationComplete", true);
        check("only exact current generation guardian completion satisfies v3 custody", committed
            && writeJson(currentOutcome(installed), receipt, false) && completedJournal(installed, generationUncertain) && !generationUncertain);

        // A separate authority fixture keeps legacy receipts and their outcomes
        // intact while exercising purpose-bound physical-output changes.
        const auto changeLease = fixtureRoute.getChildFile("default-output-" + juce::Uuid().toString());
        const auto changeJournal = changeLease.getChildFile("journal.json");
        const auto changeGeneration = juce::Uuid().toString();
        const auto changeDirectory = changeLease.getChildFile("generation-" + changeGeneration);
        const auto oldPhysical = heldJournal["request"]["physicalId"].toString();
        const juce::String newPhysical("changed-physical");
        auto changedOutput = successor.clone();
        changedOutput.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v4");
        changedOutput.getDynamicObject()->setProperty("custodyGeneration", changeGeneration);
        changedOutput["request"].getDynamicObject()->setProperty("physicalId", newPhysical);
        auto* bindingFields = new juce::DynamicObject; juce::var bindingIntent(bindingFields);
        bindingFields->setProperty("originPhysicalId", oldPhysical); bindingFields->setProperty("currentPhysicalId", newPhysical);
        changedOutput.getDynamicObject()->setProperty("outputBindingIntent", bindingIntent);
        Journal changedParsed;
        check("v4 binds another physical output without replacing original roles or ingress",
            parseJournalRecord(changeJournal, changedOutput, changedParsed)
            && allRolesSame(changedParsed.original, parsedHeld.original)
            && sameHeldSource(changedOutput["request"], heldJournal["request"])
            && !sameHeldBinding(changedOutput["request"], heldJournal["request"]));
        const auto rejectsChanged = [&](const juce::var& value)
        { Journal refused; return !parseJournalRecord(changeJournal, value, refused); };
        check("legacy-only parser also refuses v4", !parseJournalRecord(changeJournal, changedOutput, changedParsed, false));
        auto badChanged = changedOutput.clone(); badChanged.getDynamicObject()->removeProperty("outputBindingIntent");
        check("v4 requires explicit output binding intent", rejectsChanged(badChanged));
        badChanged = changedOutput.clone(); badChanged["outputBindingIntent"].getDynamicObject()->setProperty("currentPhysicalId", "other-output");
        check("v4 intent cannot disagree with current physical output", rejectsChanged(badChanged));
        badChanged = changedOutput.clone(); badChanged["outputBindingIntent"].getDynamicObject()->setProperty("originPhysicalId", "other-origin");
        check("v4 intent cannot replace the immutable origin physical output", rejectsChanged(badChanged));
        badChanged = changedOutput.clone(); badChanged["request"].getDynamicObject()->setProperty("captureId", "foreign-capture");
        check("v4 cannot change the held source", rejectsChanged(badChanged));
        badChanged = changedOutput.clone(); badChanged.getDynamicObject()->setProperty("originalCaptureIds", ids({L"foreign", L"capture-media", L"capture-communications"}));
        check("v4 cannot change original protected roles", rejectsChanged(badChanged));
        badChanged = changedOutput.clone(); badChanged.getDynamicObject()->setProperty("originJournalRecord", changedOutput);
        check("v4 cannot embed a recursive current authority", rejectsChanged(badChanged));
        badChanged = successor.clone(); badChanged.getDynamicObject()->setProperty("outputBindingIntent", bindingIntent);
        check("v3 remains strict and refuses v4 intent fields", rejectsSuccessor(badChanged));
        const bool changeSourceReady = changeLease.createDirectory().wasOk() && writeJson(changeJournal, heldJournal, true)
            && changeDirectory.createDirectory().wasOk();
        Journal changeSource;
        auto* changeDescriptorFields = new juce::DynamicObject; juce::var changeDescriptor(changeDescriptorFields);
        changeDescriptorFields->setProperty("journal", changeJournal.getFullPathName());
        changeDescriptorFields->setProperty("record", heldJournal.clone());
        auto* explicitFields = new juce::DynamicObject; juce::var explicitChange(explicitFields);
        explicitFields->setProperty("fromPhysicalId", oldPhysical); explicitFields->setProperty("toPhysicalId", newPhysical);
        changeDescriptorFields->setProperty("outputChange", explicitChange);
        HeldOutputChange typedChange;
        check("explicit descriptor parses its exact previous and selected output into typed intent",
            changeSourceReady && readHeldResume(changeDescriptor, changeSource, &typedChange) && typedChange.requested
            && typedChange.fromPhysicalId == oldPhysical && typedChange.toPhysicalId == newPhysical);
        check("old descriptor reader never acquires output-change authority",
            changeSourceReady && !readHeldResume(changeDescriptor, changeSource));
        auto wrongDescriptor = changeDescriptor.clone();
        wrongDescriptor["outputChange"].getDynamicObject()->setProperty("fromPhysicalId", "stale-output");
        HeldOutputChange refusedChange;
        check("output-change descriptor refuses stale physical source", !readHeldResume(wrongDescriptor, changeSource, &refusedChange));
        wrongDescriptor = changeDescriptor.clone();
        wrongDescriptor["outputChange"].getDynamicObject()->setProperty("toPhysicalId", heldJournal["request"]["targetRenderId"]);
        check("output-change descriptor cannot send output back to its virtual ingress", !readHeldResume(wrongDescriptor, changeSource, &refusedChange));
        check("journal intent alone cannot authorize a physical-output commit",
            changeSourceReady && readJournal(changeJournal, changeSource)
            && !commitHeldCustody(changeSource, changedOutput, changeDirectory));
        auto differentOrigin = changedOutput.clone();
        differentOrigin["originJournalRecord"].getDynamicObject()->setProperty("adapter", "different-origin-record");
        check("typed change cannot replace the exact immutable origin record",
            changeSourceReady && !commitHeldCustody(changeSource, differentOrigin, changeDirectory, typedChange));
        const bool changedCommitted = changeSourceReady && commitHeldCustody(changeSource, changedOutput, changeDirectory, typedChange);
        Journal changedInstalled;
        check("typed output change commits the exact v4 authority", changedCommitted
            && readJournal(changeJournal, changedInstalled) && sameRecord(changedInstalled.record, changedOutput));
        check("committed output change invalidates its old descriptor", changedCommitted
            && !readHeldResume(changeDescriptor, changeSource, &refusedChange));
        auto resumedChanged = changedOutput.clone();
        const auto resumedGeneration = juce::Uuid().toString();
        const auto resumedDirectory = changeLease.getChildFile("generation-" + resumedGeneration);
        resumedChanged.getDynamicObject()->setProperty("custodyGeneration", resumedGeneration);
        check("same-output v4 resume retains its intent without acquiring new output-change authority",
            changedCommitted && resumedDirectory.createDirectory().wasOk()
            && commitHeldCustody(changedInstalled, resumedChanged, resumedDirectory)
            && readJournal(changeJournal, changedInstalled)
            && sameRecord(changedInstalled.record["outputBindingIntent"], bindingIntent));
        auto returnedOutput = resumedChanged.clone();
        const auto returnedGeneration = juce::Uuid().toString();
        const auto returnedDirectory = changeLease.getChildFile("generation-" + returnedGeneration);
        returnedOutput.getDynamicObject()->setProperty("custodyGeneration", returnedGeneration);
        returnedOutput["request"].getDynamicObject()->setProperty("physicalId", oldPhysical);
        returnedOutput["outputBindingIntent"].getDynamicObject()->setProperty("currentPhysicalId", oldPhysical);
        HeldOutputChange returnIntent{newPhysical, oldPhysical, true};
        check("return to origin remains a v4 record with the same immutable baseline",
            parseJournalRecord(changeJournal, returnedOutput, changedParsed)
            && allRolesSame(changedParsed.original, parsedHeld.original));
        check("return to origin still requires this call's typed intent", returnedDirectory.createDirectory().wasOk()
            && !commitHeldCustody(changedInstalled, returnedOutput, returnedDirectory)
            && commitHeldCustody(changedInstalled, returnedOutput, returnedDirectory, returnIntent)
            && readJournal(changeJournal, changedInstalled)
            && changedInstalled.record["outputBindingIntent"]["originPhysicalId"] == juce::var(oldPhysical));
        auto downgraded = returnedOutput.clone();
        const auto downgradeGeneration = juce::Uuid().toString();
        const auto downgradeDirectory = changeLease.getChildFile("generation-" + downgradeGeneration);
        downgraded.getDynamicObject()->setProperty("schema", "aura-default-output-journal-v3");
        downgraded.getDynamicObject()->setProperty("custodyGeneration", downgradeGeneration);
        downgraded.getDynamicObject()->removeProperty("outputBindingIntent");
        check("returning to origin never downgrades current custody to legacy v3",
            downgradeDirectory.createDirectory().wasOk() && !commitHeldCustody(changedInstalled, downgraded, downgradeDirectory));
    }
    RouteReleaseReceiptState regressedRevision; regressedRevision.revision = 11;
    auto oldRelease = releaseFixture(); oldRelease.getDynamicObject()->setProperty("revision", 11);
    check("release revision regression cannot be repaired for another role", permitsReceipt(validRelease, regressedRevision)
        && !permitsReceipt(oldRelease, regressedRevision) && !permitsReceipt(laterRelease, regressedRevision));
    {
        juce::var recoveryRequest(new juce::DynamicObject); SystemRecoveryOptions legacy;
        check("omitted system recovery options retain immediate legacy restoration", parseSystemRecovery(recoveryRequest, legacy)
            && !legacy.waitForDeviceReturn && !legacy.expected && !legacy.deadline);
        juce::var options(new juce::DynamicObject); options.getDynamicObject()->setProperty("waitForDeviceReturn", true);
        recoveryRequest.getDynamicObject()->setProperty("systemRecovery", options); SystemRecoveryOptions explicitWait;
        check("explicit Boolean opt-in admits only bounded device-return waiting", parseSystemRecovery(recoveryRequest, explicitWait)
            && explicitWait.waitForDeviceReturn && !explicitWait.expected);
        options.getDynamicObject()->setProperty("waitForDeviceReturn", 1); SystemRecoveryOptions numeric;
        check("numeric opt-in is refused", !parseSystemRecovery(recoveryRequest, numeric));
        options.getDynamicObject()->setProperty("waitForDeviceReturn", true); options.getDynamicObject()->setProperty("unknown", true);
        SystemRecoveryOptions unknown; check("unknown recovery options are refused", !parseSystemRecovery(recoveryRequest, unknown));
        options.getDynamicObject()->removeProperty("unknown");
        Roles original{{L"original-console", L"original-media", L"communications"}, {L"capture-console", L"capture-media", L"capture-comms"}};
        options.getDynamicObject()->setProperty("expectedRenderIds", ids(original.render)); SystemRecoveryOptions partial;
        check("partial six-role precondition is refused", !parseSystemRecovery(recoveryRequest, partial));
        options.getDynamicObject()->setProperty("expectedCaptureIds", ids(original.capture)); options.getDynamicObject()->setProperty("deadline", "30000");
        SystemRecoveryOptions repeated; check("a resumed lease cannot also request another device-return wait", !parseSystemRecovery(recoveryRequest, repeated));
        options.getDynamicObject()->removeProperty("waitForDeviceReturn"); SystemRecoveryOptions resumed;
        check("one resumed lease carries exact original six roles and one deadline", parseSystemRecovery(recoveryRequest, resumed)
            && resumed.expected && resumed.deadline == 30000 && allRolesSame(original, resumed.original));
        auto current = original; current.render[0] = current.render[1] = L"target";
        check("restoration wait accepts only owned ordinary role states", restorationRolesOwned(original, current, L"target"));
        current.render[0] = L"external";
        check("third ordinary role refuses restoration wait without guessing Windows fallback", !restorationRolesOwned(original, current, L"target"));
        current = original; current.render[2] = L"external";
        check("communication change refuses restoration wait", !restorationRolesOwned(original, current, L"target"));
        current = original; current.capture[1] = L"external";
        check("capture role change refuses restoration wait", !restorationRolesOwned(original, current, L"target"));
        juce::var fault(new juce::DynamicObject); fault.getDynamicObject()->setProperty("reason", "render-fault");
        fault.getDynamicObject()->setProperty("error", int32_t(0x88890004u)); fault.getDynamicObject()->setProperty("renderError", int32_t(0x88890004u));
        check("published matching negative endpoint invalidation admits recovery", systemDeviceLossFault(fault));
        fault.getDynamicObject()->setProperty("error", juce::int64(int32_t(0x88890004u)) - (juce::int64(1) << 32));
        fault.getDynamicObject()->setProperty("renderError", fault["error"]);
        check("out-of-range integer cannot wrap into an eligible HRESULT", !systemDeviceLossFault(fault));
        fault.getDynamicObject()->setProperty("error", int32_t(HRESULT_FROM_WIN32(ERROR_TIMEOUT)));
        fault.getDynamicObject()->setProperty("renderError", fault["error"]);
        check("capture/render wait timeout never enables device-return recovery", !systemDeviceLossFault(fault));
    }
    auto* result = new juce::DynamicObject;
    const juce::String entryPrefix = "Local\\AuraRouteEntry-" + juce::String(GetCurrentProcessId()) + "-";
    const auto entryName = entryPrefix + "{6A4C6D32-0F2D-4A1C-86F8-588C9F235140}";
    check("entry event binds exact route PID and GUID", validEntryName(entryName, GetCurrentProcessId()));
    check("entry event rejects wrong route owner", !validEntryName(entryName, GetCurrentProcessId() + 1));
    check("entry event rejects null GUID", !validEntryName(entryPrefix + "{00000000-0000-0000-0000-000000000000}", GetCurrentProcessId()));
    check("entry event rejects ProgID and malformed name", !validEntryName(entryPrefix + "MMDeviceEnumerator", GetCurrentProcessId()));
    result->setProperty("cases", cases); result->setProperty("failed", failed);
    result->setProperty("defaultWritesPossible", false); result->setProperty("audioStreamsStarted", false);
    result->setProperty("parentPid", juce::int64(actualParentPid())); result->setProperty("helperPid", juce::int64(GetCurrentProcessId()));
    return report.replaceWithText(juce::JSON::toString(juce::var(result), true)) && !failed ? 0 : 2;
}

int runDefaultOutputRecovery(const juce::File& source, const juce::File& statusFile, DefaultRecoveryOrigin origin,
    bool explicitDirectRestore)
{
    const auto directory = statusFile.getParentDirectory(); Journal journal;
    if (statusFile.getFileName() != "status.json" || statusFile.exists() || !noReparse(directory)
        || !uuidName(directory.getFileName(), "recovery-") || directory.getParentDirectory() != source.getParentDirectory()) return 2;
    const auto ownerCreated = creation(GetCurrentProcess()); uint64_t revision = 0;
    bool restored = false, changed = false, alreadyCompleted = false; Handle desktop;
    juce::Array<juce::var> operations; Roles preserved;
    auto publish = [&](const char* phase, const juce::String& message, bool terminal)
    {
        auto* object = new juce::DynamicObject; juce::var report(object);
        object->setProperty("schema", "aura-default-output-guardian-v1"); object->setProperty("revision", juce::int64(++revision));
        object->setProperty("ownerPid", juce::int64(GetCurrentProcessId())); object->setProperty("ownerCreated", juce::String(ownerCreated));
        object->setProperty("phase", phase); object->setProperty("message", message); object->setProperty("terminal", terminal);
        object->setProperty("restorationComplete", restored); object->setProperty("takeoverApplied", changed);
        object->setProperty("recordAlreadyCompleted", alreadyCompleted);
        object->setProperty("restorationVerifiedNow", restored && !alreadyCompleted);
        object->setProperty("explicitRecovery", true); object->setProperty("journal", source.getFullPathName());
        object->setProperty("currentDesktopRecovery", origin == DefaultRecoveryOrigin::currentDesktop);
        object->setProperty("sourceGuardianPid", juce::int64(journal.guardian)); object->setProperty("sourceGuardianCreated", juce::String(journal.guardianCreated));
        object->setProperty("sourceJournalRecord", journal.record); object->setProperty("operations", operations);
        object->setProperty("preservedRenderCommunicationId", juce::String(preserved.render[2].c_str()));
        object->setProperty("preservedCaptureIds", ids(preserved.capture)); object->setProperty("nonAtomicWindowsRoles", true);
        if (journal.holdOutputUntilExplicitRestore)
        {
            object->setProperty("holdOutputUntilExplicitRestore", true);
            object->setProperty("directRestoreExplicitlyRequested", explicitDirectRestore);
            object->setProperty("directRestoreConfirmationRequired", !explicitDirectRestore);
        }
        const bool durable = !terminal || writeJson(directory.getChildFile("outcome.json"), report, true);
        return writeJson(statusFile, report, false) && durable;
    };
    auto fail = [&](const juce::String& message)
    { publish("faulted", message + u(" 原恢复记录未修改。"), true); return 2; };
    if (!ownerCreated || !readJournal(source, journal)) return fail(u("恢复记录身份、结构或文件权限无法核对；默认设备未修改。"));
    // Both orphan and current-window helpers independently enforce consent,
    // before COM/default querying or creating the role-writing adapter.
    if (!directRestorePermitted(journal.holdOutputUntilExplicitRestore, explicitDirectRestore))
        return fail(u("保留入口记录尚未获得明确的“恢复原输出 · 绕过 MASTER”确认；默认设备未修改。"));
    if (origin == DefaultRecoveryOrigin::currentDesktop && !bindCurrentDesktop(journal, desktop))
        return fail(u("恢复进程的实际父窗口身份无法核对；默认设备未修改。"));
    if (!publish("starting", u("正在核对上次接管记录与旧进程；默认设备未修改。"), false)) return 2;
    const auto name = mutexName(); if (name.isEmpty()) return fail(u("当前用户身份无法核对；默认设备未修改。"));
    Handle mutex{CreateMutexW(nullptr, FALSE, name.toWideCharPointer())};
    if (!mutex.value) return fail(u("恢复互斥锁不可用；默认设备未修改。"));
    const DWORD locked = WaitForSingleObject(mutex.value, 0);
    if (locked != WAIT_OBJECT_0 && locked != WAIT_ABANDONED) return fail(u("当前会话已有接管或恢复进程；默认设备未修改。"));
    Journal checked;
    if (!readJournal(source, checked) || juce::JSON::toString(checked.record) != juce::JSON::toString(journal.record))
        return fail(u("取得互斥锁后恢复记录发生变化；默认设备未修改。"));
    if (!recoveryPermitted(journal, origin, desktop.value))
        return fail(u("恢复所属窗口或旧音频进程状态无法核对；默认设备未修改。"));
    bool receiptUncertain = false;
    const bool completed = completedJournal(journal, receiptUncertain, directory);
    if (receiptUncertain) return fail(u("先前恢复凭据无法完整核对；默认设备未修改。"));
    if (completed)
    {
        restored = alreadyCompleted = true;
        return publish("restored", u("记录已处理；保留当前默认选择。"), true) ? 0 : 2;
    }
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Apartment { HRESULT value; ~Apartment() { if (SUCCEEDED(value)) CoUninitialize(); } } com{apartment};
    if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) return fail(u("无法初始化 Windows 默认角色查询；默认设备未修改。"));
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<PolicyConfig> policy;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || FAILED(readRoles(*enumerator.Get(), preserved))) return fail(u("当前默认角色无法核对；默认设备未修改。"));
    Roles original = journal.original;
    // Recovery restores historical ordinary outputs while retaining the user's
    // current communication/capture choices, including intentional later edits.
    original.render[2] = preserved.render[2]; original.capture = preserved.capture;
    if (ordinarySame(original, preserved))
    { restored = true; return publish("restored", u("当前常规/媒体输出已是记录的原设备；未写入默认角色。"), true) ? 0 : 2; }
    bool safePair = true;
    for (size_t i = 0; i < 2; ++i) safePair &= same(preserved.render[i], original.render[i]) || same(preserved.render[i], journal.target);
    if (!safePair) return fail(u("默认输出已有外部选择；为避免联动覆盖，本次未写入。"));
    if (!activeEndpoint(*enumerator.Get(), original.render[0], eRender) || !activeEndpoint(*enumerator.Get(), original.render[1], eRender))
        return fail(u("原播放设备当前不可用；默认设备未修改，请打开 Windows 声音设置。"));
    hr = CoCreateInstance(policyClass, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy));
    if (FAILED(hr)) return fail(u("Windows 默认输出兼容接口不可用。HRESULT ") + juce::String::toHexString(uint32_t(hr)));
    if (!publish("restoring", u("正在恢复记录的原常规/媒体输出，保留当前通信与录音选择。"), false)) return 2;
    auto record = [&](const char* action, int role, HRESULT result, const std::wstring& before)
    {
        changed = true; auto* entry = new juce::DynamicObject;
        entry->setProperty("action", action); entry->setProperty("role", role); entry->setProperty("hresult", int(result));
        entry->setProperty("before", juce::String(before.c_str())); operations.add(juce::var(entry));
    };
    juce::String problem;
    restored = restoreRoles(*enumerator.Get(), *policy.Get(), original, journal.target, record,
        [&] { return directRestorePermitted(journal.holdOutputUntilExplicitRestore, explicitDirectRestore)
            && recoveryPermitted(journal, origin, desktop.value); }, problem);
    const auto message = restored ? u("已恢复记录的原常规/媒体输出；当前通信和录音默认设备保持。")
        : problem + u(" 请核对 Windows 声音设置与 ") + source.getFullPathName();
    const bool receipt = publish(restored ? "restored" : "faulted", message, true);
    ReleaseMutex(mutex.value);
    return restored && receipt ? 0 : 2;
}
}
