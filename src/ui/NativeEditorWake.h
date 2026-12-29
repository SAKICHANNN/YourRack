#pragma once
#include <juce_events/juce_events.h>
#include <windows.h>
#include <functional>
#include <string>
#include <utility>

namespace aura
{
// Optional notification on the DSP worker's GUI thread. The window carries
// no commands or editor handles. Only the regular control ring can authorise
// an open. Old workers and a missed notification keep the normal timer path.
class NativeEditorWake final : private juce::AsyncUpdater
{
public:
    explicit NativeEditorWake(std::function<void()> service) : onReady(std::move(service))
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = receive;
        wc.hInstance = instance;
        wc.lpszClassName = name.c_str();
        registered = RegisterClassW(&wc);
        if (!registered) return;
        window = CreateWindowExW(0, name.c_str(), L"", 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, instance, nullptr);
        if (window) SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    ~NativeEditorWake() override
    {
        if (window) DestroyWindow(window);
        if (registered) UnregisterClassW(name.c_str(), instance);
        cancelPendingUpdate();
    }
    static bool request(DWORD worker)
    {
        if (!worker) return false;
        const auto target = FindWindowExW(HWND_MESSAGE, nullptr, className(worker).c_str(), nullptr);
        DWORD pid = 0;
        return target && GetWindowThreadProcessId(target, &pid) && pid == worker
            && PostMessageW(target, notify, 0, 0) != FALSE;
    }
private:
    static constexpr UINT notify = WM_APP + 17;
    static std::wstring className(DWORD pid) { return L"YourRack.EditorWake." + std::to_wstring(pid); }
    static LRESULT CALLBACK receive(HWND hwnd, UINT message, WPARAM w, LPARAM l)
    {
        auto* self = reinterpret_cast<NativeEditorWake*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && message == notify && !w && !l)
        {
            self->triggerAsyncUpdate(); // Never enter a plug-in from the window procedure.
            return 0;
        }
        if (self && message == WM_NCDESTROY)
        {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            self->window = nullptr;
        }
        return DefWindowProcW(hwnd, message, w, l);
    }
    void handleAsyncUpdate() override { onReady(); }
    const std::function<void()> onReady;
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const std::wstring name = className(GetCurrentProcessId());
    ATOM registered = 0;
    HWND window = nullptr;
};
}
