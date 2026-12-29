#include "IngressSetupSession.h"
#include <juce_cryptography/juce_cryptography.h>
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

#if JUCE_WINDOWS
 #include "transport/InstalledIngress.h"
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <shellapi.h>
 #include <shlobj.h>
#endif

namespace aura::setup
{
namespace
{
using Stage = IngressSetupSession::Stage;
using Snapshot = IngressSetupSession::Snapshot;
constexpr size_t maxInputBytes = 16 * 1024 * 1024, maxJsonBytes = 1024 * 1024;
const char* const binderPin = "cad16a035cb8789596d7c8d9d44cc105f21540f4fc6c0d17edbc7ee39ba83a86";
const std::array<const char*, 8> scripts {{
    "prepare-fxsound-deployment.ps1", "install-fxsound.ps1", "rollback-driver.ps1",
    "driver-install-identities.ps1", "driver-default-recovery.ps1", "driver-store-inventory.ps1",
    "driver-rollback-scope.ps1", "driver-transaction-paths.ps1"
}};
struct Pin { const char* name; const char* sha; };
const std::array<Pin, 10> payloadPins {{
    {"fxvad.inf", "ba175cfddd91b87bdda3f1df2a70249e1742e846b843381eb0438b70f91a110a"},
    {"fxvad.sys", "425629b6309000013e8cd1a9b827bee365d21c9f743873aadd0c3bc96a999d2a"},
    {"fxvadntamd64.cat", "25c8dae186155d20f74feedefb4f84161e4215925b8fd0c898f68f3e50ebcd7d"},
    {"AuraRootDeviceTool.exe", "c77a0e5eaf8547e85ca7e3a6a88a3ea6cb479b2a5c1258198abcf0e0790d5aad"},
    {"AuraWasapiInspect.exe", "ef2a1119024058cb73c83d961e1869edeb257987e7f0e8fbec285a8ac17a9fbc"},
    {"AuraFxPackageInspect.exe", "af72b804489bed985778af0e1fa867db53f1814bddab46618c097c0fb7097307"},
    {"AuraDriverUsageInspect.exe", "ba7dfa29fa74850397620343baa928ef1f223599af9edd649fd8ccea6de339b6"},
    {"msvcp140.dll", "0f885b509a685d2bbfa652fed26b5fb31d88fbdab0a978c641d1c7b8aa460aa9"},
    {"vcruntime140.dll", "d5e4d9a3e835fa679450145d6a7d94e36573a509317111904d9b3712c30d9066"},
    {"vcruntime140_1.dll", "1f2d41c4aa5db0bc33ebf7b66d72943a817d7ce6cbe880502a9403823633093f"}
}};

[[noreturn]] void fail(const juce::String& message) { throw std::runtime_error(message.toStdString()); }
void require(bool condition, const juce::String& message) { if (!condition) fail(message); }
bool isSha(const juce::String& value)
{
    return value.length() == 64 && value.containsOnly("0123456789abcdefABCDEF");
}
juce::var field(const juce::var& value, const char* name)
{
    require(value.isObject() && value.hasProperty(name), "Missing object field: " + juce::String(name));
    return value[name];
}
juce::String textField(const juce::var& value, const char* name)
{
    const auto item = field(value, name);
    require(item.isString(), "Expected string field: " + juce::String(name));
    return item.toString();
}
bool boolField(const juce::var& value, const char* name)
{
    const auto item = field(value, name);
    require(item.isBool(), "Expected real boolean field: " + juce::String(name));
    return static_cast<bool>(item);
}
juce::int64 integerField(const juce::var& value, const char* name)
{
    const auto item = field(value, name);
    require(item.isInt() || item.isInt64(), "Expected integer field: " + juce::String(name));
    return static_cast<juce::int64>(item);
}
juce::Array<juce::var> arrayField(const juce::var& value, const char* name)
{
    const auto item = field(value, name);
    require(item.isArray(), "Expected array field: " + juce::String(name));
    return *item.getArray();
}
juce::var parseJson(const std::vector<unsigned char>& bytes)
{
    juce::var result;
    require(juce::JSON::parse(juce::String::createStringFromData(bytes.data(), static_cast<int>(bytes.size())), result).wasOk()
            && result.isObject(), "Invalid bounded JSON object.");
    return result;
}
juce::String digest(const std::vector<unsigned char>& bytes)
{
    return juce::SHA256(bytes.data(), bytes.size()).toHexString().toLowerCase();
}

#if JUCE_WINDOWS
class Handle
{
public:
    Handle() = default;
    explicit Handle(HANDLE value) : handle(value == INVALID_HANDLE_VALUE ? nullptr : value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : handle(other.release()) {}
    Handle& operator=(Handle&& other) noexcept { if (this != &other) reset(other.release()); return *this; }
    HANDLE get() const { return handle; }
    explicit operator bool() const { return handle != nullptr; }
    HANDLE release() { const auto value = handle; handle = nullptr; return value; }
    void reset(HANDLE value = nullptr) { if (handle) CloseHandle(handle); handle = value; }
private:
    HANDLE handle = nullptr;
};
juce::String winError(const char* operation, DWORD code = GetLastError())
{
    return juce::String(operation) + " (Windows error " + juce::String(static_cast<juce::int64>(code)) + ").";
}
std::wstring wide(const juce::String& value) { return value.toWideCharPointer(); }
juce::String narrow(const std::wstring& value) { return juce::String(value.c_str()); }
std::wstring fullPath(const std::wstring& input)
{
    require(input.size() >= 3 && input[1] == L':' && (input[2] == L'\\' || input[2] == L'/'), "Require an absolute local filesystem path.");
    require(input.find_first_of(L"\r\n\t\"<>|?*") == std::wstring::npos
            && input.find(L':', 2) == std::wstring::npos, "Ambiguous/device/stream paths are unsupported.");
    const DWORD needed = GetFullPathNameW(input.c_str(), 0, nullptr, nullptr);
    require(needed > 0 && needed < 32768, winError("Resolve filesystem path"));
    std::vector<wchar_t> buffer(needed + 1);
    const DWORD count = GetFullPathNameW(input.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    require(count > 0 && count < buffer.size(), winError("Resolve filesystem path"));
    std::wstring result(buffer.data(), count);
    while (result.size() > 3 && result.back() == L'\\') result.pop_back();
    size_t begin = 3;
    while (begin < result.size())
    {
        const auto end = result.find(L'\\', begin);
        const auto component = result.substr(begin, end == std::wstring::npos ? end : end - begin);
        require(!component.empty() && component.back() != L'.' && component.back() != L' ', "Ambiguous filesystem component.");
        if (end == std::wstring::npos) break;
        begin = end + 1;
    }
    return result;
}
std::wstring child(const std::wstring& parent, const std::wstring& name) { return parent + L"\\" + name; }
std::wstring parentOf(const std::wstring& path)
{
    const auto end = path.find_last_of(L'\\');
    require(end != std::wstring::npos && end >= 2, "Missing filesystem parent.");
    return path.substr(0, end == 2 ? 3 : end);
}
void checkKind(HANDLE handle, bool directory)
{
    BY_HANDLE_FILE_INFORMATION info {};
    require(GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info), winError("Inspect held filesystem input"));
    require(!(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            && static_cast<bool>(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory,
            "Require ordinary non-reparse filesystem inputs.");
}
struct HeldFile
{
    Handle handle;
    std::wstring path;
    juce::String expectedSha;
    juce::int64 expectedBytes = 0;
};
struct Target { juce::String computer; int build = 0; };
#endif

struct SessionState
{
    std::mutex mutex;
    Snapshot view;
    juce::File bundle;
    juce::String manifestSha, scriptsDigest;
    bool working = false, installing = false, uncertainProcess = false, installStarted = false;
#if JUCE_WINDOWS
    Handle process, powershellFile;
    HeldFile manifest;
    std::vector<HeldFile> inputs;
    std::vector<Handle> directories, choices;
    std::set<std::wstring> directoryNames;
    std::wstring bundlePath, transactionRoot, powershell, inboxModules;
    Target target;
#endif
};
void failed(SessionState& state, const juce::String& message)
{
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.working = false;
    state.view.stage = Stage::failed;
    state.view.busy = state.uncertainProcess;
    state.view.canInstall = false;
    state.view.title = "Ingress setup stopped";
    state.view.detail = message + " Transactions are retained; no automatic retry or removal is performed.";
}
void schedule(const std::shared_ptr<SessionState>& state, std::function<void(SessionState&)> work)
{
    try
    {
        std::thread([state, work = std::move(work)]
        {
            try { work(*state); }
            catch (const std::exception& error) { failed(*state, juce::String::fromUTF8(error.what())); }
            catch (...) { failed(*state, "Unexpected setup failure."); }
        }).detach();
    }
    catch (const std::exception& error) { failed(*state, juce::String::fromUTF8(error.what())); }
}

#if JUCE_WINDOWS
void holdDirectory(SessionState& state, const std::wstring& input)
{
    const auto path = fullPath(input);
    std::vector<std::wstring> ancestors { path.substr(0, 3) };
    for (size_t offset = 3; offset < path.size();)
    {
        auto next = path.find(L'\\', offset);
        ancestors.push_back(path.substr(0, next));
        if (next == std::wstring::npos) break;
        offset = next + 1;
    }
    for (const auto& ancestor : ancestors)
    {
        if (state.directoryNames.count(ancestor)) continue;
        Handle handle(CreateFileW(ancestor.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        require(static_cast<bool>(handle), winError("Lock directory ancestry"));
        checkKind(handle.get(), true);
        state.directories.push_back(std::move(handle));
        state.directoryNames.insert(ancestor);
    }
}
HeldFile holdFile(SessionState& state, const std::wstring& input)
{
    const auto path = fullPath(input);
    holdDirectory(state, parentOf(path));
    Handle handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    require(static_cast<bool>(handle), winError("Lock input file"));
    checkKind(handle.get(), false);
    return { std::move(handle), path, {}, 0 };
}
std::vector<unsigned char> readHeld(HeldFile& file, size_t maximum)
{
    checkKind(file.handle.get(), false);
    LARGE_INTEGER size {}, start {};
    require(GetFileSizeEx(file.handle.get(), &size) && size.QuadPart > 0
            && static_cast<unsigned long long>(size.QuadPart) <= maximum, "Empty or oversized held input.");
    require(SetFilePointerEx(file.handle.get(), start, nullptr, FILE_BEGIN), winError("Rewind held input"));
    std::vector<unsigned char> bytes(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size())
    {
        DWORD count = 0;
        require(ReadFile(file.handle.get(), bytes.data() + offset, static_cast<DWORD>(bytes.size() - offset), &count, nullptr)
                && count > 0, winError("Read held input"));
        offset += count;
    }
    return bytes;
}
juce::var readJson(SessionState& state, const std::wstring& path)
{
    auto held = holdFile(state, path);
    return parseJson(readHeld(held, maxJsonBytes));
}
Target currentTarget()
{
 #if !defined(_WIN64)
    fail("Native 64-bit Windows frontend is required.");
 #endif
    SYSTEM_INFO system {};
    GetNativeSystemInfo(&system);
    require(system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64, "Only the reviewed native x64 target is supported.");
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1] {};
    DWORD computerLength = MAX_COMPUTERNAME_LENGTH + 1;
    require(GetComputerNameW(computer, &computerLength), winError("Read exact computer name"));
    wchar_t buildText[32] {};
    DWORD size = sizeof(buildText);
    const auto status = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber",
                                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buildText, &size);
    require(status == ERROR_SUCCESS, winError("Read current Windows build", static_cast<DWORD>(status)));
    const juce::String build(buildText);
    require(build.isNotEmpty() && build.length() < 8 && build.containsOnly("0123456789"), "Invalid current Windows build.");
    require(build.getIntValue() >= 19041, "This entry requires Windows build 19041 or later.");
    return { juce::String(computer), build.getIntValue() };
}
void sameTarget(const Target& expected)
{
    const auto actual = currentTarget();
    require(actual.computer == expected.computer && actual.build == expected.build, "Target changed since this review.");
}
void validateBundle(SessionState& state)
{
    require(isSha(state.manifestSha) && isSha(state.scriptsDigest), "Expected manifest and compiled script digests are required.");
    state.bundlePath = fullPath(wide(state.bundle.getFullPathName()));
    holdDirectory(state, state.bundlePath);
    state.manifest = holdFile(state, child(state.bundlePath, L"manifest.json"));
    const auto bytes = readHeld(state.manifest, maxJsonBytes);
    require(digest(bytes) == state.manifestSha, "Bundle manifest bytes do not match the supplied SHA-256.");
    state.manifest.expectedSha = state.manifestSha;
    state.manifest.expectedBytes = static_cast<juce::int64>(bytes.size());
    const auto document = parseJson(bytes);
    require(integerField(document, "schemaVersion") == 1, "Unsupported ingress manifest schema.");
    std::map<juce::String, juce::String> expected;
    for (const auto* script : scripts) expected.emplace("scripts/" + juce::String(script), juce::String());
    for (const auto& pin : payloadPins) expected.emplace("prepared/payload/" + juce::String(pin.name), juce::String(pin.sha));
    expected.emplace("inputs/AuraDriverBindTool.exe", binderPin);
    expected.emplace("README.md", juce::String());
    const auto rows = arrayField(document, "files");
    require(rows.size() == 20, "Ingress bundle requires exactly 20 input records.");
    std::map<juce::String, juce::String> observed;
    for (const auto& row : rows)
    {
        const auto path = textField(row, "path");
        const auto found = expected.find(path);
        require(found != expected.end() && !observed.count(path), "Unknown, unsafe or duplicate ingress manifest path.");
        const auto hash = textField(row, "sha256").toLowerCase();
        const auto length = integerField(row, "bytes");
        require(isSha(hash) && length > 0 && length <= static_cast<juce::int64>(maxInputBytes), "Invalid bounded input record.");
        require(found->second.isEmpty() || found->second == hash, "Manifest cannot select a different native helper or payload.");
        auto held = holdFile(state, child(state.bundlePath, wide(path.replaceCharacter('/', '\\'))));
        const auto content = readHeld(held, maxInputBytes);
        require(static_cast<juce::int64>(content.size()) == length && digest(content) == hash, "Held bundle input hash/length mismatch.");
        held.expectedSha = hash;
        held.expectedBytes = length;
        state.inputs.push_back(std::move(held));
        observed.emplace(path, hash);
    }
    juce::String canonical;
    for (const auto* script : scripts) canonical += juce::String(script) + ":" + observed.at("scripts/" + juce::String(script)) + "\n";
    require(juce::SHA256(canonical.toRawUTF8(), canonical.getNumBytesAsUTF8()).toHexString().toLowerCase() == state.scriptsDigest,
            "Bundle scripts differ from this frontend's compiled script digest.");
    const auto entries = field(document, "entryPoints");
    require(textField(entries, "prepare") == "scripts/prepare-fxsound-deployment.ps1"
            && textField(entries, "install") == "scripts/install-fxsound.ps1"
            && textField(entries, "rollback") == "scripts/rollback-driver.ps1"
            && textField(document, "preparedDirectory") == "prepared"
            && textField(document, "rootBinder") == "inputs/AuraDriverBindTool.exe"
            && textField(document, "rootBinderSha256") == binderPin
            && textField(document, "usageInspectorSha256") == payloadPins[6].sha
            && textField(document, "rollbackProfile") == "fxsound", "Unexpected ingress manifest entrypoint contract.");
}
void recheckHeldBundle(SessionState& state)
{
    auto check = [](HeldFile& file, size_t bound)
    {
        const auto bytes = readHeld(file, bound);
        require(static_cast<juce::int64>(bytes.size()) == file.expectedBytes && digest(bytes) == file.expectedSha, "Previously held bundle input changed.");
    };
    check(state.manifest, maxJsonBytes);
    for (auto& file : state.inputs) check(file, maxInputBytes);
}
void createOrdinaryDirectory(SessionState& state, const std::wstring& path, bool fresh)
{
    if (!CreateDirectoryW(path.c_str(), nullptr))
    {
        const auto error = GetLastError();
        require(!fresh && error == ERROR_ALREADY_EXISTS, winError("Create transaction directory", error));
    }
    holdDirectory(state, path);
}
void createTransaction(SessionState& state)
{
    PWSTR raw = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, nullptr, &raw);
    std::wstring requested;
    if (SUCCEEDED(result) && raw) requested = raw;
    if (raw) CoTaskMemFree(raw);
    require(!requested.empty(), "Current-user LocalAppData is unavailable.");
    // Resolve the existing known folder through its handle first; intentional
    // LocalAppData redirection is accepted only at this boundary.
    Handle base(CreateFileW(requested.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    require(static_cast<bool>(base), winError("Open existing LocalAppData"));
    std::vector<wchar_t> finalPath(32768);
    const auto count = GetFinalPathNameByHandleW(base.get(), finalPath.data(), static_cast<DWORD>(finalPath.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    require(count > 0 && count < finalPath.size(), winError("Resolve physical LocalAppData"));
    std::wstring physical(finalPath.data(), count);
    if (physical.rfind(L"\\\\?\\", 0) == 0) physical.erase(0, 4);
    physical = fullPath(physical);
    holdDirectory(state, physical);
    const auto application = child(physical, L"YourRack"), ingress = child(application, L"Ingress");
    createOrdinaryDirectory(state, application, false);
    createOrdinaryDirectory(state, ingress, false);
    state.transactionRoot = child(ingress, wide(juce::Uuid().toString()));
    createOrdinaryDirectory(state, state.transactionRoot, true);
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.view.transactionDirectory = juce::File(narrow(state.transactionRoot));
}
std::wstring quoteWindows(const std::wstring& value)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (const auto character : value)
    {
        if (character == L'\\') { ++slashes; continue; }
        result.append(slashes * (character == L'"' ? 2 : 1), L'\\');
        slashes = 0;
        if (character == L'"') result += L'\\';
        result += character;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}
juce::String psLiteral(const std::wstring& value) { return "'" + narrow(value).replace("'", "''") + "'"; }
void findPowerShell(SessionState& state)
{
    wchar_t system[MAX_PATH] {};
    require(GetSystemDirectoryW(system, MAX_PATH) > 0, winError("Find native Windows system directory"));
    const std::wstring home = child(system, L"WindowsPowerShell\\v1.0");
    state.powershell = child(home, L"powershell.exe");
    state.inboxModules = child(home, L"Modules");
    holdDirectory(state, state.inboxModules);
    auto executable = holdFile(state, state.powershell);
    state.powershellFile = std::move(executable.handle);
    // The OS executable is held separately from the 20 fixed bundle records;
    // its version is checked by the fixed bootstrap before the script runs.
}
juce::String bootstrap(SessionState& state, bool apply, const std::wstring& choice)
{
    juce::String command = "$ErrorActionPreference='Stop';$env:PSModulePath=" + psLiteral(state.inboxModules)
        + ";try{if($PSVersionTable.PSVersion.Major -ne 5 -or $PSVersionTable.PSVersion.Minor -ne 1 -or ![Environment]::Is64BitProcess){throw 'Native Windows PowerShell 5.1 is required.'};& "
        + psLiteral(child(state.bundlePath, L"scripts\\install-fxsound.ps1"))
        + " -PreparedDirectory " + psLiteral(child(state.bundlePath, L"prepared"))
        + " -RootBinder " + psLiteral(child(state.bundlePath, L"inputs\\AuraDriverBindTool.exe"))
        + " -RootBinderSha256 '" + binderPin + "' -TransactionRoot " + psLiteral(state.transactionRoot)
        + " -OutputDirectory " + psLiteral(child(state.transactionRoot, apply ? L"install" : L"review"));
    if (apply)
        command += " -Apply -ApprovedComputer " + psLiteral(wide(state.target.computer))
            + " -ApprovedBuild " + juce::String(state.target.build)
            + " -ApprovalReference " + psLiteral(choice) + " -RecoveryReference " + psLiteral(choice)
            + " -TargetPolicyReference " + psLiteral(choice);
    command += ";exit 0}catch{[Console]::Error.WriteLine($_.Exception.Message);exit 1}";
    const auto utf16 = command.toUTF16();
    return juce::Base64::toBase64(utf16.getAddress(), utf16.sizeInBytes() - sizeof(juce::uint16));
}
std::wstring parameters(const juce::String& encoded)
{
    return L"-NoLogo -NoProfile -NonInteractive -EncodedCommand " + quoteWindows(wide(encoded));
}
std::vector<wchar_t> childEnvironment(const std::wstring& modules)
{
    const auto raw = GetEnvironmentStringsW();
    require(raw != nullptr, winError("Read parent environment"));
    std::vector<std::wstring> entries;
    try
    {
        for (auto* item = raw; *item; item += wcslen(item) + 1)
        {
            const std::wstring entry(item);
            const auto separator = entry.find(L'=', entry[0] == L'=' ? 1 : 0);
            const auto key = entry.substr(0, separator);
            if (_wcsicmp(key.c_str(), L"PSModulePath") != 0) entries.push_back(entry);
        }
    }
    catch (...) { FreeEnvironmentStringsW(raw); throw; }
    FreeEnvironmentStringsW(raw);
    entries.push_back(L"PSModulePath=" + modules);
    std::sort(entries.begin(), entries.end(), [](const auto& left, const auto& right) { return _wcsicmp(left.c_str(), right.c_str()) < 0; });
    std::vector<wchar_t> result;
    for (const auto& entry : entries) { result.insert(result.end(), entry.begin(), entry.end()); result.push_back(0); }
    result.push_back(0);
    return result;
}
void retainProcess(SessionState& state, Handle process)
{
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.process = std::move(process);
    state.working = false;
}
void launchReview(SessionState& state)
{
    validateBundle(state);
    state.target = currentTarget();
    createTransaction(state);
    findPowerShell(state);
    auto environment = childEnvironment(state.inboxModules);
    auto command = quoteWindows(state.powershell) + L" " + parameters(bootstrap(state, false, {}));
    require(command.size() < 32767, "PowerShell command line is too long.");
    SECURITY_ATTRIBUTES security { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    Handle output(CreateFileW(child(state.transactionRoot, L"review-stdout.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle error(CreateFileW(child(state.transactionRoot, L"review-stderr.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr));
    require(output && error && input, winError("Create review streams"));
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<unsigned char> attributes(attributeBytes);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    require(InitializeProcThreadAttributeList(list, 1, 0, &attributeBytes), winError("Create restricted handle inheritance"));
    struct Cleanup { LPPROC_THREAD_ATTRIBUTE_LIST list; ~Cleanup() { DeleteProcThreadAttributeList(list); } } cleanup { list };
    HANDLE inherited[] { input.get(), output.get(), error.get() };
    require(UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr), winError("Restrict inherited handles"));
    STARTUPINFOEXW startup {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.StartupInfo.hStdInput = input.get(); startup.StartupInfo.hStdOutput = output.get(); startup.StartupInfo.hStdError = error.get();
    startup.lpAttributeList = list;
    PROCESS_INFORMATION process {};
    require(CreateProcessW(state.powershell.c_str(), command.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                           environment.data(), state.bundlePath.c_str(), &startup.StartupInfo, &process), winError("Start read-only review"));
    Handle thread(process.hThread);
    retainProcess(state, Handle(process.hProcess));
}
juce::var validateTerminal(SessionState& state, bool apply, DWORD exitCode)
{
    require(exitCode == 0, "PowerShell returned failure (exit " + juce::String(static_cast<juce::int64>(exitCode)) + "). Inspect retained logs and phases.");
    sameTarget(state.target);
    const auto directory = child(state.transactionRoot, apply ? L"install" : L"review");
    holdDirectory(state, directory);
    WIN32_FIND_DATAW found {};
    const auto search = FindFirstFileW(child(directory, L"phase-*.json").c_str(), &found);
    require(search != INVALID_HANDLE_VALUE, "No terminal phase chain was produced.");
    std::set<std::wstring> names;
    do { names.emplace(found.cFileName); } while (FindNextFileW(search, &found));
    const auto enumerationError = GetLastError();
    FindClose(search);
    require(enumerationError == ERROR_NO_MORE_FILES && names.size() >= 2 && names.size() <= 64, "Incomplete or excessive phase chain.");
    juce::var last;
    int attemptedCount = 0, completedCount = 0;
    for (size_t index = 0; index < names.size(); ++index)
    {
        const auto name = L"phase-" + wide(juce::String(static_cast<int>(index)).paddedLeft('0', 2)) + L".json";
        require(names.count(name) == 1, "Noncontiguous or unsafe phase records.");
        const auto document = readJson(state, child(directory, name));
        require(textField(document, "computer") == state.target.computer && boolField(document, "applyRequested") == apply,
                "Phase target/action does not match this session.");
        const auto attempted = arrayField(document, "commandsAttempted"), completed = arrayField(document, "commandsCompleted");
        require(attempted.size() >= attemptedCount && completed.size() >= completedCount && completed.size() <= attempted.size(), "Incomplete actuator history.");
        require(apply || (attempted.isEmpty() && completed.isEmpty()), "Read-only review attempted a native actuator.");
        if (index == 0) require(textField(document, "phase") == "started", "Unknown phase-chain beginning.");
        attemptedCount = attempted.size(); completedCount = completed.size();
        last = document;
    }
    require(field(last, "error").isVoid(), "Terminal phase contains an error.");
    require(textField(last, "phase") == (apply ? "binding-confirmed" : "prepared"), "No confirmed terminal phase.");
    require(boolField(last, "windowsDriverTrustPassedOnPreparationHost"), "Fresh Windows driver trust was not confirmed.");
    require(boolField(last, "privateRuntimeStaged") && !boolField(last, "ambientVcRuntimeRequired")
            && boolField(last, "rollbackUsageInspectorStaged"), "Offline recovery inputs were not retained.");
    const auto review = readJson(state, child(directory, L"prepared\\review.json"));
    require(integerField(review, "preparationHostBuild") == state.target.build
            && !boolField(review, "streamsStarted") && !boolField(review, "installedByThisPreparation")
            && boolField(review, "windowsCatalogMemberTrustPassedOnPreparationHost")
            && boolField(review, "windowsDriverTrustProviderPassedOnPreparationHost"), "Fresh target preparation/trust contract is incomplete.");
    const bool eligible = boolField(review, "firstInstallEligible");
    const bool inventoryAbsent = arrayField(review, "existingNodes").isEmpty() && arrayField(review, "existingPackages").isEmpty()
        && !boolField(review, "servicePresent");
    require(eligible == inventoryAbsent && boolField(last, "firstInstallEligible") == eligible, "First-install inventory is inconsistent.");
    const auto status = readJson(state, child(directory, L"prepared\\preparation-status.json"));
    require(boolField(status, "completed") && !boolField(status, "installedByThisPreparation"), "Preparation did not complete.");
    if (apply)
    {
        require(eligible && attemptedCount == 3 && completedCount == 3
                && boolField(last, "bindingVerified") && boolField(last, "defaultsMatchBaseline") && boolField(last, "defaultsRestored")
                && !boolField(last, "rebootRequired") && !boolField(last, "audioVerified") && !boolField(last, "rollbackVerified"),
                "Binding/default-baseline completion was not confirmed; no installation success claim.");
        const auto completed = arrayField(last, "commandsCompleted");
        const char* const expectedNames[] { "create-node", "stage-package", "bind-node" };
        for (int index = 0; index < 3; ++index)
            require(textField(completed[index], "name") == expectedNames[index] && integerField(completed[index], "exitCode") == 0,
                    "Actuator return history is not complete/successful.");
    }
    return last;
}
bool applyWorkConfirmedReturned(SessionState& state)
{
    // PowerShell can exit while a native child is still running. Only a complete
    // durable actuator-return chain permits releasing an unsuccessful session.
    try
    {
        const auto directory = child(state.transactionRoot, L"install");
        holdDirectory(state, directory);
        WIN32_FIND_DATAW row {};
        const auto search = FindFirstFileW(child(directory, L"phase-*.json").c_str(), &row);
        if (search == INVALID_HANDLE_VALUE) return false;
        std::set<std::wstring> names;
        do { names.emplace(row.cFileName); } while (FindNextFileW(search, &row));
        const auto error = GetLastError(); FindClose(search);
        if (error != ERROR_NO_MORE_FILES || names.empty() || names.size() > 64) return false;
        int attempted = 0, completed = 0;
        for (size_t index = 0; index < names.size(); ++index)
        {
            const auto name = L"phase-" + wide(juce::String(static_cast<int>(index)).paddedLeft('0', 2)) + L".json";
            if (!names.count(name)) return false;
            const auto phase = readJson(state, child(directory, name));
            if (textField(phase, "computer") != state.target.computer || !boolField(phase, "applyRequested")) return false;
            if (index == 0 && textField(phase, "phase") != "started") return false;
            const auto nextAttempted = arrayField(phase, "commandsAttempted");
            const auto nextCompleted = arrayField(phase, "commandsCompleted");
            if (nextAttempted.size() < attempted || nextCompleted.size() < completed
                || nextCompleted.size() > nextAttempted.size()) return false;
            for (const auto& action : nextCompleted) integerField(action, "exitCode");
            attempted = nextAttempted.size(); completed = nextCompleted.size();
        }
        return attempted == completed;
    }
    catch (...) { return false; }
}
std::pair<IngressSetupSession::EndpointState, juce::String> inspectEndpoints(bool fxSoundOnly)
{
    using Result = IngressSetupSession::EndpointState;
    try
    {
        const auto found = queryInstalledIngresses();
        const auto label = [](const AudioEndpoint& endpoint)
        { return juce::String(endpoint.name.c_str()).replaceCharacters("\r\n\t", "   ").trim(); };
        juce::StringArray names;
        for (const auto& entry : found.entries)
            if (!fxSoundOnly || entry.kind == InstalledIngressKind::fxSound)
                names.addIfNotAlreadyThere(entry.kind == InstalledIngressKind::vbCable
                    ? label(entry.playback) + juce::String::fromUTF8(" → ") + label(entry.endpoint) : label(entry.endpoint));
        if (!names.isEmpty()) return {Result::active, names.joinIntoString("\n", 0, 2)};
        if (!fxSoundOnly && found.knownDriverPresent) return {Result::driverPresent, {}};
        return {FAILED(found.error) || found.unavailable ? Result::inconclusive : Result::absent, {}};
    }
    catch (...) { return {Result::inconclusive, {}}; }
}
void finish(SessionState& state, DWORD exitCode)
{
    const bool apply = state.installing;
    juce::var last;
    try { last = validateTerminal(state, apply, exitCode); }
    catch (...)
    {
        if (apply && !applyWorkConfirmedReturned(state))
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            state.uncertainProcess = true;
        }
        throw;
    }
    const bool eligible = boolField(last, "firstInstallEligible");
    const auto [endpointState, endpointNames] = inspectEndpoints(apply);
    const bool useExisting = IngressSetupSession::useExistingInput(endpointState);
    const bool offerInstall = !apply && eligible && !useExisting;
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.working = false; state.view.busy = false;
    state.view.canInstall = offerInstall;
    state.view.endpointState = endpointState;
    state.view.endpointNames = endpointNames;
    state.view.stage = apply ? Stage::installed : offerInstall ? Stage::readyToInstall : Stage::existingInput;
    state.view.title = apply ? "Ingress binding confirmed" : offerInstall ? "Ready for explicit installation" : "Existing input preserved";
    state.view.detail = apply
        ? "The exact driver binding and ordinary output baseline were confirmed. Audio, rollback and clean-machine qualification remain unproven. Keep this transaction."
        : (offerInstall ? "Fresh package trust and absent FXVAD inventory were confirmed on this computer/build. Installation requires a separate explicit administrator confirmation; runtime driver loading and rollback are not qualified."
                        : endpointState == IngressSetupSession::EndpointState::active ? "A ready virtual input was found. Open system wiring to use it."
                        : useExisting ? "A driver was found without an active input. Enable the endpoint and recheck."
                        : "An FXVAD node, package or service already exists. First-install is disabled; nothing was removed or installed.");
}
std::wstring writeChoice(SessionState& state)
{
    const auto path = child(state.transactionRoot, L"install-choice-" + wide(juce::Uuid().toString()) + L".json");
    auto* record = new juce::DynamicObject();
    record->setProperty("schemaVersion", 1);
    record->setProperty("action", "install-fixed-fxsound-and-restore-install-owned-ordinary-output-defaults");
    record->setProperty("confirmedUtc", juce::Time::getCurrentTime().toISO8601(true));
    record->setProperty("computer", state.target.computer);
    record->setProperty("build", state.target.build);
    record->setProperty("bundleManifestSha256", state.manifestSha);
    record->setProperty("compiledScriptsDigest", state.scriptsDigest);
    record->setProperty("rootBinderSha256", binderPin);
    record->setProperty("transactionRoot", narrow(state.transactionRoot));
    record->setProperty("outputDirectory", narrow(child(state.transactionRoot, L"install")));
    record->setProperty("explicitUserButtonConfirmation", true);
    record->setProperty("rollbackExecutionQualified", false);
    record->setProperty("audioQualified", false);
    record->setProperty("runtimeCodeIntegrityQualified", false);
    const auto json = juce::JSON::toString(juce::var(record), true) + "\n";
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    require(static_cast<bool>(file), winError("Create exact install choice"));
    DWORD written = 0;
    const auto length = static_cast<DWORD>(json.getNumBytesAsUTF8());
    require(WriteFile(file.get(), json.toRawUTF8(), length, &written, nullptr) && written == length && FlushFileBuffers(file.get()), winError("Persist install choice"));
    file.reset();
    auto held = holdFile(state, path);
    const auto saved = readHeld(held, maxJsonBytes);
    require(digest(saved) == juce::SHA256(json.toRawUTF8(), json.getNumBytesAsUTF8()).toHexString().toLowerCase(), "Install choice changed before its read-only lock.");
    state.choices.push_back(std::move(held.handle));
    return path;
}
void launchInstall(SessionState& state, HWND parent)
{
    require(!state.installStarted, "This session already started an install; do not retry.");
    recheckHeldBundle(state);
    sameTarget(state.target);
    require(GetFileAttributesW(child(state.transactionRoot, L"install").c_str()) == INVALID_FILE_ATTRIBUTES
            && GetLastError() == ERROR_FILE_NOT_FOUND, "Install output is no longer fresh; do not reuse it.");
    const auto choice = writeChoice(state);
    const auto encoded = bootstrap(state, true, choice);
    const auto arguments = parameters(encoded);
    require(arguments.size() + state.powershell.size() < 32767, "Elevated PowerShell command line is too long.");
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    require(SUCCEEDED(com), "COM initialization for explicit elevation failed.");
    struct Cleanup { ~Cleanup() { CoUninitialize(); } } cleanup;
    SHELLEXECUTEINFOW execute {};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    execute.hwnd = parent; execute.lpVerb = L"runas"; execute.lpFile = state.powershell.c_str();
    execute.lpParameters = arguments.c_str(); execute.lpDirectory = state.bundlePath.c_str(); execute.nShow = SW_HIDE;
    if (!ShellExecuteExW(&execute))
    {
        const auto error = GetLastError();
        if (error == ERROR_CANCELLED)
        {
            const std::lock_guard<std::mutex> lock(state.mutex);
            state.working = false; state.installing = false;
            state.view.stage = Stage::readyToInstall; state.view.busy = false; state.view.canInstall = true;
            state.view.title = "Installation cancelled";
            state.view.detail = "Elevation was cancelled. No automatic retry occurs; the choice record is retained.";
            return;
        }
        fail(winError("Start explicitly approved installation", error));
    }
    { const std::lock_guard<std::mutex> lock(state.mutex); state.installStarted = true; }
    if (!execute.hProcess)
    {
        { const std::lock_guard<std::mutex> lock(state.mutex); state.uncertainProcess = true; }
        fail("Windows reported a launch without an original process handle. Installation state is uncertain; another install and closing this session are disabled.");
    }
    retainProcess(state, Handle(execute.hProcess));
}
#endif
}

struct IngressSetupSession::Impl
{
    std::shared_ptr<SessionState> state = std::make_shared<SessionState>();
};
IngressSetupSession::IngressSetupSession(juce::File bundle, juce::String manifestSha256, juce::String compiledScriptsDigest)
    : impl(std::make_unique<Impl>())
{
    impl->state->bundle = std::move(bundle);
    impl->state->manifestSha = manifestSha256.toLowerCase();
    impl->state->scriptsDigest = compiledScriptsDigest.toLowerCase();
    impl->state->view.title = "Optional system input setup";
    impl->state->view.detail = "Review starts only after your explicit action. Existing input is preserved.";
}
IngressSetupSession::~IngressSetupSession() = default; // Close handles only; never terminate an installer.
bool IngressSetupSession::startReview()
{
    const auto state = impl->state;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        const auto& view = state->view;
        const bool existingWithoutReview = view.stage == Stage::existingInput && view.transactionDirectory == juce::File();
        if ((view.stage != Stage::idle && !existingWithoutReview) || state->working) return false;
        state->working = true; state->view.stage = Stage::checking;
        state->view.busy = true; state->view.canInstall = false;
        state->view.title = "Checking offline input bundle";
        state->view.detail = "Verifying locked files and preparing a fresh read-only target review.";
    }
 #if JUCE_WINDOWS
    schedule(state, [](SessionState& data)
    {
        const auto [endpointState, endpointNames] = inspectEndpoints(false);
        if (!useExistingInput(endpointState)) { launchReview(data); return; }
        const std::lock_guard<std::mutex> lock(data.mutex);
        data.view.stage = Stage::existingInput;
        const bool available = endpointState == EndpointState::active;
        data.view.title = available ? "Existing input found" : "Existing input driver found";
        data.view.detail = available ? "Open system wiring to use the verified endpoint."
                                     : "Enable the existing playback endpoint and recheck.";
        data.view.endpointState = endpointState;
        data.view.endpointNames = endpointNames;
        data.view.busy = data.working = false;
    });
    return true;
 #else
    failed(*state, "Ingress setup requires native x64 Windows.");
    return false;
 #endif
}
bool IngressSetupSession::refreshEndpoint()
{
#if JUCE_WINDOWS
    const auto state = impl->state;
    bool fxSoundOnly = false;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        const auto stage = state->view.stage;
        if (state->working || (stage != Stage::idle && stage != Stage::existingInput && stage != Stage::installed)) return false;
        fxSoundOnly = state->view.stage == Stage::installed;
        state->working = true;
        state->view.busy = true;
    }
    schedule(state, [fxSoundOnly](SessionState& data)
    {
        const auto [endpointState, endpointNames] = inspectEndpoints(fxSoundOnly);
        const std::lock_guard<std::mutex> lock(data.mutex);
        data.view.endpointState = endpointState;
        data.view.endpointNames = endpointNames;
        if (data.view.transactionDirectory == juce::File())
        {
            const bool available = endpointState == EndpointState::active;
            const bool driver = endpointState == EndpointState::driverPresent;
            data.view.stage = useExistingInput(endpointState) ? Stage::existingInput : Stage::idle;
            data.view.title = available ? "Existing input found" : driver ? "Existing input driver found" : "No verified virtual input";
            data.view.detail = available ? "Open system wiring to use the verified endpoint."
                : driver ? "Enable the existing playback endpoint and recheck."
                                         : "Installation review requires an explicit action.";
        }
        data.view.busy = false;
        data.working = false;
    });
    return true;
#else
    return false;
#endif
}
bool IngressSetupSession::startInstall(void* parentNativeWindow)
{
    const auto state = impl->state;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        if (state->view.stage != Stage::readyToInstall || !state->view.canInstall || state->working || state->installStarted) return false;
        state->working = true; state->installing = true;
        state->view.stage = Stage::installing; state->view.busy = true; state->view.canInstall = false;
        state->view.title = "Waiting for explicit administrator installation";
        state->view.detail = "Keep this window open. Failure will retain the transaction without automatic removal or retry.";
    }
 #if JUCE_WINDOWS
    schedule(state, [parentNativeWindow](SessionState& data)
    {
        const auto [endpointState, endpointNames] = inspectEndpoints(false);
        if (!useExistingInput(endpointState)) { launchInstall(data, static_cast<HWND>(parentNativeWindow)); return; }

        const std::lock_guard<std::mutex> lock(data.mutex);
        data.view.stage = Stage::existingInput;
        data.view.endpointState = endpointState;
        data.view.endpointNames = endpointNames;
        data.view.title = "Existing input detected before installation";
        data.view.detail = "The installation did not start. The existing input driver was preserved.";
        data.installing = data.working = data.view.busy = false;
    });
    return true;
 #else
    juce::ignoreUnused(parentNativeWindow);
    failed(*state, "Ingress setup requires native x64 Windows.");
    return false;
 #endif
}
void IngressSetupSession::poll()
{
 #if JUCE_WINDOWS
    const auto state = impl->state;
    DWORD exitCode = 0;
    bool terminal = false, waitFailed = false;
    {
        const std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->process || state->working) return;
        const auto wait = WaitForSingleObject(state->process.get(), 0);
        if (wait == WAIT_TIMEOUT) return;
        if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(state->process.get(), &exitCode))
        {
            state->uncertainProcess = true;
            waitFailed = true;
        }
        else
        {
            state->process.reset(); state->working = true; terminal = true;
        }
    }
    if (waitFailed) failed(*state, "The original installer process cannot be observed. State is uncertain; do not retry.");
    if (terminal) schedule(state, [exitCode](SessionState& data) { finish(data, exitCode); });
 #endif
}
IngressSetupSession::Snapshot IngressSetupSession::snapshot() const
{
    const std::lock_guard<std::mutex> lock(impl->state->mutex);
    return impl->state->view;
}
bool IngressSetupSession::canClose() const
{
    const auto state = impl->state;
    const std::lock_guard<std::mutex> lock(state->mutex);
 #if JUCE_WINDOWS
    return !state->working && !state->process && !state->uncertainProcess;
 #else
    return !state->working;
 #endif
}
}
