#include "DesktopTray.h"
#include "Branding.h"

#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>
#endif

namespace aura
{
#if JUCE_WINDOWS
namespace
{
juce::Image makeTrayImage(bool warning = false)
{
    juce::Image image(juce::Image::ARGB, 64, 64, true);
    juce::Graphics g(image);
    g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
    g.drawImageWithin(brand::icon(), 0, 0, 64, 64, juce::RectanglePlacement::centred, false);
    if (warning)
    {
        g.setColour(juce::Colour(0xff24211b)); g.fillEllipse(37.0f, 37.0f, 27.0f, 27.0f);
        g.setColour(juce::Colour(0xffe8b566)); g.fillEllipse(41.0f, 41.0f, 19.0f, 19.0f);
        g.setColour(juce::Colour(0xff24211b));
        g.fillRoundedRectangle(49.0f, 44.0f, 3.0f, 8.0f, 1.0f);
        g.fillEllipse(49.0f, 54.0f, 3.0f, 3.0f);
    }
    return image;
}

struct BitmapDeleter
{
    void operator()(std::remove_pointer_t<HBITMAP>* bitmap) const noexcept
    {
        if (bitmap != nullptr)
            DeleteObject(bitmap);
    }
};
using Bitmap = std::unique_ptr<std::remove_pointer_t<HBITMAP>, BitmapDeleter>;

HICON makeTrayIcon(bool warning = false)
{
    const auto image = makeTrayImage(warning);
    const auto width = image.getWidth(), height = image.getHeight();
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    Bitmap colour(CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (colour == nullptr || bits == nullptr)
        return nullptr;

    // DIB pixels use premultiplied BGRA. Supply a real transparent AND mask too,
    // rather than depending on undefined monochrome bitmap contents.
    const auto maskStride = ((width + 15) / 16) * 2;
    std::vector<unsigned char> maskBits(static_cast<size_t>(maskStride * height), 0);
    auto* pixels = static_cast<std::uint32_t*>(bits);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
        {
            const auto pixel = image.getPixelAt(x, y);
            const auto alpha = static_cast<std::uint32_t>(pixel.getAlpha());
            const auto premultiply = [alpha](unsigned char value)
            {
                return (static_cast<std::uint32_t>(value) * alpha + 127u) / 255u;
            };
            pixels[y * width + x] = (alpha << 24) | (premultiply(pixel.getRed()) << 16)
                                 | (premultiply(pixel.getGreen()) << 8) | premultiply(pixel.getBlue());
            if (alpha == 0)
                maskBits[static_cast<size_t>(y * maskStride + x / 8)] |= static_cast<unsigned char>(0x80u >> (x % 8));
        }

    Bitmap mask(CreateBitmap(width, height, 1, 1, maskBits.data()));
    if (mask == nullptr)
        return nullptr;
    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmColor = colour.get();
    iconInfo.hbmMask = mask.get();
    // CreateIconIndirect copies both bitmaps. Their local owners release them.
    return CreateIconIndirect(&iconInfo);
}

struct MenuDeleter
{
    void operator()(std::remove_pointer_t<HMENU>* menu) const noexcept
    {
        if (menu != nullptr)
            DestroyMenu(menu);
    }
};
using Menu = std::unique_ptr<std::remove_pointer_t<HMENU>, MenuDeleter>;
}

struct DesktopTray::Native
{
    static constexpr UINT callbackMessage = WM_APP + 0x417;
    static constexpr UINT iconId = 1;

    explicit Native(DesktopTray& component) : owner(&component)
    {
        instance = GetModuleHandleW(nullptr);
        taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        if (instance == nullptr || taskbarCreated == 0)
            return;

        className = ("AURA.DesktopTray." + juce::Uuid().toString()).toWideCharPointer();
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = windowProc;
        windowClass.hInstance = instance;
        windowClass.lpszClassName = className.c_str();
        classAtom = RegisterClassExW(&windowClass);
        if (classAtom == 0)
            return;

        // A message-only window would not receive the TaskbarCreated broadcast.
        window = CreateWindowExW(WS_EX_TOOLWINDOW, className.c_str(), L"AURA Tray", WS_POPUP,
                                 0, 0, 0, 0, nullptr, nullptr, instance, this);
        if (window == nullptr)
            return;
        // Also allow Explorer's broadcast if the application is elevated.
        if (!ChangeWindowMessageFilterEx(window, taskbarCreated, MSGFLT_ALLOW, nullptr))
            return;

        icon = makeTrayIcon();
        warningIcon = makeTrayIcon(true);
        if (icon == nullptr)
            return;
        data.cbSize = sizeof(data);
        data.hWnd = window;
        data.uID = iconId;
        data.uCallbackMessage = callbackMessage;
        data.hIcon = icon;
        setTooltipText("YourRack");
        addIcon();
    }

