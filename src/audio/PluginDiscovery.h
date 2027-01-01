#pragma once
#include <juce_core/juce_core.h>
#include "PluginCapabilities.h"
#include <algorithm>
#include <atomic>
#include <set>
#include <vector>

namespace aura
{
struct PluginLocation
{
    juce::String format, scope;
    juce::File directory;
};
// Windows adapter only; discovery and plugin identity remain platform independent.
// Explicit bases also let callers inspect locations without modifying the environment.
inline std::vector<PluginLocation> windowsPluginLocations(const juce::String& localData,
    const juce::String& roamingData, const juce::String& commonFiles, const juce::String& application,
    const juce::String& clapPath, const juce::String& lv2Path)
{
    std::vector<PluginLocation> locations;
    auto absolute = [](const juce::String& path)
    {
        return (path.length() > 2 && juce::CharacterFunctions::isLetter(path[0]) && path[1] == ':'
                && (path[2] == '\\' || path[2] == '/')) || path.startsWith("\\\\");
    };
    auto add = [&](const juce::String& format, const juce::String& scope, juce::String path)
    {
        path = path.trim().unquoted();
        if (!pluginFormatEnabled(format)) return;
        if (!absolute(path)) return; // Never turn empty/relative env entries into a cwd scan.
        const juce::File directory(path);
        for (const auto& existing : locations)
            if (existing.format == format && existing.directory.getFullPathName().equalsIgnoreCase(directory.getFullPathName())) return;
        locations.push_back({format, scope, directory});
    };
    auto child = [&](const juce::String& format, const juce::String& scope, const juce::String& base, const char* suffix)
    { if (absolute(base)) add(format, scope, juce::File(base).getChildFile(suffix).getFullPathName()); };
    child("VST3", "user", localData, "Programs/Common/VST3");
    child("VST3", "system", commonFiles, "VST3");
    child("VST3", "application", application, "VST3");
    child("CLAP", "user", localData, "Programs/Common/CLAP");
    child("CLAP", "system", commonFiles, "CLAP");
    child("LV2", "user", roamingData, "LV2");
    child("LV2", "system", commonFiles, "LV2");
    auto extra = [&](const juce::String& format, const juce::String& value, const char* scope)
    {
        const auto entries = juce::StringArray::fromTokens(value, ";", "\"");
        for (const auto& path : entries) add(format, scope, path);
    };
    extra("CLAP", clapPath, "CLAP_PATH"); extra("LV2", lv2Path, "LV2_PATH");
    return locations;
}
inline std::vector<PluginLocation> installedPluginLocations()
{
    return windowsPluginLocations(
        juce::SystemStats::getEnvironmentVariable("LOCALAPPDATA", {}),
        juce::SystemStats::getEnvironmentVariable("APPDATA", {}),
        juce::SystemStats::getEnvironmentVariable("COMMONPROGRAMFILES", {}),
        juce::File::getSpecialLocation(juce::File::currentExecutableFile).getParentDirectory().getFullPathName(),
        juce::SystemStats::getEnvironmentVariable("CLAP_PATH", {}),
        juce::SystemStats::getEnvironmentVariable("LV2_PATH", {}));
}

// File names only. Keep the explicit folder importer's 64-provider limit
// independent from browsing, which will only ever import one chosen file.
inline constexpr int pluginBrowserLimit = 2048;
inline juce::var discoverPluginFolder(const juce::File& root, const std::atomic<bool>* cancelBrowse = nullptr)
{
    juce::Array<juce::var> paths;
    juce::String error, warning;
    int visited = 0, skippedLinks = 0, skippedDepth = 0;
    struct Folder { juce::File file; int depth; };
    std::vector<Folder> pending;
    if (root.isSymbolicLink()) error = juce::String::fromUTF8("这是链接 / 联接目录，请选择实际位置的文件夹。");
    else if (!root.isDirectory()) error = juce::String::fromUTF8("文件夹不存在或无法访问，请选择实际安装位置。");
    else if (root.hasFileExtension("vst3;lv2")) error = juce::String::fromUTF8("这是插件包，请用「选择插件文件 / 插件包」导入，或选择它的上一级文件夹。");
    else pending.push_back({ root, 0 });
    while (!pending.empty() && warning.isEmpty())
    {
        const auto folder = pending.back(); pending.pop_back();
        for (const auto& entry : juce::RangedDirectoryIterator(folder.file, false, "*",
                 juce::File::findFilesAndDirectories, juce::File::FollowSymlinks::no))
        {
            if (cancelBrowse && cancelBrowse->load(std::memory_order_relaxed)) return {};
            if (++visited > 20000) { warning = juce::String::fromUTF8("已达到 20000 个目录项目上限；用「查找其他文件夹」选择较小的子文件夹继续导入。"); break; }
            const auto file = entry.getFile();
            if (file.isSymbolicLink()) { ++skippedLinks; continue; }
            const bool directory = entry.isDirectory();
            const bool bundle = directory && file.hasFileExtension("vst3;lv2");
            const auto format = file.hasFileExtension("vst3") ? "VST3" : file.hasFileExtension("lv2") ? "LV2" : "CLAP";
            const bool candidate = (bundle || (!directory && file.hasFileExtension("vst3;clap;lv2"))) && pluginFormatEnabled(format);
            if (candidate)
            {
                if (paths.size() >= (cancelBrowse ? pluginBrowserLimit : 64))
                {
                    warning = juce::String::fromUTF8(cancelBrowse ? "已达到本机插件文件显示上限"
                        : "已达到 64 个候选插件上限；用「查找其他文件夹」选择较小的子文件夹导入剩余插件。");
                    break;
                }
                paths.add(file.getFullPathName()); // Never descend into a plugin bundle.
            }
            else if (directory && !bundle)
            {
                if (folder.depth >= 16) ++skippedDepth;
                else pending.push_back({ file, folder.depth + 1 });
            }
        }
    }
    if (skippedDepth > 0) warning += juce::String::fromUTF8(" 已跳过超过 16 层的子文件夹，请直接选择其实际位置。");
    if (paths.isEmpty() && error.isEmpty())
        error = pluginFormatEnabled("VST3") && pluginFormatEnabled("CLAP") && pluginFormatEnabled("LV2")
            ? juce::String::fromUTF8("没有找到 VST3、CLAP 或 LV2 插件。请确认安装位置；已跳过的链接需选择实际文件夹。")
            : juce::String::fromUTF8("没有找到当前构建支持的插件。请确认安装位置；已跳过的链接需选择实际文件夹。");
    auto* result = new juce::DynamicObject();
    result->setProperty("root", root.getFullPathName());
    result->setProperty("paths", juce::var(paths));
    result->setProperty("visitedEntries", visited);
    result->setProperty("skippedLinks", skippedLinks);
    result->setProperty("skippedDepth", skippedDepth);
    result->setProperty("warning", warning.trim());
    result->setProperty("error", error);
    return juce::var(result);
}

struct LocalPluginFiles
{
    std::vector<juce::File> files;
    bool limited = false;
};

// Only local standard locations take part in the name search. The explicit
// folder chooser still supports custom paths. Do not follow redirected
// ancestors, descend into bundles or ask a provider for its description.
inline bool localPluginPath(juce::File path)
{
    if (path.getFullPathName().startsWith("\\\\") || !path.isOnHardDisk()) return false;
    // Check ancestors before querying any item behind a junction.
    std::vector<juce::File> chain;
    for (;;)
    {
        chain.push_back(path);
        const auto parent = path.getParentDirectory();
        if (parent == path) break;
        path = parent;
    }
    return std::none_of(chain.rbegin(), chain.rend(), [](const auto& item) { return item.isSymbolicLink(); });
}

inline LocalPluginFiles listLocalPluginFiles(const std::vector<PluginLocation>& locations,
                                           const std::atomic<bool>& cancelled)
{
    LocalPluginFiles result;
    std::set<juce::String> seen;
    for (const auto& location : locations)
    {
        if (cancelled.load(std::memory_order_relaxed)) return {};
        if (location.scope != "user" && location.scope != "system" && location.scope != "application") continue;
        if (!localPluginPath(location.directory)) continue;
        const auto discovery = discoverPluginFolder(location.directory, &cancelled);
        result.limited |= discovery["warning"].toString().isNotEmpty();
        if (const auto* paths = discovery["paths"].getArray())
            for (const auto& path : *paths)
            {
                if (cancelled.load(std::memory_order_relaxed)) return {};
                if (result.files.size() >= pluginBrowserLimit) { result.limited = true; break; }
                if (seen.insert(path.toString().toLowerCase()).second) result.files.emplace_back(path.toString());
            }
        if (result.limited && result.files.size() >= pluginBrowserLimit) break;
    }
    std::sort(result.files.begin(), result.files.end(), [](const auto& a, const auto& b)
    {
        const auto byName = a.getFileName().compareNatural(b.getFileName());
        return byName != 0 ? byName < 0 : a.getFullPathName() < b.getFullPathName();
    });
    return result;
}
}
