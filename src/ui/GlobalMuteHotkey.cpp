#include "GlobalMuteHotkey.h"
#include <juce_events/juce_events.h>
#include <utility>

#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#endif

namespace aura
{
namespace
{
bool onMessageThread() noexcept
{
    const auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    return manager != nullptr && manager->isThisTheMessageThread();
}
}

#if JUCE_WINDOWS
struct GlobalMuteHotkey::Native
{
    static constexpr int hotkeyId = 0x594d; // Application range: 0x0000..0xbfff.
    static constexpr UINT key = 'M';

    HINSTANCE instance = nullptr;
    ATOM classAtom = 0;
    std::wstring className;
    HWND window = nullptr;
    UINT modifiers = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
    bool registered = false;
    std::function<void()> callback;

    ~Native() { close(); }

    bool open(std::function<void()> action, Chord chord, DWORD& error)
    {
        const auto failed = [&error] { error = GetLastError(); return false; };
        modifiers = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT
            | (chord == Chord::controlAltShiftM ? MOD_SHIFT : 0u);
        callback = std::move(action);
        instance = GetModuleHandleW(nullptr);
        if (instance == nullptr) return failed();
        className = ("YourRack.GlobalMute." + juce::Uuid().toString()).toWideCharPointer();
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance;
        wc.lpfnWndProc = windowProcedure;
        wc.lpszClassName = className.c_str();
        classAtom = RegisterClassExW(&wc);
        if (classAtom == 0) return failed();
        window = CreateWindowExW(0, className.c_str(), L"YourRack Global Mute", 0,
                                 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
        if (window == nullptr) return failed();
        if (!RegisterHotKey(window, hotkeyId, modifiers, key)) return failed();
        registered = true;
        error = ERROR_SUCCESS;
        return true;
    }

    DWORD close() noexcept
    {
        // Detach before any native call can re-enter the window procedure. A
        // failed unregister/destroy still cannot call a dead callback owner.
        const bool wasRegistered = std::exchange(registered, false);
        callback = {};
        const auto oldWindow = std::exchange(window, nullptr);
        const auto oldAtom = std::exchange(classAtom, ATOM{});
        DWORD firstError = ERROR_SUCCESS;
        const auto rememberFailure = [&firstError](BOOL success)
        {
            if (!success && firstError == ERROR_SUCCESS) firstError = GetLastError();
        };
        if (oldWindow != nullptr)
        {
            SetLastError(ERROR_SUCCESS);
            if (SetWindowLongPtrW(oldWindow, GWLP_USERDATA, 0) == 0)
                firstError = GetLastError();
            if (wasRegistered) rememberFailure(UnregisterHotKey(oldWindow, hotkeyId));
            // Remove old notifications before a later enable can receive a
            // recycled HWND. Only this window's WM_HOTKEY queue is touched.
            MSG stale{};
            while (PeekMessageW(&stale, oldWindow, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {}
            rememberFailure(DestroyWindow(oldWindow));
        }
        if (oldAtom != 0) rememberFailure(UnregisterClassW(className.c_str(), instance));
        return firstError;
    }

    static LRESULT CALLBACK windowProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        if (message == WM_NCCREATE)
        {
            const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetLastError(ERROR_SUCCESS);
            if (SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                 reinterpret_cast<LONG_PTR>(creation->lpCreateParams)) == 0
                && GetLastError() != ERROR_SUCCESS) return FALSE;
        }
        auto* self = reinterpret_cast<Native*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_HOTKEY)
        {
            if (self != nullptr && self->registered && self->window == hwnd
                && wParam == hotkeyId && LOWORD(lParam) == (self->modifiers & ~MOD_NOREPEAT)
                && HIWORD(lParam) == key)
            {
                // A callback can synchronously destroy this Native. Do not read
                // self again, including when destroying the local callable.
                try
                {
                    const auto action = self->callback;
                    if (action) action();
                }
                catch (...) { jassertfalse; } // Never unwind across the Win32 ABI.
            }
            return 0;
        }
        if (message == WM_NCDESTROY)
        {
            if (self != nullptr)
            {
                // Also fail closed if the native window is destroyed outside
                // normal disable. No callback can survive its target window.
                self->registered = false;
                self->callback = {};
                self->window = nullptr;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
};
#else
struct GlobalMuteHotkey::Native {};
#endif

GlobalMuteHotkey::GlobalMuteHotkey() = default;

GlobalMuteHotkey::~GlobalMuteHotkey()
{
    jassert(onMessageThread());
    // Native destruction always detaches its window pointer before cleanup.
    native.reset();
}

bool GlobalMuteHotkey::enable(std::function<void()> callback, Chord chord)
{
    if (!onMessageThread()) { jassertfalse; error = 1444; return false; } // ERROR_INVALID_THREAD_ID
    if (!callback) { error = 87; return false; } // ERROR_INVALID_PARAMETER
    if (chord != Chord::controlAltM && chord != Chord::controlAltShiftM)
    { error = 87; return false; } // ERROR_INVALID_PARAMETER
    if (enabled())
    {
        if (chord != activeChord) { error = 170; return false; } // ERROR_BUSY
        error = 0; return true;
    }
#if JUCE_WINDOWS
    auto candidate = std::make_unique<Native>();
    DWORD registrationError = ERROR_SUCCESS;
    if (!candidate->open(std::move(callback), chord, registrationError))
    {
        candidate.reset();
        error = registrationError; // Cleanup must not replace the original error.
        return false;
    }
    native = std::move(candidate);
    activeChord = chord;
    error = ERROR_SUCCESS;
    return true;
#else
    error = 50; // ERROR_NOT_SUPPORTED
    return false;
#endif
}

void GlobalMuteHotkey::disable() noexcept
{
    if (!onMessageThread()) { jassertfalse; error = 1444; return; }
#if JUCE_WINDOWS
    error = native != nullptr ? native->close() : ERROR_SUCCESS;
#else
    error = 0;
#endif
    native.reset();
}

bool GlobalMuteHotkey::enabled() const noexcept
{
#if JUCE_WINDOWS
    return native != nullptr && native->registered;
#else
    return false;
#endif
}

void* GlobalMuteHotkey::nativeWindowHandle() const noexcept
{
#if JUCE_WINDOWS
    return native != nullptr ? native->window : nullptr;
#else
    return nullptr;
#endif
}
}