    ~Native()
    {
        if (window != nullptr)
        {
            // Detach first: DestroyWindow can synchronously re-enter windowProc.
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            Shell_NotifyIconW(NIM_DELETE, &data);
            DestroyWindow(window);
        }
        if (icon != nullptr)
            DestroyIcon(icon);
        if (warningIcon != nullptr)
            DestroyIcon(warningIcon);
        if (classAtom != 0)
            UnregisterClassW(className.c_str(), instance);
    }

    void setTooltipText(const juce::String& text)
    {
        juce::zeromem(data.szTip, sizeof(data.szTip));
        text.copyToUTF16(data.szTip, sizeof(data.szTip));
    }

    bool addIcon()
    {
        registered = false;
        version4 = false;
        if (window == nullptr || icon == nullptr)
            return false;
        data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
        registered = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
        if (registered)
        {
            data.uVersion = NOTIFYICON_VERSION_4;
            version4 = Shell_NotifyIconW(NIM_SETVERSION, &data) != FALSE;
        }
        return registered;
    }

    void updateTooltip(const juce::String& text)
    {
        setTooltipText(text);
        if (!registered)
            return;
        data.uFlags = NIF_TIP | NIF_SHOWTIP;
        if (Shell_NotifyIconW(NIM_MODIFY, &data) == FALSE)
        {
            // Repair once. A failed repair must leave the main UI accessible.
            Shell_NotifyIconW(NIM_DELETE, &data);
            if (!addIcon())
                DesktopTray::dispatch(owner, Action::show);
        }
    }

    static NOTIFYICONDATAW balloonData(const NOTIFYICONDATAW& identity, const Interruption& notice)
    {
        NOTIFYICONDATAW result{};
        result.cbSize = sizeof(result); result.hWnd = identity.hWnd; result.uID = identity.uID;
        result.uFlags = NIF_INFO | NIF_REALTIME;
        notice.title.copyToUTF16(result.szInfoTitle, sizeof(result.szInfoTitle));
        notice.detail.copyToUTF16(result.szInfo, sizeof(result.szInfo));
        result.dwInfoFlags = NIIF_WARNING | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME;
        return result;
    }

    bool updateInterruption(const Interruption& notice, NoticeGate::Decision decision)
    {
        if (!registered) return false;
        const auto nextIcon = decision.warning && warningIcon != nullptr ? warningIcon : icon;
        if (data.hIcon != nextIcon)
        {
            auto change = data; change.uFlags = NIF_ICON; change.hIcon = nextIcon;
            if (Shell_NotifyIconW(NIM_MODIFY, &change) != FALSE) data.hIcon = nextIcon;
        }
        if (decision.clear)
        {
            auto clear = balloonData(data, {});
            (void) Shell_NotifyIconW(NIM_MODIFY, &clear);
        }
        if (decision.send)
        {
            auto balloon = balloonData(data, notice);
            // Acceptance is not proof of display; quiet/full-screen policy may
            // discard this. No retry, focus change, audio or default-role action.
            return Shell_NotifyIconW(NIM_MODIFY, &balloon) != FALSE;
        }
        return false;
    }

