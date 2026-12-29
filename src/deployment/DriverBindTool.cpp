// Exact-node binding only. Called after verified package staging and explicit
// approval; never scans unrelated nodes or requests a reboot.
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <array>
#include <filesystem>
#include <iostream>
#include <string>

namespace {
struct Identity { const wchar_t* prefix; const wchar_t* hardware; };
constexpr Identity auraIdentity { L"ROOT\\AURA_VIRTUAL_AUDIO\\", L"Root\\AURA_VIRTUAL_AUDIO" };
constexpr Identity fxIdentity { L"ROOT\\FXVAD\\", L"Root\\FXVAD" };
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Set {
    HDEVINFO value = INVALID_HANDLE_VALUE;
    ~Set() { if (value != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(value); }
};
bool record(HANDLE file, const std::wstring& id, const char* phase, bool bound, bool reboot, DWORD error)
{
    std::string escaped;
    for (auto c : id) { if (c > 127) return false; if (c == L'\\') escaped += '\\'; escaped += static_cast<char>(c); }
    const auto line = "{\"phase\":\"" + std::string(phase) + "\",\"instanceId\":\"" + escaped
        + "\",\"bindingReturnedSuccess\":" + (bound ? "true" : "false") + ",\"needReboot\":" + (reboot ? "true" : "false")
        + ",\"win32Error\":" + std::to_string(error) + "}\n";
    DWORD written = 0;
    return WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)
        && written == line.size() && FlushFileBuffers(file);
}
bool safePath(const std::filesystem::path& path, bool existingFile)
{
    if (!path.is_absolute() || path.filename().empty()) return false;
    if (existingFile) {
        const auto attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    }
    for (auto parent = path.parent_path();;) {
        const auto attrs = GetFileAttributesW(parent.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        const auto next = parent.parent_path();
        if (next == parent || next.empty()) break;
        parent = next;
    }
    return true;
}
int bind(const Identity& identity, const wchar_t* idText, const wchar_t* infText, const wchar_t* receiptText)
{
    const std::wstring id(idText), inf(infText);
    if (id.find(identity.prefix) != 0 || id.size() <= wcslen(identity.prefix)) return 2;
    for (auto c : id) if (!(c >= L'A' && c <= L'Z') && !(c >= L'0' && c <= L'9') && c != L'_' && c != L'\\') return 2;
    if (inf.size() >= MAX_PATH || !safePath(infText,true) || !safePath(receiptText,false)) return 2;
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token.value)) return 4;
    TOKEN_ELEVATION elevation {}; DWORD bytes = 0;
    if (!GetTokenInformation(token.value,TokenElevation,&elevation,sizeof(elevation),&bytes) || !elevation.TokenIsElevated) return 4;
    Handle receipt { CreateFileW(receiptText,GENERIC_WRITE,0,nullptr,CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT,nullptr) };
    if (receipt.value == INVALID_HANDLE_VALUE) return 3;
    if (!record(receipt.value,id,"begin",false,false,0)) return 1;
    Set set { SetupDiCreateDeviceInfoList(nullptr,nullptr) };
    SP_DEVINFO_DATA info {}; info.cbSize=sizeof(info);
    if (set.value == INVALID_HANDLE_VALUE || !SetupDiOpenDeviceInfoW(set.value,id.c_str(),nullptr,0,&info)) return 1;
    // Open-by-ID is exact. Require the own single hardware identity as well.
    std::array<wchar_t,1024> hardware {}; DWORD type=0, required=0;
    if (!SetupDiGetDeviceRegistryPropertyW(set.value,&info,SPDRP_HARDWAREID,&type,
        reinterpret_cast<BYTE*>(hardware.data()),static_cast<DWORD>(sizeof(hardware)),&required)
        || type != REG_MULTI_SZ || required != (wcslen(identity.hardware) + 2) * sizeof(wchar_t)
        || hardware[required / sizeof(wchar_t) - 1] != 0 || hardware[required / sizeof(wchar_t) - 2] != 0
        || _wcsicmp(hardware.data(),identity.hardware) != 0) return 1;
    SP_DEVINSTALL_PARAMS_W params {}; params.cbSize=sizeof(params);
    if (!SetupDiGetDeviceInstallParamsW(set.value,&info,&params)) return 1;
    params.Flags &= ~DI_COMPAT_FROM_CLASS;
    params.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
    if (wcscpy_s(params.DriverPath,inf.c_str()) != 0 || !SetupDiSetDeviceInstallParamsW(set.value,&info,&params)
        || !SetupDiBuildDriverInfoList(set.value,&info,SPDIT_COMPATDRIVER)) return 1;
    SP_DRVINFO_DATA_W driver {}; driver.cbSize=sizeof(driver);
    if (!SetupDiEnumDriverInfoW(set.value,&info,SPDIT_COMPATDRIVER,0,&driver)) return 1;
    SP_DRVINFO_DATA_W extra {}; extra.cbSize=sizeof(extra);
    if (SetupDiEnumDriverInfoW(set.value,&info,SPDIT_COMPATDRIVER,1,&extra) || GetLastError() != ERROR_NO_MORE_ITEMS) return 1;
    if (!record(receipt.value,id,"before-bind",false,false,0)) return 1;
    BOOL reboot = FALSE;
    // Explicit candidate, Flags=0: never null best-match, unrelated device scan,
    // INSTALLCOPYINFDRIVERS, force flags or automatic restart.
    const bool result = DiInstallDevice(nullptr,set.value,&info,&driver,0,&reboot) != FALSE;
    const DWORD error = result ? 0 : GetLastError();
    if (!record(receipt.value,id,"bind-result",result,reboot != FALSE,error)) return 1;
    return result ? (reboot ? 3010 : 0) : 1;
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--help") {
        std::cout << "AURA exact binder: --bind --approved-isolated-install EXACT_INSTANCE APPROVED_INF ABSOLUTE_NEW_RECEIPT\n"
            "FxSound exact binder: --bind-fxsound --approved-install EXACT_FXVAD_INSTANCE APPROVED_INF ABSOLUTE_NEW_RECEIPT\n"
            "Requires separately reviewed signature, target, approval and creation receipt. No reboot/default/security/removal.\n";
        return 0;
    }
    if (argc != 6) return 2;
    if (std::wstring(argv[1]) == L"--bind" && std::wstring(argv[2]) == L"--approved-isolated-install")
        return bind(auraIdentity, argv[3],argv[4],argv[5]);
    if (std::wstring(argv[1]) == L"--bind-fxsound" && std::wstring(argv[2]) == L"--approved-install")
        return bind(fxIdentity, argv[3],argv[4],argv[5]);
    return 2;
}
