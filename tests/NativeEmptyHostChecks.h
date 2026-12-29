#pragma once
#include "ui/NativeAuthoringHost.h"

namespace aura
{
// The runner supplies an isolated desktop. All HWNDs changed here were
// created by this fixture; no ordinary application window is enumerated.
inline juce::var nativeEmptyHostChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject;
        row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    const auto result = [&]
    {
        auto* row = new juce::DynamicObject;
        row->setProperty("count", checks.size()); row->setProperty("failed", failed);
        row->setProperty("checks", checks);
        row->setProperty("scope", "Own JUCE peer, native slot and dummy children only; no session, audio or user-window operation. Parent saving-phase integration and the remaining poll interval are separate checks.");
        return juce::var(row);
    };
    auto* messages = juce::MessageManager::getInstanceWithoutCreating();
    check("fixture runs on the message thread", messages && messages->isThisTheMessageThread());
    if (!messages || !messages->isThisTheMessageThread()) return result();

    struct Window final
    {
        HWND handle = nullptr;
        ~Window() { if (handle && IsWindow(handle)) DestroyWindow(handle); }
        void destroy() { if (handle) DestroyWindow(handle); handle = nullptr; }
    };
    struct Placement
    {
        RECT bounds{}; HWND previous = nullptr, next = nullptr, active = nullptr, foreground = nullptr, focus = nullptr;
        bool valid = false;
        explicit Placement(HWND window)
        {
            valid = GetWindowRect(window, &bounds) != FALSE;
            previous = GetWindow(window, GW_HWNDPREV); next = GetWindow(window, GW_HWNDNEXT);
            active = GetActiveWindow(); foreground = GetForegroundWindow(); focus = GetFocus();
        }
        bool unchanged(HWND window) const
        {
            RECT current{};
            return valid && GetWindowRect(window, &current) && EqualRect(&bounds, &current)
                && previous == GetWindow(window, GW_HWNDPREV) && next == GetWindow(window, GW_HWNDNEXT)
                && active == GetActiveWindow() && foreground == GetForegroundWindow() && focus == GetFocus();
        }
    };
    juce::Component peer;
    peer.setSize(400, 260); peer.addToDesktop(juce::ComponentPeer::windowIsTemporary); peer.setVisible(true);
    check("own visible JUCE peer created", peer.getPeer() && IsWindowVisible(static_cast<HWND>(peer.getPeer()->getNativeHandle())));
    if (!peer.getPeer()) return result();
    NativeAuthoringHost slot;
    check("own nonce-bound native slot created", slot.create(peer));
    const auto description = slot.description(); uint64_t value = 0;
    const bool described = nativeUnsigned(description["hwnd"], value) && value <= UINTPTR_MAX;
    const auto host = described ? reinterpret_cast<HWND>(static_cast<uintptr_t>(value)) : nullptr;
    check("description identifies own child window", host && IsWindow(host)
        && GetParent(host) == static_cast<HWND>(peer.getPeer()->getNativeHandle()));
    if (!host || !IsWindow(host)) return result();
    slot.place(peer, {16, 20, 240, 180}); slot.show();

