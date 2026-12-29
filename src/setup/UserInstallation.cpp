#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "UserInstallation.h"
#include <juce_cryptography/juce_cryptography.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#if JUCE_WINDOWS
#include <windows.h>
#include <tlhelp32.h>
#include "NamedStreamGuard.h"
#endif

namespace aura::setup
{
juce::var InstallationResult::toJson() const
{
    auto* o = new juce::DynamicObject;
    o->setProperty("success", success); o->setProperty("partial", partial);
    o->setProperty("operation", operation); o->setProperty("target", target);
    o->setProperty("error", error); o->setProperty("installedFiles", installedFiles);
    o->setProperty("removedFiles", removedFiles);
    juce::Array<juce::var> paths;
    for (const auto& p : leftovers) paths.add(p);
    o->setProperty("leftovers", paths);
    return juce::var(o);
}

namespace
{
struct Failure : std::runtime_error
{
    explicit Failure(const juce::String& s) : std::runtime_error(s.toStdString()) {}
};
[[noreturn]] void fail(const juce::String& s) { throw Failure(s); }
bool hex(const juce::String& s, int length)
{
    return s.length() == length && s.containsOnly("0123456789abcdefABCDEF");
}
bool versionValid(const juce::String& s)
{
    return s.length() >= 2 && s.length() <= 32 && s[0] == 'v'
        && s.substring(1).containsOnly("0123456789");
}

#if JUCE_WINDOWS
constexpr uint64_t maxFileBytes = 256ull * 1024 * 1024;
constexpr uint64_t maxTotalBytes = 1024ull * 1024 * 1024;
constexpr size_t maxFiles = 1024, maxInventory = 8192;
const juce::String manifestName = "SHA256.json", receiptName = ".yourrack-install.json";
const juce::String uninstallName = "Uninstall.exe";

juce::String winError(const juce::String& action, DWORD error = GetLastError())
{
    return action + " (Windows error " + juce::String(static_cast<juce::int64>(error)) + ")";
}
struct Handle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    ~Handle() { reset(); }
    Handle(Handle&& x) noexcept : h(x.h) { x.h = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&& x) noexcept
    { if (this != &x) { reset(); h = x.h; x.h = INVALID_HANDLE_VALUE; } return *this; }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
    void reset() { if (valid()) CloseHandle(h); h = INVALID_HANDLE_VALUE; }
};
struct FindHandle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    ~FindHandle() { if (h != INVALID_HANDLE_VALUE) FindClose(h); }
};
struct OrdinalLess
{
    bool operator()(const std::wstring& a, const std::wstring& b) const
    { return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN; }
};
bool equalPath(const juce::String& a, const juce::String& b)
{
    const std::wstring x(a.toWideCharPointer()), y(b.toWideCharPointer());
    return CompareStringOrdinal(x.c_str(), static_cast<int>(x.size()), y.c_str(), static_cast<int>(y.size()), TRUE) == CSTR_EQUAL;
}
std::wstring wide(const juce::String& s) { return std::wstring(s.toWideCharPointer()); }
std::wstring native(const juce::String& s) { return L"\\\\?\\" + wide(s); }

