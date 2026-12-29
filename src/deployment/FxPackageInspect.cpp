// Read-only, explicit-catalog trust check for the optional FxSound ingress.
// No SDK tools, catalog-store writes, driver loading or device/default changes.
#define NOMINMAX
#include <windows.h>
#include <wintrust.h>
#include <softpub.h>
#include <mscat.h>
#include <array>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {
struct File {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    File() = default;
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};
struct CatalogAdmin {
    HCATADMIN value = nullptr;
    ~CatalogAdmin() { if (value) CryptCATAdminReleaseContext(value, 0); }
};
struct Library {
    HMODULE value = nullptr;
    ~Library() { if (value) FreeLibrary(value); }
};
bool regularAncestry(const std::filesystem::path& path, bool directory)
{
    if (!path.is_absolute()) return false;
    auto current = path;
    bool first = true;
    for (;;) {
        const auto attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            || ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != (first ? directory : true)) return false;
        const auto parent = current.parent_path();
        if (parent.empty() || parent == current) return true;
        current = parent; first = false;
    }
}
bool openInput(const std::filesystem::path& path, File& file)
{
    if (!regularAncestry(path, false)) return false;
    file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file.value == INVALID_HANDLE_VALUE || GetFileType(file.value) != FILE_TYPE_DISK) return false;
    BY_HANDLE_FILE_INFORMATION info {};
    LARGE_INTEGER size {};
    return GetFileInformationByHandle(file.value, &info)
        && !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        && GetFileSizeEx(file.value, &size) && size.QuadPart > 0 && size.QuadPart <= 16 * 1024 * 1024;
}
std::string hex(DWORD value)
{
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}
struct Trust { LONG verify = TRUST_E_FAIL; LONG close = TRUST_E_FAIL; };
Trust verify(GUID action, WINTRUST_DATA& data)
{
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT | WTD_CACHE_ONLY_URL_RETRIEVAL;
    if (IsEqualGUID(action, DRIVER_ACTION_VERIFY)) data.dwProvFlags |= WTD_USE_DEFAULT_OSVER_CHECK;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    Trust result;
    result.verify = WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    result.close = WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    return result;
}
bool passed(const Trust& value) { return value.verify == 0 && value.close == 0; }
void trustJson(std::ostream& out, const Trust& value)
{
    out << "{\"status\":\"" << hex(static_cast<DWORD>(value.verify))
        << "\",\"closeStatus\":\"" << hex(static_cast<DWORD>(value.close)) << "\"}";
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--help") {
        std::cout << "AuraFxPackageInspect ABSOLUTE_PACKAGE_DIRECTORY ABSOLUTE_NEW_REPORT.json\n"
            "Reads fxvad.inf, fxvad.sys and fxvadntamd64.cat only. Cache-only revocation retrieval\n"
            "checks, explicit SHA256 catalog membership and Windows driver trust provider.\n"
            "No install, elevation, certificate import, catalog registration or audio.\n"
            "Success is not runtime Code Integrity, kernel loading or redistribution approval.\n";
        return 0;
    }
    if (argc != 3) return 2;
    const std::filesystem::path directory(argv[1]), report(argv[2]);
    if (!regularAncestry(directory, true) || !report.is_absolute() || report.filename().empty()
        || !regularAncestry(report.parent_path(), true)) return 2;
    const std::array<const wchar_t*, 3> names { L"fxvad.inf", L"fxvad.sys", L"fxvadntamd64.cat" };
    std::array<File, 3> files;
    for (size_t i = 0; i < files.size(); ++i)
        if (!openInput(directory / names[i], files[i])) return 3;
    File output;
    output.value = CreateFileW(report.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (output.value == INVALID_HANDLE_VALUE || GetFileType(output.value) != FILE_TYPE_DISK) return 3;
    BY_HANDLE_FILE_INFORMATION reportInfo {};
    if (!GetFileInformationByHandle(output.value, &reportInfo)
        || (reportInfo.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return 3;
    // Dynamic linking follows Microsoft's contract for the *2 catalog APIs.
    Library library { LoadLibraryExW(L"wintrust.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) };
    using Acquire = BOOL (WINAPI*)(HCATADMIN*, const GUID*, PCWSTR, PCCERT_STRONG_SIGN_PARA, DWORD);
    using Hash = BOOL (WINAPI*)(HCATADMIN, HANDLE, DWORD*, BYTE*, DWORD);
    const auto acquire = library.value ? reinterpret_cast<Acquire>(GetProcAddress(library.value, "CryptCATAdminAcquireContext2")) : nullptr;
    const auto hash = library.value ? reinterpret_cast<Hash>(GetProcAddress(library.value, "CryptCATAdminCalcHashFromFileHandle2")) : nullptr;
    GUID driverAction = DRIVER_ACTION_VERIFY;
    CatalogAdmin admin;
    DWORD nativeError = 0;
    if (!acquire || !hash) nativeError = ERROR_PROC_NOT_FOUND;
    else if (!acquire(&admin.value, &driverAction, L"SHA256", nullptr, 0)) nativeError = GetLastError();
    const auto catalogPath = directory / names[2];
    WINTRUST_FILE_INFO catalog {}; catalog.cbStruct = sizeof(catalog);
    catalog.pcwszFilePath = catalogPath.c_str(); catalog.hFile = files[2].value;
    WINTRUST_DATA catalogData {}; catalogData.dwUnionChoice = WTD_CHOICE_FILE; catalogData.pFile = &catalog;
    const Trust catalogTrust = verify(WINTRUST_ACTION_GENERIC_VERIFY_V2, catalogData);
    bool ok = nativeError == 0 && passed(catalogTrust);
    std::ostringstream json;
    json << "{\"schema\":1,\"catalogAuthenticode\":"; trustJson(json, catalogTrust);
    json << ",\"members\":[";
    for (size_t index = 0; index < 2; ++index) {
        if (index) json << ',';
        DWORD length = 0;
        std::vector<BYTE> digest;
        Trust generic, driver;
        std::wstring tag;
        if (nativeError == 0) {
            LARGE_INTEGER zero {};
            if (!SetFilePointerEx(files[index].value, zero, nullptr, FILE_BEGIN)
                || !hash(admin.value, files[index].value, &length, nullptr, 0)) nativeError = GetLastError();
            else if (length != 32) nativeError = ERROR_INVALID_DATA;
            else {
                digest.resize(length);
                if (!SetFilePointerEx(files[index].value, zero, nullptr, FILE_BEGIN)
                    || !hash(admin.value, files[index].value, &length, digest.data(), 0)) nativeError = GetLastError();
                else if (length != 32) nativeError = ERROR_INVALID_DATA;
            }
        }
        if (nativeError == 0) {
            static constexpr wchar_t digits[] = L"0123456789ABCDEF";
            for (const BYTE byte : digest) { tag += digits[byte >> 4]; tag += digits[byte & 15]; }
            const auto memberPath = directory / names[index];
            WINTRUST_CATALOG_INFO member {}; member.cbStruct = sizeof(member);
            member.pcwszCatalogFilePath = catalogPath.c_str(); member.pcwszMemberTag = tag.c_str();
            member.pcwszMemberFilePath = memberPath.c_str(); member.hMemberFile = files[index].value;
            member.pbCalculatedFileHash = digest.data(); member.cbCalculatedFileHash = length; member.hCatAdmin = admin.value;
            WINTRUST_DATA memberData {}; memberData.dwUnionChoice = WTD_CHOICE_CATALOG; memberData.pCatalog = &member;
            generic = verify(WINTRUST_ACTION_GENERIC_VERIFY_V2, memberData);
            memberData.hWVTStateData = nullptr;
            driver = verify(driverAction, memberData);
        }
        ok = ok && passed(generic) && passed(driver) && nativeError == 0;
        std::string asciiTag;
        for (const auto character : tag) asciiTag += static_cast<char>(character); // generated ASCII hex only
        json << "{\"name\":\"" << (index ? "fxvad.sys" : "fxvad.inf") << "\",\"catalogMemberTag\":\""
            << asciiTag << "\",\"authenticode\":";
        trustJson(json, generic); json << ",\"driverTrust\":"; trustJson(json, driver); json << '}';
    }
    json << "],\"nativeError\":\"" << hex(nativeError) << "\",\"passed\":" << (ok ? "true" : "false")
        << ",\"hashAlgorithm\":\"SHA256 catalog hash (not raw payload SHA256)\",\"revocationPolicyRequested\":\"cache-only whole-chain excluding root\""
        << ",\"onlineRevocationVerified\":false,\"runtimeCodeIntegrityVerified\":false,\"kernelLoadedByThisInvocation\":false"
        << ",\"installedByThisInspection\":false,\"rawPayloadHashesPinned\":false,\"audioStreamsStarted\":false,\"redistributionQualified\":false}\n";
    const auto text = json.str(); DWORD written = 0;
    if (!WriteFile(output.value, text.data(), static_cast<DWORD>(text.size()), &written, nullptr)
        || written != text.size() || !FlushFileBuffers(output.value)) return 3;
    std::cout << (ok ? "Windows catalog/member/driver-provider checks passed.\n" : "Trust check failed; inspect retained status codes.\n");
    return ok ? 0 : 1;
}