    // Static so the native modal menu cannot retain a Native* while pumping
    // messages. Destruction during the menu is handled by the SafePointer.
    static void showMenu(juce::Component::SafePointer<DesktopTray> target, HWND hwnd)
    {
        const auto mute = target != nullptr && target->muteAction ? target->muteAction() : MuteAction{};
        const auto system = target != nullptr && target->systemOutputAction ? target->systemOutputAction() : SystemOutputAction{};
        const bool hasLogin = target != nullptr && bool(target->loginAction);
        const auto login = hasLogin ? target->loginAction() : LoginAction{};
        const auto systemCaption = system.caption.isNotEmpty() ? system.caption : juce::String::fromUTF8("接回上次系统声路 · 未就绪");
        Menu menu(CreatePopupMenu());
        if (menu == nullptr || !AppendMenuW(menu.get(), MF_STRING, 1, L"打开 YourRack")
            || !AppendMenuW(menu.get(), MF_STRING | (system.enabled && system.activate ? MF_ENABLED : MF_GRAYED), 4,
                           systemCaption.toWideCharPointer())
            || !AppendMenuW(menu.get(), MF_STRING | (mute.enabled && mute.activate ? MF_ENABLED : MF_GRAYED), 3,
                           mute.muted ? L"解除输出静音" : L"输出静音")
            || (hasLogin && !AppendMenuW(menu.get(), MF_STRING | (login.standby.enabled && login.standby.activate ? MF_ENABLED : MF_GRAYED)
                           | (login.standby.registered ? MF_CHECKED : MF_UNCHECKED), 5, login.standby.caption.toWideCharPointer()))
            || (hasLogin && !AppendMenuW(menu.get(), MF_STRING | (login.automatic.enabled && login.automatic.activate ? MF_ENABLED : MF_GRAYED)
                           | (login.automatic.registered ? MF_CHECKED : MF_UNCHECKED), 6, login.automatic.caption.toWideCharPointer()))
            || !AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr)
            || !AppendMenuW(menu.get(), MF_STRING, 2, L"停止处理并退出"))
        {
            if (target != nullptr)
                target->menuOpen = false;
            DesktopTray::dispatch(target, Action::show);
            return;
        }

