#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <juce_core/juce_core.h>

namespace aura
{
inline juce::Result selectPlaybackDataFolder(const juce::String& path, juce::File& selected)
{
    const auto drive = path.isEmpty() ? juce::juce_wchar{} : path[0];
    if (path.length() < 3 || !((drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z'))
        || path[1] != ':' || (path[2] != '\\' && path[2] != '/'))
        return juce::Result::fail(juce::String::fromUTF8("请输入本地磁盘上已有文件夹的完整路径。"));
    const auto rootPath = path.substring(0, 2) + "\\";
    const auto kind = GetDriveTypeW(rootPath.toWideCharPointer());
    const juce::File folder(path);
    if ((kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE) || folder.isRoot() || !folder.isDirectory())
        return juce::Result::fail(juce::String::fromUTF8("请选择本地磁盘上已存在的播放数据文件夹。"));

    for (auto parent = folder; !parent.isRoot(); parent = parent.getParentDirectory())
    {
        const auto attrs = GetFileAttributesW(parent.getFullPathName().toWideCharPointer());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            return juce::Result::fail(juce::String::fromUTF8("无法确认该目录的实际位置。请直接选择目标磁盘上的文件夹。"));
    }
    constexpr struct { const char* name; bool directory; } entries[]{
        {"Routes",true}, {"Sessions",true}, {"Measurements",true}, {"control-settings.json",false}};
    for (const auto& entry : entries)
    {
        const auto child = folder.getChildFile(entry.name);
        const auto attrs = GetFileAttributesW(child.getFullPathName().toWideCharPointer());
        if (attrs == INVALID_FILE_ATTRIBUTES)
        {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) continue;
            return juce::Result::fail(juce::String::fromUTF8("无法读取所选文件夹。请检查访问权限。"));
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) != entry.directory)
            return juce::Result::fail(juce::String::fromUTF8("所选文件夹有冲突的文件或链接。请另选播放数据文件夹。"));
    }
    selected = folder;
    return juce::Result::ok();
}

inline juce::File playbackRoutes(const juce::File& userRoutes, const juce::File& selectedData, bool managesDefaultOutput)
{
    return selectedData == juce::File() || managesDefaultOutput ? userRoutes : selectedData.getChildFile("Routes");
}

inline juce::File playbackStartupPreferences(const juce::File& preferred, const juce::File& original)
{
    return preferred == original || preferred.exists() ? preferred : original;
}
}
