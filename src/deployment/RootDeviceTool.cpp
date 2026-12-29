// Low-level, explicitly invoked ROOT-device creator. Not a signed-package
// installer. Never ships DevGen or installs/removes driver packages/defaults.
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include "RootDeviceCreation.h"

namespace {
struct Identity {
    const wchar_t* hardwareId;
    const wchar_t* nodeName;
    const wchar_t* description;
    const wchar_t* alternateHardwareId;
};
constexpr Identity auraIdentity { L"Root\\AURA_VIRTUAL_AUDIO", L"AURA_VIRTUAL_AUDIO", L"AURA Virtual Audio", nullptr };
constexpr Identity fxIdentity { L"Root\\FXVAD", L"FXVAD", L"FxSound Audio Enhancer", L"*FXVAD" };
constexpr GUID mediaClass = {0x4d36e96c,0xe325,0x11ce,{0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18}};
struct DeviceSet {
    HDEVINFO value = INVALID_HANDLE_VALUE;
    ~DeviceSet() { if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value); }
};
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Mutex : Handle {
    bool owned = false;
    ~Mutex() { if (owned) ReleaseMutex(value); }
};
bool elevated()
{
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) return false;
    TOKEN_ELEVATION elevation {}; DWORD bytes = 0;
    return GetTokenInformation(token.value, TokenElevation, &elevation, sizeof(elevation), &bytes)
        && elevation.TokenIsElevated != 0;
}
bool absent(const Identity& identity)
{
    DeviceSet set { SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES) };
    if (set.value == INVALID_HANDLE_VALUE) return false;
    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA info {}; info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInfo(set.value, index, &info)) return GetLastError() == ERROR_NO_MORE_ITEMS;
        std::array<wchar_t, 1024> id {};
        if (!SetupDiGetDeviceInstanceIdW(set.value, &info, id.data(), static_cast<DWORD>(id.size()), nullptr)) return false;
        if (_wcsnicmp(id.data(), L"ROOT\\", 5) != 0) continue;
        DWORD type = 0, bytes = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(set.value, &info, SPDRP_HARDWAREID, &type, nullptr, 0, &bytes)
            && GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
        if (type != REG_MULTI_SZ || bytes < 2 * sizeof(wchar_t) || bytes > 65536 || bytes % sizeof(wchar_t)) return false;
        std::vector<wchar_t> values(bytes / sizeof(wchar_t));
        if (!SetupDiGetDeviceRegistryPropertyW(set.value, &info, SPDRP_HARDWAREID, &type,
                reinterpret_cast<BYTE*>(values.data()), bytes, &bytes) || type != REG_MULTI_SZ) return false;
        if (values[values.size()-1] != 0 || values[values.size()-2] != 0) return false;
        for (size_t offset = 0; offset < values.size() && values[offset];) {
            const auto length = wcslen(values.data() + offset); // bounded by checked double terminator
            if (_wcsicmp(values.data() + offset, identity.hardwareId) == 0
                || (identity.alternateHardwareId
                    && _wcsicmp(values.data() + offset, identity.alternateHardwareId) == 0)) return false;
            offset += length + 1;
        }
    }
}
// Reject reparse ancestry and require an absolute, existing parent. CREATE_NEW
// and a non-shared handle retain the receipt during the whole transaction.
HANDLE openReceipt(const wchar_t* name)
{
    const std::filesystem::path path(name);
    if (!path.is_absolute() || path.filename().empty()) return INVALID_HANDLE_VALUE;
    for (auto parent = path.parent_path();;) {
        const auto attributes = GetFileAttributesW(parent.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)
            || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return INVALID_HANDLE_VALUE;
        const auto next = parent.parent_path();
        if (next == parent || next.empty()) break;
        parent = next;
    }
    return CreateFileW(name, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}
struct Backend {
    const Identity& identity;
    DeviceSet set;
    SP_DEVINFO_DATA info {};
    HANDLE receipt = INVALID_HANDLE_VALUE;
    DWORD registerError = 0;
    ~Backend() { if (receipt != INVALID_HANDLE_VALUE) CloseHandle(receipt); }
    explicit Backend(const Identity& selected) : identity(selected) {}
    bool confirmAbsent() { return absent(identity); }
    bool reserve() {
        set.value = SetupDiCreateDeviceInfoList(&mediaClass, nullptr);
        info.cbSize = sizeof(info);
        return set.value != INVALID_HANDLE_VALUE && SetupDiCreateDeviceInfoW(set.value,
            identity.nodeName, &mediaClass, identity.description, nullptr, DICD_GENERATE_ID, &info);
    }
    bool setHardwareId() {
        std::wstring ids(identity.hardwareId);
        ids.push_back(L'\0');
        ids.push_back(L'\0'); // REG_MULTI_SZ requires both terminators.
        return SetupDiSetDeviceRegistryPropertyW(set.value, &info, SPDRP_HARDWAREID,
            reinterpret_cast<const BYTE*>(ids.data()), static_cast<DWORD>(ids.size() * sizeof(wchar_t))) != FALSE;
    }
    std::wstring instanceId() {
        std::array<wchar_t,1024> value {};
        if (!SetupDiGetDeviceInstanceIdW(set.value, &info, value.data(), static_cast<DWORD>(value.size()), nullptr)) return {};
        const std::wstring id(value.data());
        const auto prefix = std::wstring(L"ROOT\\") + identity.nodeName + L"\\";
        if (id.find(prefix) != 0) return {};
        for (auto c : id) if (!(c >= L'A' && c <= L'Z') && !(c >= L'0' && c <= L'9') && c != L'_' && c != L'\\') return {};
        return id;
    }
    bool registerDevice() {
        const bool result = SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set.value, &info) != FALSE;
        registerError = result ? 0 : GetLastError();
        return result;
    }
    bool record(const char* phase, const std::wstring& instance, bool registered) {
        std::string id;
        for (auto c : instance) { if (c > 127) return false; id += static_cast<char>(c); }
        std::string escaped;
        for (auto c : id) { if (c == '\\') escaped += '\\'; escaped += c; }
        const std::string line = "{\"phase\":\"" + std::string(phase) + "\",\"instanceId\":\"" + escaped
            + "\",\"registered\":" + (registered ? "true" : "false") + ",\"win32Error\":"
            + std::to_string(registerError) + ",\"packageInstallRequested\":false}\n";
        DWORD written = 0;
        return WriteFile(receipt, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)
            && written == line.size() && FlushFileBuffers(receipt);
    }
};
}
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--help") {
        std::cout << "AURA ROOT creator: --create --approved-isolated-install ABSOLUTE_NEW_RECEIPT.jsonl\n"
            "FxSound ROOT creator: --create-fxsound --approved-install ABSOLUTE_NEW_RECEIPT.jsonl\n"
            "Requires separate explicit installation approval, signed package and qualified recoverable target.\n"
            "Caller must preflight existing driver packages/services; this is not a complete installer.\n"
            "Registers a ROOT node; Windows may bind an existing package.\n"
            "No explicit package install, removal, default, security or reboot actions.\n";
        return 0;
    }
    if (argc != 4) return 2;
    const Identity* identity = nullptr;
    if (std::wstring(argv[1]) == L"--create" && std::wstring(argv[2]) == L"--approved-isolated-install")
        identity = &auraIdentity;
    else if (std::wstring(argv[1]) == L"--create-fxsound" && std::wstring(argv[2]) == L"--approved-install")
        identity = &fxIdentity;
    else return 2;
    if (!elevated()) return 4; // never launches an elevation prompt
    Mutex mutex;
    mutex.value = CreateMutexW(nullptr, FALSE, L"Global\\AURA.DriverFirstInstall");
    if (!mutex.value) return 5;
    const auto wait = WaitForSingleObject(mutex.value, 0);
    // Abandoned ownership signals an interrupted prior install; inspect its
    // receipt rather than creating another node. Process exit releases ownership.
    mutex.owned = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    if (wait != WAIT_OBJECT_0) return 5;
    Backend backend(*identity);
    backend.receipt = openReceipt(argv[3]);
    if (backend.receipt == INVALID_HANDLE_VALUE) return 3;
    const bool result = aura::deployment::createRootDevice(backend);
    std::cout << (result ? "Root registration reported success; package/audio unqualified.\n"
        : "Creation did not complete; inspect retained receipt and exact instance before any recovery.\n");
    return result ? 0 : 1;
}
