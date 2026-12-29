#pragma once
#include <juce_core/juce_core.h>
#include <windows.h>
#include <array>
#include <vector>

namespace aura::transport
{
// Control/main-thread only. Optional diagnostics must not relocate route,
// lease or stopped-session authority, nor silently fall back after an explicit
// destination fails. Hold ordinary local ancestry through post-join export.
class DiagnosticDirectory
{
public:
    DiagnosticDirectory() = default;
    DiagnosticDirectory(const DiagnosticDirectory&) = delete;
    DiagnosticDirectory& operator=(const DiagnosticDirectory&) = delete;
    ~DiagnosticDirectory() { release(); }

    void select(const juce::File& legacy)
    { select(legacy, juce::SystemStats::getEnvironmentVariable("AURA_DIAGNOSTICS_DIRECTORY", {})); }

    void select(const juce::File& legacy, const juce::String& option) noexcept
    {
        try { selectImpl(legacy, option); }
        catch (...) { release(); selected = {}; explicitDirectory = option.isNotEmpty(); errorCode = ERROR_NOT_ENOUGH_MEMORY; }
    }
private:
    void selectImpl(const juce::File& legacy, const juce::String& option)
    {
        release(); selected = {}; errorCode = ERROR_SUCCESS; explicitDirectory = option.isNotEmpty();
        if (!explicitDirectory) { selected = legacy; return; }
        const auto path = option.replaceCharacter('/', '\\');
        if (path.length() < 4 || path.length() > 32700
            || !((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'))
            || path[1] != ':' || path[2] != '\\' || path.substring(2).containsChar(':'))
        { errorCode = ERROR_INVALID_NAME; return; }
        for (const auto ch : path) if (ch < 32) { errorCode = ERROR_INVALID_NAME; return; }
        const juce::File candidate(path);
        if (!candidate.getFullPathName().equalsIgnoreCase(path.trimCharactersAtEnd("\\")))
        { errorCode = ERROR_INVALID_NAME; return; }
        std::vector<juce::File> ancestry;
        auto current = candidate;
        while (current.getParentDirectory() != current)
        {
            if (ancestry.size() >= 64) { errorCode = ERROR_FILENAME_EXCED_RANGE; return; }
            ancestry.push_back(current); current = current.getParentDirectory();
        }
        ancestry.push_back(current);
        pins.reserve(ancestry.size());
        for (auto i = ancestry.rbegin(); i != ancestry.rend(); ++i)
        {
            // JUCE's last ancestor is F:, a drive-relative alias unless the
            // slash is restored. Attribute-only opens do not enforce rename
            // sharing on exFAT; directory read access establishes that barrier.
            const auto name = i->getFullPathName();
            const auto absolute = name.length() == 2 && name[1] == ':' ? name + "\\" : name;
            const auto handle = CreateFileW(absolute.toWideCharPointer(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE) { errorCode = GetLastError(); release(); return; }
            pins.push_back(handle);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(handle, &info)) { errorCode = GetLastError(); release(); return; }
            if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            { errorCode = ERROR_ACCESS_DENIED; release(); return; }
            std::array<wchar_t, 32768> physical{};
            const auto size = GetFinalPathNameByHandleW(handle, physical.data(), DWORD(physical.size()), VOLUME_NAME_DOS);
            if (!size || size >= physical.size()) { errorCode = size ? ERROR_FILENAME_EXCED_RANGE : GetLastError(); release(); return; }
            if (!juce::String(physical.data()).trimCharactersAtEnd("\\").equalsIgnoreCase(
                ("\\\\?\\" + absolute).trimCharactersAtEnd("\\")))
            { errorCode = ERROR_INVALID_NAME; release(); return; }
        }
        selected = candidate;
    }
public:
    const juce::File& directory() const noexcept { return selected; }
    DWORD error() const noexcept { return errorCode; }
    bool isExplicit() const noexcept { return explicitDirectory; }
    static juce::File recordDirectory(const juce::var& status, const juce::File& legacy)
    {
        if (!status.hasProperty("diagnosticsDirectoryExplicit")) return legacy;
        if (!status["diagnosticsDirectoryExplicit"].isBool()) return {};
        if (!bool(status["diagnosticsDirectoryExplicit"])) return legacy;
        const auto& error = status["diagnosticsDirectoryError"];
        if (!(error.isInt() || error.isInt64()) || juce::int64(error) != 0
            || !status["diagnosticsDirectory"].isString()) return {};
        const auto path = status["diagnosticsDirectory"].toString();
        return path.isNotEmpty() && juce::File::isAbsolutePath(path) ? juce::File(path) : juce::File{};
    }
private:
    void release() noexcept { for (auto handle : pins) CloseHandle(handle); pins.clear(); }
    std::vector<HANDLE> pins;
    juce::File selected;
    DWORD errorCode = ERROR_SUCCESS;
    bool explicitDirectory = false;
};
}
