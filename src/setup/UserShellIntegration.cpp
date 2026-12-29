#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "UserShellIntegration.h"
#include <juce_cryptography/juce_cryptography.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#if JUCE_WINDOWS
#include <windows.h>
#include "NamedStreamGuard.h"
#include <shlobj.h>
#include <shobjidl.h>
#include <objidl.h>
#endif

namespace aura::setup
{
namespace
{
struct ShellFailure : std::runtime_error
{ explicit ShellFailure(const juce::String& s) : std::runtime_error(s.toStdString()) {} };
[[noreturn]] void failShell(const juce::String& s) { throw ShellFailure(s); }
#if JUCE_WINDOWS
juce::String error(const juce::String& action, LONG code = static_cast<LONG>(GetLastError()))
{ return action + " (Windows error " + juce::String(static_cast<juce::int64>(code)) + ")"; }
std::wstring wide(const juce::String& s) { return std::wstring(s.toWideCharPointer()); }
std::wstring native(const juce::String& s) { return L"\\\\?\\" + wide(s); }
bool equal(const juce::String& a, const juce::String& b)
{
    const auto x = wide(a), y = wide(b);
    return CompareStringOrdinal(x.c_str(), static_cast<int>(x.size()), y.c_str(), static_cast<int>(y.size()), TRUE) == CSTR_EQUAL;
}
struct Handle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE v = INVALID_HANDLE_VALUE) : h(v) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE && h) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& x) noexcept : h(x.h) { x.h = INVALID_HANDLE_VALUE; }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h; }
};
struct Key
{
    HKEY h = nullptr;
    ~Key() { if (h) RegCloseKey(h); }
};
template<typename T> struct Com
{
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
};
struct Apartment
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Apartment() { if (FAILED(hr)) failShell("Cannot initialise shortcut COM apartment."); }
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
void checked(HRESULT hr, const juce::String& action)
{ if (FAILED(hr)) failShell(action + " (HRESULT " + juce::String::toHexString(static_cast<juce::int64>(static_cast<uint32_t>(hr))) + ")"); }
void inspect(HANDLE h, const juce::String& p, bool directory)
{
    BY_HANDLE_FILE_INFORMATION i{};
    if (!GetFileInformationByHandle(h, &i) || GetFileType(h) != FILE_TYPE_DISK
        || (i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || ((i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory
        || (!directory && i.nNumberOfLinks != 1)) failShell("Unsafe shell path: " + p);
    std::vector<wchar_t> resolved(32768);
    const auto n = GetFinalPathNameByHandleW(h, resolved.data(), static_cast<DWORD>(resolved.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n) failShell(error("Cannot resolve final shell path: " + p));
    if (n >= resolved.size()) failShell("Final shell path exceeds its size bound: " + p);
    if (!equal(juce::String(resolved.data()), "\\\\?\\" + p))
        failShell("Shell path resolved through an alias: " + p + " -> " + juce::String(resolved.data()));
}
struct Programs
{
    juce::String path;
    std::vector<Handle> pins;
    Programs()
    {
        PWSTR p = nullptr;
        const auto hr = SHGetKnownFolderPath(FOLDERID_Programs, KF_FLAG_DEFAULT, nullptr, &p);
        if (SUCCEEDED(hr) && p) path = juce::String(p);
        if (p) CoTaskMemFree(p);
        checked(hr, "Cannot resolve current-user Programs folder.");
        if (path.length() < 3 || path.length() > 32000 || path[1] != ':' || path[2] != '\\'
            || path.containsChar('/') || path.endsWithChar('\\')) failShell("Unsupported Programs folder path.");
        for (int i = 2; i <= path.length(); ++i)
            if (i == path.length() || path[i] == '\\')
            {
                const auto ancestor = i == 2 ? path.substring(0, 3) : path.substring(0, i);
                Handle h(CreateFileW(native(ancestor).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
                if (!h.valid()) failShell(error("Cannot pin Programs ancestry: " + ancestor));
                inspect(h.h, ancestor, true); pins.push_back(std::move(h));
            }
    }
};
juce::String keyName(const UserInstallationInfo& i)
{ return "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\YourRack-" + i.version; }
juce::String shortcutPath(const Programs& p, const UserInstallationInfo& i)
{ return p.path + "\\YourRack " + i.version + ".lnk"; }
bool missing(const juce::String& p)
{
    if (GetFileAttributesW(native(p).c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
}
std::vector<char> linkBytes(const UserInstallationInfo& i)
{
    Apartment apartment;
    Com<IShellLinkW> link;
    checked(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                             reinterpret_cast<void**>(&link.p)), "Cannot create shortcut.");
    checked(link.p->SetPath(wide(i.target + "\\YourRack.exe").c_str()), "Cannot set shortcut target.");
    checked(link.p->SetWorkingDirectory(wide(i.target).c_str()), "Cannot set shortcut working directory.");
    checked(link.p->SetDescription(wide("YourRack " + i.version).c_str()), "Cannot set shortcut description.");
    checked(link.p->SetIconLocation(wide(i.target + "\\YourRack.exe").c_str(), 0), "Cannot set shortcut icon.");
    checked(link.p->SetShowCmd(SW_SHOWNORMAL), "Cannot set shortcut window mode.");
    Com<IPersistStream> persistent;
    checked(link.p->QueryInterface(IID_IPersistStream, reinterpret_cast<void**>(&persistent.p)), "Cannot serialize shortcut.");
    Com<IStream> stream;
    checked(CreateStreamOnHGlobal(nullptr, TRUE, &stream.p), "Cannot allocate shortcut stream.");
    // The Shell Link object supports IPersistStream; no path-based COM save is
    // used, so the eventual on-disk file is created exclusively by CREATE_NEW.
    checked(persistent.p->Save(stream.p, TRUE), "Cannot serialize shortcut stream.");
    STATSTG stat{};
    checked(stream.p->Stat(&stat, STATFLAG_NONAME), "Cannot inspect shortcut stream.");
    if (stat.cbSize.QuadPart == 0 || stat.cbSize.QuadPart > 1024 * 1024) failShell("Shortcut stream exceeds its size bound.");
    LARGE_INTEGER begin{};
    checked(stream.p->Seek(begin, STREAM_SEEK_SET, nullptr), "Cannot rewind shortcut stream.");
    std::vector<char> bytes(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG n = 0;
    checked(stream.p->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &n), "Cannot read shortcut stream.");
    if (n != bytes.size()) failShell("Incomplete shortcut stream.");
    return bytes;
}
juce::String hashOpened(HANDLE h)
{
    LARGE_INTEGER size{}, begin{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 1024 * 1024
        || !SetFilePointerEx(h, begin, nullptr, FILE_BEGIN)) failShell("Shortcut exceeds its size bound or cannot be read.");
    std::vector<char> bytes(static_cast<size_t>(size.QuadPart));
    DWORD n = 0;
    if ((!bytes.empty() && !ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr)) || n != bytes.size())
        failShell("Incomplete shortcut read.");
    return juce::SHA256(bytes.data(), bytes.size()).toHexString();
}
void renameNew(HANDLE h, const juce::String& destination)
{
    const auto name = wide(destination);
    // Keep the counted name length unchanged, but also terminate the storage.
    // Win32 DOS-path normalization on supported Windows builds can inspect
    // beyond FileNameLength; adjacent allocation data must not become a path.
    const auto bytes = offsetof(FILE_RENAME_INFO, FileName) + (name.size() + 1) * sizeof(wchar_t);
    std::vector<unsigned char> storage(bytes, 0);
    auto* r = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    r->ReplaceIfExists = FALSE; r->RootDirectory = nullptr;
    r->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    std::memcpy(r->FileName, name.data(), r->FileNameLength);
    if (!SetFileInformationByHandle(h, FileRenameInfo, r, static_cast<DWORD>(bytes)))
        failShell(error("Cannot publish shortcut without replacement: " + destination));
}
using Values = std::map<std::wstring, juce::String>;
Values values(const UserInstallationInfo& i, const juce::String& shortcut, const juce::String& hash)
{
    return {{L"DisplayName", "YourRack " + i.version}, {L"DisplayVersion", i.version},
            {L"Publisher", "YourRack"}, {L"InstallLocation", i.target},
            {L"UninstallString", "\"" + i.target + "\\Uninstall.exe\""},
            {L"YourRackInstallId", i.installId}, {L"YourRackManifestSha256", i.manifestSha256},
            {L"YourRackUninstallerSha256", i.uninstallerSha256},
            {L"YourRackShortcutPath", shortcut}, {L"YourRackShortcutSha256", hash}};
}
void writeValues(HKEY key, const Values& expected)
{
    for (const auto& [name, value] : expected)
    {
        const auto text = wide(value);
        const auto e = RegSetValueExW(key, name.c_str(), 0, REG_SZ,
                                     reinterpret_cast<const BYTE*>(text.c_str()), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
        if (e != ERROR_SUCCESS) failShell(error("Cannot write new uninstall registration.", e));
    }
    const auto e = RegFlushKey(key);
    if (e != ERROR_SUCCESS) failShell(error("Cannot flush uninstall registration.", e));
}
bool readValue(HKEY key, const wchar_t* name, juce::String& out)
{
    DWORD type = 0, bytes = 0;
    auto e = RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes);
    if (e == ERROR_FILE_NOT_FOUND) return false;
    if (e != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t) || bytes > 65536 || bytes % sizeof(wchar_t))
        failShell("Invalid uninstall registry value.");
    std::vector<wchar_t> text(bytes / sizeof(wchar_t));
    e = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(text.data()), &bytes);
    if (e != ERROR_SUCCESS || type != REG_SZ || bytes != text.size() * sizeof(wchar_t) || text.back() != 0)
        failShell("Changed uninstall registry value.");
    if (std::wcslen(text.data()) + 1 != text.size()) failShell("Embedded NUL in uninstall registry value.");
    out = juce::String(text.data()); return true;
}
bool registryUnchanged(HKEY key, const Values& expected, juce::StringArray& leftovers)
{
    DWORD subkeys = 0, count = 0;
    auto e = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &count, nullptr, nullptr, nullptr, nullptr);
    if (e != ERROR_SUCCESS) failShell(error("Cannot inventory uninstall registration.", e));
    if (subkeys) leftovers.add("registry/subkeys");
    for (DWORD index = 0; index < count; ++index)
    {
        std::array<wchar_t, 256> name{}; DWORD length = static_cast<DWORD>(name.size());
        e = RegEnumValueW(key, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (e != ERROR_SUCCESS) failShell(error("Cannot enumerate uninstall registration.", e));
        const auto it = expected.find(std::wstring(name.data(), length));
        juce::String actual;
        bool unchanged = false;
        try { unchanged = it != expected.end() && readValue(key, name.data(), actual) && actual == it->second; }
        catch (...) {} // A malformed non-binding value is modified content.
        if (!unchanged)
            leftovers.add("registry/" + juce::String(name.data(), static_cast<int>(length)));
    }
    return leftovers.isEmpty();
}
UserInstallationInfo binding(const juce::String& target, const juce::String& expected, bool stopped)
{
    UserInstallationInfo i;
    const auto result = validateUserInstallation(target, expected, i, stopped);
    if (result.failed()) failShell(result.getErrorMessage());
    return i;
}
#endif
}

InstallationResult installUserShellIntegration(const juce::String& target, const juce::String& expected)
{
    InstallationResult r; r.operation = "shell-install"; r.target = target;
    try
    {
#if JUCE_WINDOWS
        const auto i = binding(target, expected, false); r.target = i.target;
        Programs programs;
        const auto destination = shortcutPath(programs, i);
        if (!missing(destination)) failShell("Start Menu shortcut already exists; nothing was adopted or replaced.");
        Key existing;
        const auto present = RegOpenKeyExW(HKEY_CURRENT_USER, wide(keyName(i)).c_str(), 0,
                                           KEY_READ | KEY_WOW64_64KEY, &existing.h);
        if (present == ERROR_SUCCESS) failShell("Uninstall registration already exists; nothing was adopted or overwritten.");
        if (present != ERROR_FILE_NOT_FOUND && present != ERROR_PATH_NOT_FOUND)
            failShell(error("Cannot check current-user uninstall registration.", present));
        const auto bytes = linkBytes(i);
        const auto hash = juce::SHA256(bytes.data(), bytes.size()).toHexString();
        const auto stage = programs.path + "\\.YourRack-" + juce::Uuid().toString().removeCharacters("-") + ".lnk";
        Handle file(CreateFileW(native(stage).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ,
                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!file.valid()) failShell(error("Cannot create private shortcut staging file."));
        r.partial = true;
        r.leftovers.add(stage);
        inspect(file.h, stage, false);
        DWORD written = 0;
        if (!WriteFile(file.h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
            || written != bytes.size() || !FlushFileBuffers(file.h) || hashOpened(file.h) != hash)
            failShell("Shortcut staging write or hash verification failed.");
        // A real Programs parent can still redirect a new file in a packaged
        // desktop context. Validate that exact staged file before publishing
        // an uninstall registration. Keep the atomic new-key race check too.
        Key key; DWORD disposition = 0;
        const auto e = RegCreateKeyExW(HKEY_CURRENT_USER, wide(keyName(i)).c_str(), 0, nullptr, 0,
                                      KEY_READ | KEY_WRITE | DELETE | KEY_WOW64_64KEY, nullptr, &key.h, &disposition);
        if (e != ERROR_SUCCESS) failShell(error("Cannot create current-user uninstall registration.", e));
        if (disposition != REG_CREATED_NEW_KEY) failShell("Uninstall registration already exists; nothing was adopted or overwritten.");
        r.leftovers.add("registry/" + keyName(i));
        writeValues(key.h, values(i, destination, hash));
        renameNew(file.h, destination);
        r.leftovers.removeString(stage);
        r.leftovers.add(destination);
        inspect(file.h, destination, false);
        r.leftovers.clear(); r.success = true; r.partial = false; r.installedFiles = 1;
#else
        juce::ignoreUnused(expected); failShell("Windows is required.");
#endif
    }
    catch (const std::exception& e) { r.error = juce::String::fromUTF8(e.what()); }
    return r;
}

InstallationResult uninstallUserShellIntegration(const juce::String& target, const juce::String& expected)
{
    InstallationResult r; r.operation = "shell-uninstall"; r.target = target;
    try
    {
#if JUCE_WINDOWS
        const auto i = binding(target, expected, true); r.target = i.target;
        Key key;
        auto e = RegOpenKeyExW(HKEY_CURRENT_USER, wide(keyName(i)).c_str(), 0,
                              KEY_READ | KEY_WRITE | DELETE | KEY_WOW64_64KEY, &key.h);
        if (e == ERROR_FILE_NOT_FOUND) { r.success = true; return r; } // Portable install.
        if (e != ERROR_SUCCESS) failShell(error("Cannot inspect current-user uninstall registration.", e));
        juce::String registeredId;
        if (!readValue(key.h, L"YourRackInstallId", registeredId) || registeredId != i.installId)
        {
            // Another same-version copy (or an unbound interrupted key) is
            // not this installation's shell content. Do not adopt or touch it.
            r.success = true; return r;
        }
        Programs programs;
        const auto shortcut = shortcutPath(programs, i);
        auto require = [&](const wchar_t* name, const juce::String& wanted)
        {
            juce::String actual;
            if (!readValue(key.h, name, actual) || actual != wanted) failShell("Uninstall registration ownership binding differs; nothing was removed.");
        };
        require(L"InstallLocation", i.target); require(L"DisplayVersion", i.version);
        require(L"YourRackInstallId", i.installId); require(L"YourRackManifestSha256", i.manifestSha256);
        require(L"YourRackUninstallerSha256", i.uninstallerSha256); require(L"YourRackShortcutPath", shortcut);
        juce::String hash;
        if (!readValue(key.h, L"YourRackShortcutSha256", hash) || hash.length() != 64
            || !hash.containsOnly("0123456789abcdef")) failShell("Invalid owned shortcut hash.");
        const auto expectedValues = values(i, shortcut, hash);
        if (!registryUnchanged(key.h, expectedValues, r.leftovers))
        { r.partial = true; failShell("Modified or unknown registration content was preserved."); }
        if (!missing(shortcut))
        {
            Handle file(CreateFileW(native(shortcut).c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!file.valid()) { r.partial = true; r.leftovers.add(shortcut); failShell(error("Cannot remove owned shortcut.")); }
            inspect(file.h, shortcut, false);
            if (hashOpened(file.h) != hash)
            { r.partial = true; r.leftovers.add(shortcut); failShell("Modified shortcut was preserved with its registration."); }
            DWORD streamError = ERROR_SUCCESS;
            if (!detail::onlyDefaultDataStreams(file.h, native(shortcut).c_str(), false, streamError))
            {
                r.partial = true; r.leftovers.add(shortcut);
                failShell(streamError ? error("Cannot verify shortcut streams; shortcut and registration preserved.", streamError)
                                      : "Additional shortcut data streams preserved with its registration.");
            }
            FILE_DISPOSITION_INFO d{}; d.DeleteFile = TRUE;
            if (!SetFileInformationByHandle(file.h, FileDispositionInfo, &d, sizeof(d)))
            { r.partial = true; r.leftovers.add(shortcut); failShell(error("Cannot remove verified shortcut.")); }
            ++r.removedFiles; r.partial = true;
        }
        for (const auto& [name, wanted] : expectedValues)
        {
            juce::String actual;
            if (!readValue(key.h, name.c_str(), actual)) continue;
            if (actual != wanted) { r.leftovers.add("registry/" + juce::String(name.c_str())); continue; }
            e = RegDeleteValueW(key.h, name.c_str());
            if (e != ERROR_SUCCESS && e != ERROR_FILE_NOT_FOUND)
                failShell(error("Cannot remove unchanged registration value.", e));
            r.partial = true;
        }
        DWORD subkeys = 0, valueCount = 0;
        e = RegQueryInfoKeyW(key.h, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &valueCount, nullptr, nullptr, nullptr, nullptr);
        if (e != ERROR_SUCCESS) failShell(error("Cannot inspect remaining registration content.", e));
        if (subkeys || valueCount)
        { r.leftovers.add("registry/" + keyName(i)); failShell("Remaining registration content was preserved."); }
        RegCloseKey(key.h); key.h = nullptr;
        e = RegDeleteKeyExW(HKEY_CURRENT_USER, wide(keyName(i)).c_str(), KEY_WOW64_64KEY, 0);
        if (e != ERROR_SUCCESS && e != ERROR_FILE_NOT_FOUND) failShell(error("Cannot remove empty owned registration key.", e));
        r.success = true; r.partial = false;
#else
        juce::ignoreUnused(expected); failShell("Windows is required.");
#endif
    }
    catch (const std::exception& e) { r.error = juce::String::fromUTF8(e.what()); }
    return r;
}
}
