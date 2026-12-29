#include "LoginStartup.h"
#include <string>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace aura {
namespace {
constexpr const char* runKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
#if JUCE_WINDOWS
constexpr auto valueName = L"AURA.LoginTray.v1";
struct Key {
    HKEY value = nullptr;
    ~Key() { if (value) RegCloseKey(value); }
};
juce::Result failure(const juce::String& text, LSTATUS code) {
    return juce::Result::fail(text + " (Win32 " + juce::String(static_cast<int>(code)) + ")");
}
#endif
}
juce::String LoginStartup::commandFor(const juce::File& executable, Mode mode) {
    if (mode != Mode::standby && mode != Mode::connect) return {};
    const auto path = executable.getFullPathName();
    const auto filename = executable.getFileName();
    const bool knownName = filename.equalsIgnoreCase("YourRack.exe") || filename.equalsIgnoreCase("AURA Rack.exe");
    if (!juce::File::isAbsolutePath(path) || path.containsChar('"') || !knownName) return {};
    const auto command = "\"" + path + "\" " + (mode == Mode::connect ? connectArgument : argument);
    return std::wstring(command.toWideCharPointer()).size() <= 260 ? command : juce::String();
}
LoginStartup::Snapshot LoginStartup::inspect() {
    return inspectAt(runKey, juce::File::getSpecialLocation(juce::File::currentExecutableFile));
}
juce::Result LoginStartup::setRegistered(bool enabled, const Snapshot& displayed, Mode mode) {
    return setAt(runKey, juce::File::getSpecialLocation(juce::File::currentExecutableFile), enabled, displayed, mode);
}
LoginStartup::Snapshot LoginStartup::inspectAt(const juce::String& keyPath, const juce::File& executable) {
    Snapshot result;
#if JUCE_WINDOWS
    Key key;
    const auto opened = RegOpenKeyExW(HKEY_CURRENT_USER, keyPath.toWideCharPointer(), 0, KEY_QUERY_VALUE, &key.value);
    if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) { result.state = State::absent; return result; }
    if (opened != ERROR_SUCCESS) { result.detail = failure(u("无法读取登录项"), opened).getErrorMessage(); return result; }
    DWORD bytes = 0;
    auto code = RegQueryValueExW(key.value, valueName, nullptr, &result.type, nullptr, &bytes);
    if (code == ERROR_FILE_NOT_FOUND) { result.state = State::absent; return result; }
    if (code != ERROR_SUCCESS || bytes > 65536) { result.detail = u("登录项无法读取或内容过大，已保留原设置。"); return result; }
    result.exists = true; result.bytes.setSize(bytes, true);
    code = RegQueryValueExW(key.value, valueName, nullptr, &result.type, static_cast<BYTE*>(result.bytes.getData()), &bytes);
    if (code != ERROR_SUCCESS) { result.detail = failure(u("读取时登录项已变化，请重新打开菜单"), code).getErrorMessage(); return result; }
    result.bytes.setSize(bytes);
    result.state = State::conflict; result.detail = u("同名登录项不是 YourRack 待机设置，已保留原内容。请在 Windows 启动应用中核对。");
    if (result.type != REG_SZ || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) || bytes > 261 * sizeof(wchar_t)) return result;
    const auto* text = static_cast<const wchar_t*>(result.bytes.getData());
    const auto length = bytes / sizeof(wchar_t);
    if (text[length - 1] != 0 || std::find(text, text + length - 1, wchar_t(0)) != text + length - 1) return result;
    const juce::String command(text);
    int count = 0; auto** args = CommandLineToArgvW(text, &count);
    if (!args) return result;
    juce::String path, option;
    if (count == 2) { path = args[0]; option = args[1]; }
    LocalFree(args);
    if ((option != argument && option != connectArgument) || !juce::File::isAbsolutePath(path)) return result;
    result.mode = option == connectArgument ? Mode::connect : Mode::standby;
    const juce::File target(path);
    if (commandFor(target, result.mode) != command) return result;
    result.state = target == executable ? State::registered : State::otherVersion;
    result.detail.clear();
#else
    juce::ignoreUnused(keyPath, executable); result.detail = "Windows login registration is unavailable on this platform.";
#endif
    return result;
}
juce::Result LoginStartup::setAt(const juce::String& keyPath, const juce::File& executable, bool enabled, const Snapshot& displayed, Mode mode) {
#if JUCE_WINDOWS
    if (displayed.state == State::unavailable || displayed.state == State::conflict)
        return juce::Result::fail(u("登录项状态尚未确认，请重新打开托盘菜单；原内容保持。"));
    const auto current = inspectAt(keyPath, executable);
    if (current.state == State::unavailable || current.state == State::conflict) return juce::Result::fail(current.detail);
    if (current.exists != displayed.exists || current.type != displayed.type || current.bytes != displayed.bytes)
        return juce::Result::fail(u("登录项已变化，请重新打开托盘菜单；原内容保持。"));
    const auto command = commandFor(executable, mode);
    if (enabled && (command.isEmpty() || !executable.existsAsFile())) return juce::Result::fail(u("请先把 YourRack 放到固定目录再登记；路径过长时请换到较短的目录。"));
    if ((enabled && current.state == State::registered && current.mode == mode) || (!enabled && current.state == State::absent)) return juce::Result::ok();
    Key key; DWORD disposition = 0;
    const auto opened = enabled ? RegCreateKeyExW(HKEY_CURRENT_USER,keyPath.toWideCharPointer(),0,nullptr,0,KEY_QUERY_VALUE|KEY_SET_VALUE,nullptr,&key.value,&disposition)
        : RegOpenKeyExW(HKEY_CURRENT_USER,keyPath.toWideCharPointer(),0,KEY_QUERY_VALUE|KEY_SET_VALUE,&key.value);
    if (opened != ERROR_SUCCESS) return failure(u("无法更新登录项"), opened);
    // Re-read after opening for write; never adopt a stale menu item.
    const auto fresh = inspectAt(keyPath, executable);
    if (fresh.state == State::unavailable || fresh.state == State::conflict)
        return juce::Result::fail(u("写入前未能核对登录项，原内容保持。请重新打开菜单。"));
    if (fresh.exists != current.exists || fresh.type != current.type || fresh.bytes != current.bytes)
        return juce::Result::fail(u("写入前登录项已变化，已保留现有内容。请重新打开菜单。"));
    const std::wstring wide(command.toWideCharPointer());
    const auto code = enabled ? RegSetValueExW(key.value,valueName,0,REG_SZ,reinterpret_cast<const BYTE*>(wide.c_str()),DWORD((wide.size()+1)*sizeof(wchar_t)))
        : RegDeleteValueW(key.value,valueName);
    if (code != ERROR_SUCCESS) return failure(u("无法更新登录项"), code);
    const auto verified = inspectAt(keyPath, executable);
    if (verified.state != (enabled ? State::registered : State::absent) || (enabled && verified.mode != mode)) return juce::Result::fail(u("未能确认登录项是否更新，请在 Windows 启动应用中核对。"));
    return juce::Result::ok();
#else
    juce::ignoreUnused(keyPath,executable,enabled,displayed,mode); return juce::Result::fail("Windows login registration is unavailable.");
#endif
}
}