        POINT point{};
        GetCursorPos(&point);
        SetForegroundWindow(hwnd);
        const auto selection = TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                                point.x, point.y, hwnd, nullptr);
        if (target == nullptr || target->shuttingDown)
            return;
        target->menuOpen = false;
        // Required for reliable dismissal of notification-area shortcut menus.
        PostMessageW(hwnd, WM_NULL, 0, 0);
        if (selection == 1)
            DesktopTray::dispatch(target, Action::show);
        else if (selection == 2)
            DesktopTray::dispatch(target, Action::quit);
        else if (selection == 3 && mute.enabled && mute.activate)
            juce::MessageManager::callAsync([target, action = mute.activate]
            { if (target != nullptr && !target->shuttingDown) action(); });
        else if (selection == 4 && system.enabled && system.activate)
            juce::MessageManager::callAsync([target, action = system.activate, reveal = system.revealWindow]
            {
                if (target == nullptr || target->shuttingDown) return;
                if (reveal)
                {
                    const auto show = target->showWindow;
                    if (!show) return;
                    show(); // May close the tray/control or revoke this intent.
                }
                if (target != nullptr && !target->shuttingDown) action();
            });
        else if (selection == 5 && login.standby.enabled && login.standby.activate)
            juce::MessageManager::callAsync([target, action = login.standby.activate]
            { if (target != nullptr && !target->shuttingDown) action(); });
        else if (selection == 6 && login.automatic.enabled && login.automatic.activate)
            juce::MessageManager::callAsync([target, action = login.automatic.activate]
            { if (target != nullptr && !target->shuttingDown) action(); });
        else if (target->native != nullptr && target->native->registered)
            Shell_NotifyIconW(NIM_SETFOCUS, &target->native->data);
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* self = reinterpret_cast<Native*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE)
        {
            const auto* creation = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<Native*>(creation->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (self != nullptr)
        {
            if (message == self->taskbarCreated)
            {
                // Explorer has discarded all notification icons.
                if (!self->addIcon())
                    DesktopTray::dispatch(self->owner, Action::show);
                return 0;
            }
            if (message == callbackMessage)
            {
                const auto event = self->version4 ? LOWORD(lParam) : static_cast<UINT>(lParam);
                const auto id = self->version4 ? HIWORD(lParam) : static_cast<UINT>(wParam);
                if (id == iconId)
                {
                    if (event == NIN_SELECT || event == NIN_KEYSELECT || event == NIN_BALLOONUSERCLICK
                        || (!self->version4 && event == WM_LBUTTONUP))
                        DesktopTray::dispatch(self->owner, Action::show);
                    else if (event == WM_CONTEXTMENU || (!self->version4 && event == WM_RBUTTONUP))
                        DesktopTray::dispatch(self->owner, Action::menu);
                }
                return 0;
            }
            if (message == WM_NCDESTROY)
            {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                self->window = nullptr;
                self->registered = false;
                DesktopTray::dispatch(self->owner, Action::show);
            }
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    juce::Component::SafePointer<DesktopTray> owner;
    HINSTANCE instance = nullptr;
    std::wstring className;
    ATOM classAtom = 0;
    HWND window = nullptr;
    HICON icon = nullptr;
    HICON warningIcon = nullptr;
    UINT taskbarCreated = 0;
    NOTIFYICONDATAW data{};
    bool registered = false, version4 = false;
};
#else
struct DesktopTray::Native {};
#endif

DesktopTray::DesktopTray(std::function<void()> show, std::function<void()> quit, std::function<MuteAction()> mute,
                         std::function<SystemOutputAction()> systemOutput, std::function<LoginAction()> login)
    : showWindow(std::move(show)), quitApplication(std::move(quit)), muteAction(std::move(mute)),
      systemOutputAction(std::move(systemOutput)), loginAction(std::move(login))
{
    JUCE_ASSERT_MESSAGE_THREAD
#if JUCE_WINDOWS
    native = std::make_unique<Native>(*this);
#endif
}

DesktopTray::~DesktopTray()
{
    JUCE_ASSERT_MESSAGE_THREAD
    shuttingDown = true;
    native.reset();
}

bool DesktopTray::available() const noexcept
{
    JUCE_ASSERT_MESSAGE_THREAD
#if JUCE_WINDOWS
    return native != nullptr && native->registered;
#else
    return false;
#endif
}

void DesktopTray::updateTooltip(const juce::String& text)
{
    JUCE_ASSERT_MESSAGE_THREAD
#if JUCE_WINDOWS
    if (native != nullptr)
        native->updateTooltip(text);
#else
    juce::ignoreUnused(text);
#endif
}

bool DesktopTray::updateInterruption(const Interruption& notice, bool windowHidden)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto decision = noticeGate.update(notice, windowHidden);
#if JUCE_WINDOWS
    if (native != nullptr) return native->updateInterruption(notice, decision);
#else
    juce::ignoreUnused(decision);
#endif
    return false;
}

juce::var DesktopTray::interruptionShellCheck()
{
    DesktopTray tray([] {}, [] {});
    const bool registered = tray.available();
    const bool accepted = tray.updateInterruption({"explicit-shell-check", juce::String::fromUTF8("YourRack · 通知检查"),
        juce::String::fromUTF8("此消息仅检查通知通道；未启动音频或更改系统接线。")}, true);
    const bool duplicate = tray.updateInterruption({"explicit-shell-check", "YourRack", "Duplicate must not be sent"}, true);
    tray.updateInterruption({}, true);
    auto* result = new juce::DynamicObject(); result->setProperty("registered", registered);
    result->setProperty("requestAccepted", accepted); result->setProperty("duplicateRequest", duplicate);
    result->setProperty("failed", registered && accepted && !duplicate ? 0 : 1);
    result->setProperty("displayAttested", false); result->setProperty("audioStreamsStarted", false);
    return juce::var(result);
}

juce::var DesktopTray::interruptionChecks()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        cases.add(juce::var(row)); if (!passed) ++failed;
    };
    const Interruption first{"route-A:123:456", "YourRack", juce::String::fromUTF8("处理发生中断。点击查看原因与接线状态。")};
    const Interruption second{"route-B:123:789", first.title, first.detail};
    NoticeGate gate;
    auto d = gate.update({}, true); check("idle hidden has no alert", !d.warning && !d.send && !d.clear);
    d = gate.update(first, true); check("first hidden fault requests once", d.warning && d.send && !d.clear);
    d = gate.update(first, true); check("repeated fault never queues another", d.warning && !d.send && !d.clear);
    d = gate.update(first, false); check("showing UI clears balloon but keeps warning", d.warning && !d.send && d.clear);
    d = gate.update(first, true); check("hiding old fault does not notify again", d.warning && !d.send && !d.clear);
    d = gate.update({}, true); check("recovered or stopped clears warning", !d.warning && !d.send);
    d = gate.update(first, true); check("same fault does not replay after transient clear", d.warning && !d.send);
    d = gate.update(second, true); check("new attempt even with reused PID can notify", d.warning && d.send);
    d = gate.update({}, true); check("clearing current fault removes its balloon", !d.warning && !d.send && d.clear);
    NoticeGate visible;
    d = visible.update(first, false); check("fault already visible in UI is consumed", d.warning && !d.send);
    d = visible.update(first, true); check("later hiding visible fault stays quiet", d.warning && !d.send);
    NoticeGate quiet; auto sleeping = first; sleeping.quiet = true;
    d = quiet.update(sleeping, true); check("quiet fault consumes its attempt without balloon", d.warning && !d.send);
    d = quiet.update(first, true); check("resume does not replay the consumed fault", d.warning && !d.send);
    NoticeGate ongoing;
    auto marker = first; marker.key += ":capture-markers";
    d = ongoing.update(marker, true); check("running input interruption warns once while hidden", d.warning && d.send);
    marker.detail += " 12";
    d = ongoing.update(marker, true); check("changing cumulative detail does not repeat the notice", d.warning && !d.send);
    auto gap = marker; gap.key = first.key + ":capture-gap";
    d = ongoing.update(gap, true); check("new missing-frame category can notify once", d.warning && d.send);
    d = ongoing.update(first, true); check("later terminal fault still requests its own notification", d.warning && d.send);
#if JUCE_WINDOWS
    NOTIFYICONDATAW identity{}; identity.hWnd = reinterpret_cast<HWND>(UINT_PTR(0x1234)); identity.uID = Native::iconId;
    const auto payload = Native::balloonData(identity, first);
    check("native payload retains exact icon identity", payload.cbSize == sizeof(payload) && payload.hWnd == identity.hWnd && payload.uID == identity.uID);
    check("quiet silent realtime warning flags", payload.uFlags == (NIF_INFO | NIF_REALTIME)
        && payload.dwInfoFlags == (NIIF_WARNING | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME));
    check("native UTF16 content is terminated", juce::String(payload.szInfo) == first.detail && juce::String(payload.szInfoTitle) == first.title);
    const auto clear = Native::balloonData(identity, {});
    check("native clear has empty text with same identity", clear.szInfo[0] == 0 && clear.szInfoTitle[0] == 0 && clear.hWnd == identity.hWnd);
    check("warning icon contains a visible indicator", makeTrayImage(true).getPixelAt(45, 48) != makeTrayImage(false).getPixelAt(45, 48));
    int shown = 0, quit = 0;
    auto tray = std::make_unique<DesktopTray>([&] { ++shown; }, [&] { ++quit; });
    const auto pump = [&]
    {
        const auto end = GetTickCount64() + 100;
        do
        {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            { TranslateMessage(&message); DispatchMessageW(&message); }
            const auto now = GetTickCount64(); if (now >= end) break;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, DWORD(end - now), QS_ALLINPUT);
        } while (true);
    };
    const bool hasWindow = tray->native != nullptr && tray->native->window != nullptr;
    check("native callback window exists", hasWindow);
    if (hasWindow)
    {
        auto* native = tray->native.get();
        native->version4 = true;
        SendMessageW(native->window, Native::callbackMessage, 0, MAKELPARAM(NIN_BALLOONUSERCLICK, Native::iconId));
        check("balloon callback never invokes UI action synchronously", shown == 0 && quit == 0);
        pump(); check("version4 balloon click opens only control action", shown == 1 && quit == 0);
        native->version4 = false;
        SendMessageW(native->window, Native::callbackMessage, Native::iconId, NIN_BALLOONUSERCLICK);
        pump(); check("legacy balloon click opens only control action", shown == 2 && quit == 0);
        SendMessageW(native->window, Native::callbackMessage, Native::iconId, NIN_BALLOONUSERCLICK);
        tray.reset(); pump(); check("queued click after destruction is discarded", shown == 2 && quit == 0);
    }
#endif
    auto* result = new juce::DynamicObject(); result->setProperty("cases", juce::var(cases)); result->setProperty("failed", failed);
    result->setProperty("audioStreamsStarted", false); result->setProperty("notificationDisplayTested", false);
    return juce::var(result);
}

void DesktopTray::dispatch(juce::Component::SafePointer<DesktopTray> target, Action action)
{
    juce::MessageManager::callAsync([target, action]
    {
        if (target != nullptr && !target->shuttingDown)
            target->handleAction(action);
    });
}

void DesktopTray::handleAction(Action action)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (action == Action::menu)
    {
#if JUCE_WINDOWS
        if (!menuOpen && available())
        {
            menuOpen = true;
            Native::showMenu(juce::Component::SafePointer<DesktopTray>(this), native->window);
        }
#endif
        return;
    }
    // Callbacks may delete this component, so copy before invoking and do not
    // access members afterward. Never invoke user code from the Win32 wndproc.
    auto callback = action == Action::quit ? quitApplication : showWindow;
    if (callback)
        callback();
}
}