bool componentValid(const juce::String& s)
{
    if (s.isEmpty() || s.length() > 255 || s == "." || s == ".."
        || s.endsWithChar('.') || s.endsWithChar(' ')) return false;
    for (const auto c : s)
        if (c < 32 || c == 127 || juce::String("<>:\"/\\|?*").containsChar(c)) return false;
    const auto stem = s.upToFirstOccurrenceOf(".", false, false).trimEnd().toUpperCase();
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CLOCK$"
        || stem == "CONIN$" || stem == "CONOUT$") return false;
    if (stem.length() == 4 && (stem.startsWith("COM") || stem.startsWith("LPT")))
    {
        const auto c = stem[3];
        if ((c >= '1' && c <= '9') || c == 0x00b9 || c == 0x00b2 || c == 0x00b3) return false;
    }
    return true;
}
juce::String absolutePath(const juce::String& input)
{
    auto p = input.replaceCharacter('/', '\\');
    if (p.length() < 3 || p.length() > 32700 || p[1] != ':' || p[2] != '\\'
        || !((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')))
        fail("An absolute drive-rooted path is required: " + input);
    if (p.length() > 3 && p.endsWithChar('\\')) p = p.dropLastCharacters(1);
    if (p.length() == 3) return p.substring(0, 1).toUpperCase() + p.substring(1);
    int start = 3;
    for (int i = 3; i <= p.length(); ++i)
        if (i == p.length() || p[i] == '\\')
        {
            if (!componentValid(p.substring(start, i))) fail("Ambiguous or reserved path component: " + input);
            start = i + 1;
        }
    return p.substring(0, 1).toUpperCase() + p.substring(1);
}
juce::String existingSourcePath(const juce::String& input)
{
    const auto path = absolutePath(input);
    std::vector<wchar_t> expanded(32768);
    const auto length = GetLongPathNameW(native(path).c_str(), expanded.data(), static_cast<DWORD>(expanded.size()));
    if (!length || length >= expanded.size()) fail(winError("Cannot expand existing source path: " + path));
    auto result = juce::String(expanded.data());
    if (result.startsWith("\\\\?\\")) result = result.substring(4);
    // Expanding 8.3 names does not authorize junctions: every ancestor and
    // opened file is still pinned and compared with its final physical path.
    return absolutePath(result);
}
juce::String relativePath(const juce::String& input)
{
    if (input.isEmpty() || input.length() > 32000 || input.containsChar('\\'))
        fail("Manifest names must be unambiguous forward-slash relative paths.");
    int start = 0;
    for (int i = 0; i <= input.length(); ++i)
        if (i == input.length() || input[i] == '/')
        {
            if (!componentValid(input.substring(start, i))) fail("Unsafe manifest path: " + input);
            start = i + 1;
        }
    return input;
}
juce::String join(const juce::String& root, const juce::String& relative)
{
    const auto p = root + (root.endsWithChar('\\') ? "" : "\\") + relative.replaceCharacter('/', '\\');
    if (p.length() > 32700) fail("Combined path is too long.");
    return p;
}
bool within(const juce::String& child, const juce::String& root)
{
    return equalPath(child, root) || (child.length() > root.length()
        && equalPath(child.substring(0, root.length()), root)
        && (root.endsWithChar('\\') || child[root.length()] == '\\'));
}
void samePhysicalPath(HANDLE h, const juce::String& expected)
{
    std::vector<wchar_t> b(32768);
    const auto n = GetFinalPathNameByHandleW(h, b.data(), static_cast<DWORD>(b.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= b.size()) fail(winError("Cannot resolve opened path: " + expected));
    auto actual = juce::String(b.data());
    if (!actual.startsWith("\\\\?\\")) fail("Unsupported resolved path: " + expected);
    actual = actual.substring(4);
    if (!equalPath(actual, expected)) fail("Opened path resolved through an alias: " + expected);
}
BY_HANDLE_FILE_INFORMATION info(HANDLE h, const juce::String& p, bool directory)
{
    BY_HANDLE_FILE_INFORMATION i{};
    if (!GetFileInformationByHandle(h, &i)) fail(winError("Cannot inspect: " + p));
    if ((i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || ((i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory
        || GetFileType(h) != FILE_TYPE_DISK || (!directory && i.nNumberOfLinks != 1))
        fail("Not a single-link regular " + juce::String(directory ? "directory: " : "file: ") + p);
    samePhysicalPath(h, p);
    return i;
}
uint64_t fileSize(HANDLE h, const juce::String& p, uint64_t limit = maxFileBytes)
{
    LARGE_INTEGER n{};
    if (!GetFileSizeEx(h, &n) || n.QuadPart < 0 || static_cast<uint64_t>(n.QuadPart) > limit)
        fail("File is unreadable or exceeds its size limit: " + p);
    return static_cast<uint64_t>(n.QuadPart);
}
struct DirectoryLocks
{
    std::map<std::wstring, Handle, OrdinalLess> handles;
    HANDLE lock(const juce::String& p, bool deletable = false)
    {
        const auto key = wide(p);
        if (const auto it = handles.find(key); it != handles.end()) return it->second.h;
        // Attribute-only directory opens do not establish the sharing barrier
        // on exFAT. Directory read access pins these validated path components
        // against rename/substitution while pathname copy/removal proceeds.
        Handle h(CreateFileW(native(p).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | (deletable ? DELETE : 0),
                             FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!h.valid()) fail(winError("Cannot pin directory: " + p));
        info(h.h, p, true);
        const auto raw = h.h;
        handles.emplace(key, std::move(h));
        return raw;
    }
    void ancestors(const juce::String& p, bool includeLast, bool lastDeletable = false)
    {
        lock(p.substring(0, 3));
        for (int i = 3; i <= p.length(); ++i)
            if (i == p.length() || p[i] == '\\')
                if (i < p.length() || includeLast) lock(p.substring(0, i), lastDeletable && i == p.length());
    }
};
Handle regularFile(const juce::String& p, bool deletable = false)
{
    Handle h(CreateFileW(native(p).c_str(), GENERIC_READ | (deletable ? DELETE : 0), FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!h.valid()) fail(winError("Cannot open regular file: " + p));
    info(h.h, p, false);
    return h;
}
class HandleStream final : public juce::InputStream
{
public:
    HandleStream(HANDLE handle, uint64_t size) : h(handle), length(static_cast<juce::int64>(size))
    { setPosition(0); }
    juce::int64 getTotalLength() override { return length; }
    juce::int64 getPosition() override { return position; }
    bool isExhausted() override { return failed || position == length; }
    bool setPosition(juce::int64 p) override
    {
        LARGE_INTEGER n{}; n.QuadPart = p;
        if (p < 0 || p > length || !SetFilePointerEx(h, n, nullptr, FILE_BEGIN)) { failed = true; return false; }
        position = p; return true;
    }
    int read(void* dest, int wanted) override
    {
        if (failed || wanted <= 0) return 0;
        DWORD n = 0;
        if (!ReadFile(h, dest, static_cast<DWORD>(std::min<juce::int64>(wanted, length - position)), &n, nullptr))
        { failed = true; return 0; }
        position += n;
        if (n == 0 && position < length) failed = true;
        return static_cast<int>(n);
    }
    bool failed = false;
private:
    HANDLE h;
    juce::int64 length = 0, position = 0;
};
juce::String hashFile(HANDLE h, const juce::String& p, uint64_t limit = maxFileBytes)
{
    const auto n = fileSize(h, p, limit);
    HandleStream stream(h, n);
    const auto digest = juce::SHA256(stream).toHexString().toLowerCase();
    if (stream.failed || stream.getPosition() != static_cast<juce::int64>(n) || fileSize(h, p, limit) != n)
        fail("Incomplete hash read: " + p);
    return digest;
}
std::vector<char> readBytes(HANDLE h, const juce::String& p, uint64_t limit)
{
    const auto n = fileSize(h, p, limit);
    std::vector<char> bytes(static_cast<size_t>(n));
    HandleStream s(h, n);
    size_t done = 0;
    while (done < bytes.size())
    {
        const auto got = s.read(bytes.data() + done, static_cast<int>(std::min<size_t>(bytes.size() - done, 65536)));
        if (got <= 0) fail("Incomplete metadata read: " + p);
        done += static_cast<size_t>(got);
    }
    if (s.failed) fail("Failed metadata read: " + p);
    return bytes;
}
using StringMap = std::map<std::wstring, juce::String, OrdinalLess>;
StringMap parseStringObject(const std::vector<char>& bytes, size_t entryLimit)
{
    if (bytes.empty()) fail("Empty JSON object.");
    const auto text = juce::String::fromUTF8(bytes.data(), static_cast<int>(bytes.size()));
    if (static_cast<size_t>(text.getNumBytesAsUTF8()) != bytes.size()
        || std::memcmp(text.toRawUTF8(), bytes.data(), bytes.size()) != 0)
        fail("Metadata must contain exact valid UTF-8.");
    size_t pos = 0;
    auto whitespace = [&]
    {
        while (pos < bytes.size() && (bytes[pos] == ' ' || bytes[pos] == '\r' || bytes[pos] == '\n' || bytes[pos] == '\t')) ++pos;
    };
    auto token = [&]() -> juce::String
    {
        whitespace();
        const auto begin = pos;
        if (pos >= bytes.size() || bytes[pos++] != '"') fail("Expected a JSON string.");
        bool escaped = false, ended = false;
        for (; pos < bytes.size(); ++pos)
        {
            const auto c = static_cast<unsigned char>(bytes[pos]);
            if (c < 32) fail("Literal control character in JSON string.");
            if (escaped && !juce::String("\"\\/bfnrtu").containsChar(c)) fail("Invalid JSON escape.");
            if (!escaped && c == '"') { ++pos; ended = true; break; }
            if (!escaped && c == '\\') escaped = true; else escaped = false;
        }
        if (!ended) fail("Unterminated JSON string.");
        const auto raw = juce::String::fromUTF8(bytes.data() + begin, static_cast<int>(pos - begin));
        if (raw.containsIgnoreCase("\\u0000")) fail("NUL is not permitted in metadata strings.");
        juce::var parsed;
        auto cursor = raw.getCharPointer();
        if (juce::JSON::parseQuotedString(cursor, parsed).failed() || !parsed.isString() || !cursor.isEmpty())
            fail("Invalid JSON string.");
        return parsed.toString();
    };
    whitespace();
    if (pos >= bytes.size() || bytes[pos++] != '{') fail("Expected a JSON object.");
    whitespace();
    StringMap result;
    if (pos < bytes.size() && bytes[pos] == '}') ++pos;
    else for (;;)
    {
        const auto name = token(); whitespace();
        if (pos >= bytes.size() || bytes[pos++] != ':') fail("Expected a JSON colon.");
        const auto value = token();
        if (result.size() >= entryLimit || !result.emplace(wide(name), value).second)
            fail("Too many or duplicate case-insensitive JSON names.");
        whitespace();
        if (pos >= bytes.size()) fail("Unterminated JSON object.");
        if (bytes[pos++] == '}') break;
        if (bytes[pos - 1] != ',') fail("Expected a JSON comma.");
    }
    whitespace();
    if (pos != bytes.size()) fail("Trailing data after JSON object.");
    return result;
}
struct Entry
{
    juce::String name, hash;
    uint64_t size = 0;
    Handle source;
};
std::vector<Entry> parseManifest(const std::vector<char>& bytes)
{
    const auto object = parseStringObject(bytes, maxFiles);
    if (object.empty()) fail("Manifest has no payload files.");
    bool app = false;
    std::vector<Entry> entries;
    for (const auto& [key, value] : object)
    {
        const auto name = relativePath(juce::String(key.c_str()));
        if (!hex(value, 64)) fail("Invalid manifest SHA-256: " + name);
        if (equalPath(name, manifestName) || equalPath(name, receiptName) || equalPath(name, uninstallName))
            fail("Manifest collides with installation metadata: " + name);
        if (name == "YourRack.exe") app = true;
        for (int i = 0; i < name.length(); ++i)
            if (name[i] == '/' && object.find(wide(name.substring(0, i))) != object.end())
                fail("Manifest file/directory collision: " + name);
        entries.push_back({name, value.toLowerCase(), 0, {}});
    }
    if (!app) fail("Manifest must include the root YourRack.exe.");
    return entries;
}
void enumerate(const juce::String& root, const juce::String& relative,
               const std::function<void(const juce::String&, DWORD)>& visitor, size_t& count)
{
    WIN32_FIND_DATAW data{};
    FindHandle find;
    find.h = FindFirstFileW(native(join(root, relative.isEmpty() ? "*" : relative + "/*")).c_str(), &data);
    if (find.h == INVALID_HANDLE_VALUE)
    {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return;
        fail(winError("Cannot enumerate: " + join(root, relative)));
    }
    do
    {
        const juce::String name(data.cFileName);
        if (name == "." || name == "..") continue;
        if (++count > maxInventory) fail("Directory inventory exceeds the safety bound.");
        if (!componentValid(name)) fail("Ambiguous on-disk name: " + name);
        visitor(relative.isEmpty() ? name : relative + "/" + name, data.dwFileAttributes);
    } while (FindNextFileW(find.h, &data));
    if (GetLastError() != ERROR_NO_MORE_FILES) fail(winError("Directory enumeration failed."));
}
void inventorySource(const juce::String& root, const juce::String& relative, DirectoryLocks& locks,
                     const std::set<std::wstring, OrdinalLess>& expected, size_t& count,
                     std::set<std::wstring, OrdinalLess>& found)
{
    enumerate(root, relative, [&](const juce::String& name, DWORD attrs)
    {
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) fail("Reparse entry in payload: " + name);
        const auto p = join(root, name);
        if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        {
            locks.lock(p);
            inventorySource(root, name, locks, expected, count, found);
        }
        else
        {
            if (expected.find(wide(name)) == expected.end()) fail("Unlisted payload file: " + name);
            auto h = regularFile(p);
            if (!found.insert(wide(name)).second) fail("Duplicate payload path: " + name);
        }
    }, count);
}
Handle createNew(const juce::String& p)
{
    Handle h(CreateFileW(native(p).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!h.valid()) fail(winError("Cannot create new file: " + p));
    info(h.h, p, false);
    return h;
}
void writeAll(HANDLE h, const void* data, size_t size, const juce::String& p)
{
    size_t done = 0;
    while (done < size)
    {
        DWORD written = 0;
        const auto wanted = static_cast<DWORD>(std::min<size_t>(size - done, 65536));
        if (!WriteFile(h, static_cast<const char*>(data) + done, wanted, &written, nullptr) || !written)
            fail(winError("Cannot write: " + p));
        done += written;
    }
}
void flush(HANDLE h, const juce::String& p)
{ if (!FlushFileBuffers(h)) fail(winError("Cannot flush: " + p)); }
void writeNewBytes(const juce::String& p, const std::vector<char>& bytes)
{
    auto h = createNew(p);
    writeAll(h.h, bytes.data(), bytes.size(), p); flush(h.h, p);
    const auto expected = juce::SHA256(bytes.data(), bytes.size()).toHexString();
    if (fileSize(h.h, p) != bytes.size() || hashFile(h.h, p) != expected) fail("Metadata copy verification failed: " + p);
}
void copyNew(HANDLE source, uint64_t size, const juce::String& hash, const juce::String& p)
{
    auto dest = createNew(p);
    HandleStream input(source, size);
    std::array<char, 65536> b{};
    while (!input.isExhausted())
    {
        const auto n = input.read(b.data(), static_cast<int>(b.size()));
        if (n <= 0) break;
        writeAll(dest.h, b.data(), static_cast<size_t>(n), p);
    }
    if (input.failed || input.getPosition() != static_cast<juce::int64>(size)) fail("Source changed or copy read failed: " + p);
    flush(dest.h, p);
    if (fileSize(dest.h, p) != size || hashFile(dest.h, p) != hash) fail("Copy verification failed: " + p);
}
std::vector<char> utf8(const juce::String& text)
{
    const auto* p = text.toRawUTF8();
    return {p, p + text.getNumBytesAsUTF8()};
}
std::vector<char> receiptBytes(const UserInstallationInfo& i)
{
    auto* o = new juce::DynamicObject;
    o->setProperty("schema", "yourrack-user-install-v1"); o->setProperty("target", i.target);
    o->setProperty("version", i.version); o->setProperty("installId", i.installId);
    o->setProperty("manifestSha256", i.manifestSha256); o->setProperty("uninstallerSha256", i.uninstallerSha256);
    return utf8(juce::JSON::toString(juce::var(o), false));
}
struct Validated
{
    UserInstallationInfo info;
    DirectoryLocks directories;
    Handle receipt, manifest;
    std::vector<char> receiptData, manifestData;
    std::vector<Entry> entries;
};
Validated validate(const juce::String& target, const juce::String& expected, bool deleting)
{
    if (!hex(expected, 64)) fail("Expected manifest SHA-256 must contain exactly 64 hexadecimal digits.");
    Validated v;
    v.info.target = absolutePath(target);
    if (v.info.target.length() == 3) fail("A volume root cannot be an installation.");
    v.directories.ancestors(v.info.target, true, deleting);
    const auto rp = join(v.info.target, receiptName), mp = join(v.info.target, manifestName);
    v.receipt = regularFile(rp, deleting); v.manifest = regularFile(mp, deleting);
    v.receiptData = readBytes(v.receipt.h, rp, 65536);
    v.manifestData = readBytes(v.manifest.h, mp, maxFileBytes);
    if (juce::SHA256(v.manifestData.data(), v.manifestData.size()).toHexString() != expected.toLowerCase())
        fail("Installed manifest does not match the immutable expected SHA-256.");
    const auto properties = parseStringObject(v.receiptData, 6);
    auto value = [&](const wchar_t* key) -> juce::String
    {
        const auto it = properties.find(key);
        if (it == properties.end()) fail("Incomplete installation receipt.");
        return it->second;
    };
    if (properties.size() != 6 || value(L"schema") != "yourrack-user-install-v1"
        || !equalPath(value(L"target"), v.info.target)) fail("Installation receipt has the wrong schema or target.");
    v.info.version = value(L"version"); v.info.installId = value(L"installId");
    v.info.manifestSha256 = value(L"manifestSha256").toLowerCase();
    v.info.uninstallerSha256 = value(L"uninstallerSha256").toLowerCase();
    if (!versionValid(v.info.version) || !hex(v.info.installId, 32) || !hex(v.info.uninstallerSha256, 64)
        || v.info.manifestSha256 != expected.toLowerCase()) fail("Invalid installation receipt binding.");
    v.entries = parseManifest(v.manifestData);
    return v;
}
bool missing(const juce::String& p)
{
    if (GetFileAttributesW(native(p).c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const auto e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}
void requireDefaultDataStreams(HANDLE h, const juce::String& p)
{
    BY_HANDLE_FILE_INFORMATION current{};
    if (!GetFileInformationByHandle(h, &current)) fail(winError("Cannot inspect deletion streams: " + p));
    const bool directory = (current.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    info(h, p, directory);
    DWORD error = ERROR_SUCCESS;
    if (!detail::onlyDefaultDataStreams(h, native(p).c_str(), directory, error))
        fail(error ? winError("Cannot verify data streams; object preserved: " + p, error)
                   : "Additional data streams preserved: " + p);
}
void deleteOpened(Handle& h, const juce::String& p)
{
    requireDefaultDataStreams(h.h, p);
    FILE_DISPOSITION_INFO d{}; d.DeleteFile = TRUE;
    if (!SetFileInformationByHandle(h.h, FileDispositionInfo, &d, sizeof(d))) fail(winError("Cannot remove verified entry: " + p));
    h.reset();
}
void refuseRunningApplication(const juce::String& root)
{
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot.valid()) fail(winError("Cannot inspect running applications before uninstall."));
    PROCESSENTRY32W entry{}; entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.h, &entry)) fail(winError("Cannot enumerate running applications before uninstall."));
    const auto expected = join(root, "YourRack.exe");
    do
    {
        if (!equalPath(juce::String(entry.szExeFile), "YourRack.exe")) continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (!process.valid())
        {
            if (GetLastError() == ERROR_INVALID_PARAMETER) continue; // Exited after the snapshot.
            fail(winError("Cannot resolve a running YourRack.exe; no files were removed."));
        }
        std::vector<wchar_t> path(32768); DWORD length = static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(process.h, 0, path.data(), &length) || !length)
            fail(winError("Cannot resolve a running YourRack.exe; no files were removed."));
        if (equalPath(juce::String(path.data(), static_cast<int>(length)), expected))
            fail("This installation's YourRack.exe is running (PID "
                 + juce::String(static_cast<juce::int64>(entry.th32ProcessID)) + "); close it before uninstalling.");
    } while (Process32NextW(snapshot.h, &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) fail(winError("Incomplete application enumeration; no files were removed."));
}
void removeVerified(const juce::String& root, const juce::String& name, const juce::String& expected,
                    DirectoryLocks& locks, InstallationResult& result)
{
    const auto p = join(root, name);
    if (missing(p)) return;
    try
    {
        locks.ancestors(p, false);
        auto h = regularFile(p, true);
        if (hashFile(h.h, p) != expected) fail("Modified installed file: " + name);
        deleteOpened(h, p); ++result.removedFiles;
    }
    catch (const std::exception& e)
    { result.leftovers.addIfNotAlreadyThere(name); if (result.error.isEmpty()) result.error = juce::String::fromUTF8(e.what()); }
}
void remaining(const juce::String& root, const juce::String& relative, DirectoryLocks& locks,
               juce::StringArray& leftovers, size_t& count)
{
    enumerate(root, relative, [&](const juce::String& name, DWORD attrs)
    {
        if (equalPath(name, manifestName) || equalPath(name, receiptName)) return;
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            try { locks.lock(join(root, name)); remaining(root, name, locks, leftovers, count); }
            catch (...) { leftovers.addIfNotAlreadyThere(name); }
            // Empty unknown directories are still user content.
            leftovers.addIfNotAlreadyThere(name + "/");
        }
        else leftovers.addIfNotAlreadyThere(name);
    }, count);
}
#endif
}

#if JUCE_WINDOWS && defined(AURA_USER_INSTALLATION_PIN_TESTS)
// Only the opt-in native test executable links this entry point. Exercise the
// actual private pins without adding a maintenance command or production API.
void withUserInstallationDirectoryPinForTest(const juce::String& path, bool deletable,
                                             const std::function<void(HANDLE)>& observe)
{
    DirectoryLocks locks;
    const auto normalized = absolutePath(path);
    locks.ancestors(normalized, true, deletable);
    const auto handle = locks.lock(normalized, deletable);
    if (locks.lock(normalized, false) != handle) fail("Cached directory pin changed.");
    observe(handle);
}
#endif

juce::Result validateUserInstallation(const juce::String& target, const juce::String& expected,
                                      UserInstallationInfo& out, bool requireStopped)
{
    out = {};
    try
    {
#if JUCE_WINDOWS
        auto v = validate(target, expected, false);
        if (requireStopped) refuseRunningApplication(v.info.target);
        out = v.info;
        return juce::Result::ok();
#else
        juce::ignoreUnused(target, expected, requireStopped); return juce::Result::fail("Windows is required.");
#endif
    }
    catch (const std::exception& e) { return juce::Result::fail(juce::String::fromUTF8(e.what())); }
}

InstallationResult installUserApplication(const juce::String& payload, const juce::String& target,
                                          const juce::String& expected, const juce::String& version,
                                          const juce::String& uninstaller)
{
    InstallationResult r; r.operation = "install"; r.target = target;
    try
    {
#if JUCE_WINDOWS
        if (!hex(expected, 64) || !versionValid(version)) fail("Expected a 64-hex manifest SHA-256 and version vDigits.");
        const auto source = existingSourcePath(payload), destination = absolutePath(target), auxiliary = existingSourcePath(uninstaller);
        r.target = destination;
        if (destination.length() == 3 || within(source, destination) || within(destination, source)
            || within(auxiliary, destination)) fail("Source and installation destination must not nest or alias.");
        DirectoryLocks locks;
        locks.ancestors(source, true); locks.ancestors(destination, false); locks.ancestors(auxiliary, false);
        if (!missing(destination)) fail("Installation target must not already exist.");
        const auto mp = join(source, manifestName);
        auto manifest = regularFile(mp);
        const auto bytes = readBytes(manifest.h, mp, maxFileBytes);
        if (juce::SHA256(bytes.data(), bytes.size()).toHexString() != expected.toLowerCase())
            fail("Payload manifest does not match the immutable expected SHA-256.");
        auto entries = parseManifest(bytes);
        std::set<std::wstring, OrdinalLess> expectedNames{wide(manifestName)}, found;
        for (const auto& e : entries) expectedNames.insert(wide(e.name));
        size_t count = 0;
        inventorySource(source, {}, locks, expectedNames, count, found);
        if (found != expectedNames) fail("Payload inventory does not exactly match the manifest.");
        uint64_t total = bytes.size();
        for (auto& e : entries)
        {
            const auto p = join(source, e.name);
            e.source = regularFile(p); e.size = fileSize(e.source.h, p);
            if (e.size > maxTotalBytes - total) fail("Payload exceeds one GiB.");
            total += e.size;
            if (hashFile(e.source.h, p) != e.hash) fail("Payload hash mismatch: " + e.name);
        }
        auto uninstallSource = regularFile(auxiliary);
        const auto uninstallSize = fileSize(uninstallSource.h, auxiliary);
        if (uninstallSize > maxTotalBytes - total) fail("Payload and uninstaller exceed one GiB.");
        const auto uninstallHash = hashFile(uninstallSource.h, auxiliary);
        UserInstallationInfo binding{destination, version, juce::Uuid().toString().removeCharacters("-"), expected.toLowerCase(), uninstallHash};
        if (!CreateDirectoryW(native(destination).c_str(), nullptr)) fail(winError("Cannot create fresh target: " + destination));
        r.partial = true;
        locks.lock(destination);
        writeNewBytes(join(destination, receiptName), receiptBytes(binding));
        writeNewBytes(join(destination, manifestName), bytes);
        std::set<std::wstring, OrdinalLess> createdDirs{wide(destination)};
        for (const auto& e : entries)
        {
            for (int i = 0; i < e.name.length(); ++i)
                if (e.name[i] == '/')
                {
                    const auto d = join(destination, e.name.substring(0, i));
                    if (createdDirs.insert(wide(d)).second)
                    {
                        if (!CreateDirectoryW(native(d).c_str(), nullptr)) fail(winError("Cannot create owned subdirectory: " + d));
                        locks.lock(d);
                    }
                }
            copyNew(e.source.h, e.size, e.hash, join(destination, e.name)); ++r.installedFiles;
        }
        copyNew(uninstallSource.h, uninstallSize, uninstallHash, join(destination, uninstallName));
        ++r.installedFiles; r.success = true; r.partial = false;
#else
        juce::ignoreUnused(payload, expected, version, uninstaller); fail("Windows is required.");
#endif
    }
    catch (const std::exception& e) { r.error = juce::String::fromUTF8(e.what()); }
    return r;
}

InstallationResult uninstallUserApplication(const juce::String& target, const juce::String& expected)
{
    InstallationResult r; r.operation = "uninstall"; r.target = target;
    try
    {
#if JUCE_WINDOWS
        auto v = validate(target, expected, true); r.target = v.info.target;
        refuseRunningApplication(v.info.target);
        r.partial = true;
        // Check critical retry metadata before removing any application files
        // or its uninstaller. The final deletion guard checks them again.
        const auto rootHandle = v.directories.handles.find(wide(v.info.target));
        if (rootHandle == v.directories.handles.end()) fail("Lost installation root handle.");
        requireDefaultDataStreams(rootHandle->second.h, v.info.target);
        requireDefaultDataStreams(v.receipt.h, join(v.info.target, receiptName));
        requireDefaultDataStreams(v.manifest.h, join(v.info.target, manifestName));
        std::set<std::wstring, OrdinalLess> directories;
        for (const auto& e : v.entries)
        {
            removeVerified(v.info.target, e.name, e.hash, v.directories, r);
            for (int i = 0; i < e.name.length(); ++i)
                if (e.name[i] == '/') directories.insert(wide(join(v.info.target, e.name.substring(0, i))));
        }
        // Only manifest-derived directories are owned. Delete empty ones from
        // deepest to shallowest; never recurse through an on-disk directory.
        std::vector<juce::String> ordered;
        for (const auto& d : directories) ordered.emplace_back(d.c_str());
        std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.length() > b.length(); });
        for (const auto& d : ordered)
        {
            if (missing(d)) continue;
            // Ancestor pins acquired for file removal must be released before
            // a separate DELETE handle can be opened for this exact directory.
            v.directories.handles.erase(wide(d));
            try
            {
                v.directories.ancestors(d, false);
                auto h = Handle(CreateFileW(native(d).c_str(), FILE_READ_ATTRIBUTES | DELETE, FILE_SHARE_READ,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
                if (!h.valid()) continue;
                info(h.h, d, true); deleteOpened(h, d);
            }
            catch (...) {} // Nonempty/locked/changed directories are inventoried below.
        }
        r.leftovers.clear();
        size_t count = 0;
        remaining(v.info.target, {}, v.directories, r.leftovers, count);
        // Retain a working uninstaller while user content or locked files
        // remain. Its own hash is checked immediately before final removal.
        r.leftovers.removeString(uninstallName);
        if (!r.leftovers.isEmpty())
        {
            r.partial = true;
            if (r.error.isEmpty()) r.error = "Modified, unknown, or locked content was preserved; receipt and manifest remain.";
            return r;
        }
        removeVerified(v.info.target, uninstallName, v.info.uninstallerSha256, v.directories, r);
        r.leftovers.clear(); count = 0;
        remaining(v.info.target, {}, v.directories, r.leftovers, count);
        if (!r.leftovers.isEmpty())
        {
            if (r.error.isEmpty()) r.error = "The modified or locked uninstaller was preserved.";
            return r;
        }
        auto root = v.directories.handles.find(wide(v.info.target));
        try
        {
            deleteOpened(v.manifest, join(v.info.target, manifestName));
            deleteOpened(v.receipt, join(v.info.target, receiptName));
            if (root == v.directories.handles.end()) fail("Lost installation root handle.");
            deleteOpened(root->second, v.info.target);
        }
        catch (...)
        {
            // If content appeared after the inventory, restore exact metadata
            // with CREATE_NEW, without replacing anything the user created.
            if (missing(join(v.info.target, receiptName))) writeNewBytes(join(v.info.target, receiptName), v.receiptData);
            if (missing(join(v.info.target, manifestName))) writeNewBytes(join(v.info.target, manifestName), v.manifestData);
            r.leftovers.add("."); r.partial = true;
            fail("Installation directory could not be removed; ownership metadata was retained/restored.");
        }
        r.error.clear(); r.success = true; r.partial = false;
#else
        juce::ignoreUnused(expected); fail("Windows is required.");
#endif
    }
    catch (const std::exception& e)
    {
        r.error = juce::String::fromUTF8(e.what());
        r.partial = r.partial || r.removedFiles > 0;
    }
    return r;
}
}