    Window neighbour;
    neighbour.handle = CreateWindowExW(0, L"STATIC", L"fixture neighbour", WS_CHILD | WS_VISIBLE,
        270, 20, 80, 40, static_cast<HWND>(peer.getPeer()->getNativeHandle()), nullptr, GetModuleHandleW(nullptr), nullptr);
    Window child;
    child.handle = CreateWindowExW(0, L"STATIC", L"fixture child", WS_CHILD | WS_VISIBLE,
        0, 0, 120, 100, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    check("own visible dummy and sibling created", child.handle && neighbour.handle
        && IsWindowVisible(child.handle) && IsWindowVisible(neighbour.handle));
    if (!child.handle || !neighbour.handle) return result();
    const Placement occupied(host);
    check("visible child blocks hiding without moving or activating", !slot.hideIfEmpty()
        && IsWindowVisible(host) && IsWindowVisible(child.handle) && occupied.unchanged(host));
    ShowWindow(child.handle, SW_HIDE);
    check("hidden direct child still blocks hiding", GetWindow(host, GW_CHILD) == child.handle
        && !IsWindowVisible(child.handle) && !slot.hideIfEmpty() && IsWindowVisible(host) && occupied.unchanged(host));
    // Use a private DIB, independent of desktop occlusion, theme and font rasterisation.
    // WM_PRINTCLIENT runs the slot's WM_PAINT renderer without printing any child.
    control::EditorSurface surface{};
    surface.hwnd = uint64_t(reinterpret_cast<uintptr_t>(child.handle));
    surface.nonce = slot.editorDescription().nonce;
    const auto pid = GetCurrentProcessId();
    const auto property = "AuraCabinetHost-" + description["nonce"].toString();
    const auto printed = [&](bool expectText, juce::Image* captured = nullptr)
    {
        RECT area{};
        if (!GetClientRect(host, &area) || area.right <= 0 || area.bottom <= 0) return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = area.right; info.bmiHeader.biHeight = -area.bottom;
        info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32;
        void* raw = nullptr;
        const auto dc = CreateCompatibleDC(nullptr);
        const auto bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &raw, nullptr, 0);
        const auto original = dc && bitmap ? SelectObject(dc, bitmap) : nullptr;
        bool ok = original && raw;
        if (ok)
        {
            const auto count = size_t(area.right) * size_t(area.bottom);
            auto* pixels = static_cast<DWORD*>(raw);
            std::fill_n(pixels, count, DWORD{});
            SendMessageW(host, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
            GdiFlush();
            size_t ink = 0; LONG left = area.right, right = 0;
            for (size_t i = 0; i < count; ++i)
                if (pixels[i] & 0x00ffffffu)
                {
                    ++ink;
                    const auto x = LONG(i % size_t(area.right));
                    left = (std::min)(left, x); right = (std::max)(right, x);
                    const auto y = LONG(i / size_t(area.right));
                    if (y < area.bottom / 3 || y >= area.bottom * 2 / 3) ok = false;
                }
            ok = ok && (expectText ? ink > 30 && std::abs(left + right - area.right) < area.right / 6 : ink == 0);
            if (ok && captured)
            {
                *captured = juce::Image(juce::Image::RGB, area.right, area.bottom, false, juce::SoftwareImageType());
                juce::Image::BitmapData frame(*captured, juce::Image::BitmapData::writeOnly);
                for (int y = 0; y < frame.height; ++y)
                    for (int x = 0; x < frame.width; ++x)
                        frame.setPixelColour(x, y, juce::Colour(0xff000000u | pixels[y * frame.width + x]));
            }
        }
        if (original) SelectObject(dc, original);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        return ok;
    };
    check("ordinary slot has no opening hint", printed(false));
    auto rejected = surface;
    rejected.nonce[0] ^= 1;
    slot.showLiveEditor(rejected, pid);
    check("wrong editor nonce cannot arm hint", printed(false));
    slot.showLiveEditor(surface, pid + 1);
    check("wrong worker pid cannot arm hint", printed(false));
    rejected = surface; rejected.hwnd = uint64_t(reinterpret_cast<uintptr_t>(neighbour.handle));
    slot.showLiveEditor(rejected, pid);
    check("same-process sibling is not an editor", printed(false));
    slot.showLiveEditor(surface, pid);
    UpdateWindow(host);
    slot.showLiveEditor(surface, pid);
    check("hidden verified editor gets centred hint without repaint churn or extra HWND",
        !GetUpdateRect(host, nullptr, FALSE) && printed(true) && occupied.unchanged(host)
        && GetWindow(host, GW_CHILD) == child.handle && !GetWindow(child.handle, GW_HWNDNEXT) && !slot.hideIfEmpty());
    const auto name = juce::String::fromUTF8("温暖染色");
    juce::Image firstLabel, nextLabel;
    slot.showLiveEditor(surface, pid, name);
    const bool named = GetUpdateRect(host, nullptr, FALSE) && printed(true, &firstLabel);
    UpdateWindow(host);
    slot.showLiveEditor(surface, pid, name);
    check("the named opening display does not redraw on identical replies",
        named && !GetUpdateRect(host, nullptr, FALSE) && occupied.unchanged(host));
    slot.showLiveEditor(surface, pid, "Studio EQ");
    const bool changed = GetUpdateRect(host, nullptr, FALSE) && printed(true, &nextLabel);
    bool different = false;
    if (named && changed && firstLabel.getBounds() == nextLabel.getBounds())
        for (int y = 0; y < firstLabel.getHeight() && !different; ++y)
            for (int x = 0; x < firstLabel.getWidth() && !different; ++x)
                different = firstLabel.getPixelAt(x, y) != nextLabel.getPixelAt(x, y);
    check("the hidden peer follows the accepted machine name without changing placement",
        different && occupied.unchanged(host) && GetWindow(host, GW_CHILD) == child.handle);
    auto preview = directory.getChildFile("native-editor-wait.png").createOutputStream();
    check("record the native opening display", named && preview
        && juce::PNGImageFormat().writeImageToStream(firstLabel, *preview));
    const auto saved = RemovePropW(host, property.toWideCharPointer());
    check("paint rechecks slot identity", saved && printed(false));
    check("restore slot identity for live child", SetPropW(host, property.toWideCharPointer(), saved) != FALSE);
    ShowWindow(child.handle, SW_SHOWNOACTIVATE);
    check("visible editor suppresses hint even before next poll", printed(false));
    slot.showLiveEditor(surface, pid);
    ShowWindow(child.handle, SW_HIDE);
    check("parking a previously visible peer does not resurrect hint", printed(false));
    slot.showLiveEditor(surface, pid);
    slot.hide(); slot.show();
    check("hide and ordinary reshow clear hint", printed(false));
    slot.showLiveEditor(surface, pid);
    slot.show();
    check("ordinary show cancels hint in place", printed(false));
    slot.showLiveEditor(surface, pid);
    Window other;
    other.handle = CreateWindowExW(0, L"STATIC", L"next editor", WS_CHILD,
        0, 0, 120, 100, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    check("create second hidden editor beside parked peer", other.handle != nullptr);
    if (!other.handle) return result();
    auto next = surface;
    next.hwnd = uint64_t(reinterpret_cast<uintptr_t>(other.handle));
    slot.showLiveEditor(next, pid);
    ShowWindow(other.handle, SW_SHOWNOACTIVATE);
    check("switch follows exact visible child despite hidden parked peer", printed(false));
    other.destroy();
    check("retired editor does not fall back to parked peer", printed(false));
    slot.showLiveEditor(surface, pid);
    check("reusing accepted peer can arm a fresh hint", printed(true));
    child.destroy();
    check("destroyed editor no longer draws hint", printed(false));
    const Placement empty(host);
    check("empty visible owned slot hides successfully", GetWindow(host, GW_CHILD) == nullptr
        && slot.hideIfEmpty() && !IsWindowVisible(host));
    check("hide preserves bounds z-order activation and focus", empty.unchanged(host));
    int repeatedHides = 0;
    for (int i = 0; i < 100; ++i) repeatedHides += slot.hideIfEmpty();
    check("hidden slot does not repeatedly report a hide", repeatedHides == 0 && !IsWindowVisible(host) && empty.unchanged(host));
    slot.show();
    const Placement reshown(host);
    check("explicitly reshown empty slot hides once again", IsWindowVisible(host) && slot.hideIfEmpty()
        && !slot.hideIfEmpty() && !IsWindowVisible(host) && reshown.unchanged(host));

    slot.show();
    const auto identity = RemovePropW(host, property.toWideCharPointer());
    const Placement unowned(host), outside(neighbour.handle);
    check("missing nonce property prevents all hide operations", identity == reinterpret_cast<HANDLE>(uintptr_t(1))
        && !slot.hideIfEmpty() && IsWindowVisible(host) && unowned.unchanged(host)
        && IsWindowVisible(neighbour.handle) && outside.unchanged(neighbour.handle));
    const bool changedIdentity = SetPropW(host, property.toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(2))) != FALSE;
    check("wrong ownership sentinel also prevents hiding", changedIdentity && !slot.hideIfEmpty()
        && IsWindowVisible(host) && unowned.unchanged(host));
    const bool restored = SetPropW(host, property.toWideCharPointer(), identity) != FALSE;
    check("fixture restores original ownership identity", restored);
    slot.clear();
    check("original object remains clearable without touching sibling", !slot.exists() && !IsWindow(host)
        && IsWindowVisible(neighbour.handle));
    const Placement invalidOutside(neighbour.handle);
    NativeAuthoringHost invalid;
    check("invalid and cleared objects cannot hide another window", !invalid.hideIfEmpty() && !slot.hideIfEmpty()
        && IsWindowVisible(neighbour.handle) && invalidOutside.unchanged(neighbour.handle));
    const auto neighbourHandle = neighbour.handle;
    neighbour.destroy();
    check("fixture removes its own sibling while peer remains live", !IsWindow(neighbourHandle)
        && IsWindow(static_cast<HWND>(peer.getPeer()->getNativeHandle())));
    peer.setVisible(false); peer.removeFromDesktop();
    return result();
}
}
