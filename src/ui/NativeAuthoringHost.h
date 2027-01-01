#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <limits>
#include <algorithm>
#include <optional>
#include <unordered_map>
#include "transport/WorkerControl.h"
#include "PixelDisplay.h"

namespace aura
{
inline uint64_t nativeProcessCreation(HANDLE process)
{
    FILETIME c{}, e{}, k{}, u{};
    return GetProcessTimes(process, &c, &e, &k, &u)
        ? (uint64_t(c.dwHighDateTime) << 32) | c.dwLowDateTime : 0;
}
inline bool nativeUnsigned(const juce::var& value, uint64_t& result)
{
    if (!value.isString()) return false;
    const auto text = value.toString();
    if (text.isEmpty() || text.length() > 20 || !text.containsOnly("0123456789")) return false;
    result = 0;
    for (auto ch : text)
    {
        const auto digit = uint64_t(ch - '0');
        if (result > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        result = result * 10 + digit;
    }
    return result != 0;
}
// The controller hands both editors an exact pixel rectangle. Rounding
// through integer logical units can leave a seam at fractional DPI (790 px
// becomes 789 at 175%). Size only our own borderless peer on its UI thread.
// JUCE receives WM_WINDOWPOSCHANGED and updates its logical layout normally.
inline bool fitEmbeddedPeer(juce::Component& surface, HWND host)
{
    auto* peer = surface.getPeer();
    if (!peer || &peer->getComponent() != &surface || !host) return false;
    const auto child = static_cast<HWND>(peer->getNativeHandle());
    RECT area{}, current{};
    if (!child || GetParent(child) != host || GetWindowThreadProcessId(child, nullptr) != GetCurrentThreadId()
        || !GetClientRect(host, &area) || !GetClientRect(child, &current)) return false;
    const int width = juce::jmax(1, int(area.right - area.left));
    const int height = juce::jmax(1, int(area.bottom - area.top));
    if (current.right == width && current.bottom == height && surface.getPosition().isOrigin()) return true;
    return SetWindowPos(child, nullptr, 0, 0, width, height, SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
}

// Only owns the local native slot, never a foreign plugin/authoring HWND.
// Keep it alive until the authoring process and its Job have been reclaimed.
class NativeAuthoringHost final
{
public:
    enum class ParkedApplyResult : uintptr_t { none, needsEditor, needsVisibleSave };
    // A logical dimension on the worker's own peer. No editor pointer or
    // vendor window query crosses the process boundary. Read only after
    // accepts() has matched this exact child, worker and slot.
    static constexpr auto panelHeightKey = L"YourRack.Cabinet.PanelHeight";
    static int acceptedPanelHeight(const control::EditorSurface& surface)
    {
        const auto value = reinterpret_cast<uintptr_t>(GetPropW(
            reinterpret_cast<HWND>(uintptr_t(surface.hwnd)), panelHeightKey));
        return value > 0 && value <= 16384 ? int(value) : 0;
    }
    ~NativeAuthoringHost() { clear(); }
    bool create(juce::Component& component)
    {
        if (host) return true;
        auto* peer = component.getPeer();
        if (!peer) return false; // Offscreen callers must not produce a popup fallback.
        // A child can disappear before the controller's next cleanup poll.
        // A fixed brush avoids both STATIC text and theme-dependent face colours.
        static const ATOM slotClass = []
        {
            WNDCLASSW slot{};
            slot.lpfnWndProc = slotProcedure;
            slot.hInstance = GetModuleHandleW(nullptr);
            slot.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
            slot.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
            slot.lpszClassName = L"AURA Cabinet Slot";
            return RegisterClassW(&slot);
        }();
        if (!slotClass) return false;
        host = CreateWindowExW(0, L"AURA Cabinet Slot", L"AURA cabinet", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0, 0, 1, 1, static_cast<HWND>(peer->getNativeHandle()), nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!host) return false;
        nonce = juce::Uuid().toString();
        if (!SetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1))))
        {
            // This is the exact window just created here, before a nonce
            // property exists for clear()'s recycled-HWND guard to inspect.
            DestroyWindow(host); host = nullptr; nonce.clear(); return false;
        }
        return true;
    }
    void place(juce::Component& component, juce::Rectangle<int> bounds)
    {
        if (!host || !component.getPeer()) return;
        auto* peer = component.getPeer();
        const auto& root = peer->getComponent();
        // A compact desktop scales the whole rack. Convert both edges into
        // client coordinates before rounding, including the editor's far edge.
        const auto area = root.getLocalArea(&component, bounds.toFloat())
            .getIntersection(root.getLocalBounds().toFloat());
        const double scale = peer->getPlatformScaleFactor();
        // Round shared edges once so adjacent native and JUCE layers meet.
        const auto physical = juce::Rectangle<int>::leftTopRightBottom(
            juce::roundToInt(area.getX() * scale), juce::roundToInt(area.getY() * scale),
            juce::roundToInt(area.getRight() * scale), juce::roundToInt(area.getBottom() * scale));
        if (placedBounds && *placedBounds == physical) return;
        if (SetWindowPos(host, nullptr, physical.getX(), physical.getY(), physical.getWidth(), physical.getHeight(),
            SWP_NOACTIVATE | SWP_NOZORDER)) placedBounds = physical;
    }
    juce::var description() const
    {
        auto* object = new juce::DynamicObject();
        object->setProperty("hwnd", juce::String(uint64_t(reinterpret_cast<uintptr_t>(host))));
        object->setProperty("ownerPid", juce::int64(GetCurrentProcessId()));
        object->setProperty("ownerCreated", juce::String(nativeProcessCreation(GetCurrentProcess())));
        object->setProperty("nonce", nonce); return juce::var(object);
    }
    control::EditorHost editorDescription() const
    {
        control::EditorHost result{};
        result.hwnd = uint64_t(reinterpret_cast<uintptr_t>(host));
        result.ownerPid = GetCurrentProcessId(); result.ownerCreated = nativeProcessCreation(GetCurrentProcess());
        if (nonce.length() == int(result.nonce.size())) std::copy_n(nonce.toRawUTF8(), result.nonce.size(), result.nonce.begin());
        return result;
    }
    bool accepts(const control::EditorSurface& surface, DWORD childPid) const
    {
        return !surface.reserved && !surface.error && nonce.length() == int(surface.nonce.size())
            && std::equal(surface.nonce.begin(), surface.nonce.end(), nonce.toRawUTF8())
            && acceptsChild(surface.hwnd, childPid);
    }
    bool accepts(const juce::var& surface, DWORD childPid) const
    {
        uint64_t value = 0;
        return surface.isObject() && surface["nonce"].toString() == nonce
            && nativeUnsigned(surface["hwnd"], value) && acceptsChild(value, childPid);
    }
    // The first accepted reply can precede the worker's ShowWindow by seconds.
    // Polling an unchanged surface must not keep invalidating the native slot.
    void showLiveEditor(const control::EditorSurface& surface, DWORD pid, const juce::String& name = {})
    {
        if (!ownsSlot()) return;
        if (!accepts(surface, pid)) { cancelWait(); return; }
        const auto child = reinterpret_cast<HWND>(uintptr_t(surface.hwnd));
        if (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) cancelWait();
        else
        {
            // Use the same luminous display face before and after the native
            // hand-off. Build the small bitmap here, never in the window proc.
            RECT area{};
            const auto dpi = juce::jlimit(96, 480, int(GetDpiForWindow(host)));
            const int width = GetClientRect(host, &area) ? MulDiv(area.right, 96, dpi) : 0;
            const int labelWidth = juce::jlimit(1, 1020, width - 2 * juce::jmin(20, width / 12));
            const auto* old = waitFor(host);
            if (!old || old->child != child || old->pid != pid || old->name != name
                || old->dpi != dpi || old->labelWidth != labelWidth)
            {
                auto image = waitLabel(name, labelWidth, dpi);
                pendingEditors.insert_or_assign(host, EditorWait{ child, pid, "AuraCabinetHost-" + nonce,
                    name, dpi, labelWidth, std::move(image) });
                InvalidateRect(host, nullptr, TRUE);
            }
        }
        setSlotVisible(true);
    }
    void show()
    {
        if (ownsSlot()) RemovePropW(host, ("AuraCabinetHome-" + nonce).toWideCharPointer());
        cancelWait(); setSlotVisible(true);
    }
    void parkAtHome()
    {
        const bool visible = ownsSlot() && IsWindowVisible(host);
        hide();
        if (visible && ownsSlot() && !IsWindowVisible(host))
            SetPropW(host, ("AuraCabinetHome-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1)));
    }
    void hide() { cancelWait(); setSlotVisible(false); }
private:
    // Only the UI thread that created the slot can arm or paint it. Keep
    // private state out of HWND userdata shared with native plugin windows.
    // The outer peer can destroy the slot before the C++ holder is retired.
    struct EditorWait
    {
        HWND child;
        DWORD pid;
        juce::String property, name;
        int dpi, labelWidth;
        juce::Image label;
    };
    static juce::Image waitLabel(const juce::String& name, int width, int dpi)
    {
        constexpr int height = 64;
        juce::Image label(juce::Image::ARGB, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96),
                          true, juce::SoftwareImageType());
        if (label.isValid())
        {
            juce::Graphics g(label);
            g.fillAll(juce::Colours::black);
            g.addTransform(juce::AffineTransform::scale(float(dpi) / 96.f));
            const auto message = name.isEmpty() ? juce::String::fromUTF8("正在打开效果面板…")
                : juce::String::fromUTF8("正在打开 ") + name + juce::String::fromUTF8("…");
            hifi::screenText(g, message, {0, 0, width, height}, 17.f, juce::Colour(0xffeee8da),
                             juce::Justification::centred);
        }
        return label;
    }
    static inline thread_local std::unordered_map<HWND, EditorWait> pendingEditors;
    static const EditorWait* waitFor(HWND window)
    {
        const auto it = pendingEditors.find(window);
        return it == pendingEditors.end() ? nullptr : &it->second;
    }
    void cancelWait()
    {
        if (!host || !waitFor(host) || !ownsSlot()) return;
        pendingEditors.erase(host);
        InvalidateRect(host, nullptr, TRUE);
    }
    static void paintWait(HWND window, HDC dc)
    {
        RECT area{};
        if (!dc || !GetClientRect(window, &area)) return;
        FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        const auto* wait = waitFor(window);
        if (!wait || !IsWindowVisible(window)
            || GetPropW(window, wait->property.toWideCharPointer()) != reinterpret_cast<HANDLE>(uintptr_t(1))
            || !directChild(window, wait->child, wait->pid)
            || (GetWindowLongPtrW(wait->child, GWL_STYLE) & WS_VISIBLE)) return;
        if (wait->label.isValid())
        {
            // JUCE's software ARGB rows are top-down BGRA on Windows. The
            // black face is opaque, so no blending into a plugin is needed.
            juce::Image::BitmapData pixels(wait->label, juce::Image::BitmapData::readOnly);
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = pixels.width;
            info.bmiHeader.biHeight = -pixels.height;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            if (pixels.lineStride == pixels.width * 4
                && SetDIBitsToDevice(dc, (area.right - pixels.width) / 2, (area.bottom - pixels.height) / 2,
                    DWORD(pixels.width), DWORD(pixels.height), 0, 0, 0, UINT(pixels.height),
                    pixels.data, &info, DIB_RGB_COLORS)) return;
        }
        const auto font = CreateFontW(-MulDiv(17, int(GetDpiForWindow(window)), 96), 0, 0, 0, FW_NORMAL,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        const auto oldFont = font ? SelectObject(dc, font) : nullptr;
        const auto background = SetBkMode(dc, TRANSPARENT);
        const auto colour = SetTextColor(dc, RGB(241, 231, 210));
        DrawTextW(dc, L"正在打开效果面板…", -1, &area, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SetTextColor(dc, colour);
        SetBkMode(dc, background);
        if (oldFont) SelectObject(dc, oldFont);
        if (font) DeleteObject(font);
    }
    static LRESULT CALLBACK slotProcedure(HWND window, UINT message, WPARAM w, LPARAM l)
    {
        if (const auto* current = waitFor(window))
        {
            if (message == WM_NCDESTROY) pendingEditors.erase(window);
            else if (message == WM_PARENTNOTIFY && LOWORD(w) == WM_DESTROY
                && reinterpret_cast<HWND>(l) == current->child)
            {
                pendingEditors.erase(window);
                InvalidateRect(window, nullptr, TRUE);
            }
            if (message == WM_SIZE) InvalidateRect(window, nullptr, TRUE);
            if (message == WM_PAINT)
            {
                PAINTSTRUCT paint{};
                const auto dc = BeginPaint(window, &paint);
                paintWait(window, dc);
                EndPaint(window, &paint);
                return 0;
            }
            if (message == WM_PRINTCLIENT) { paintWait(window, reinterpret_cast<HDC>(w)); return 0; }
        }
        return DefWindowProcW(window, message, w, l);
    }
    bool acceptsChild(uint64_t value, DWORD childPid) const
    {
        if (!host || !value || value > UINTPTR_MAX) return false;
        return directChild(host, reinterpret_cast<HWND>(static_cast<uintptr_t>(value)), childPid);
    }
    static bool directChild(HWND window, HWND child, DWORD childPid)
    {
        DWORD pid = 0;
        return IsWindow(child) && GetWindowThreadProcessId(child, &pid) && pid == childPid
            && GetParent(child) == window && (GetWindowLongPtrW(child, GWL_STYLE) & WS_CHILD)
            && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(child), GetWindowDpiAwarenessContext(window));
    }
    void setSlotVisible(bool visible)
    {
        // Test the slot's own style. A parked ancestor can hide the entire
        // tree even while this child is intentionally marked visible.
        if (host && bool(GetWindowLongPtrW(host, GWL_STYLE) & WS_VISIBLE) != visible)
            ShowWindow(host, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    }
public:
    // A retired authoring peer may leave its slot visible before the next
    // terminal-status poll. Never hide a slot that still owns any child,
    // including a hidden editor, or a recycled HWND with another identity.
    bool hideIfEmpty()
    {
        DWORD owner = 0;
        if (!host || nonce.isEmpty() || !IsWindow(host)
            || !GetWindowThreadProcessId(host, &owner) || owner != GetCurrentProcessId()
            || GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer()) != reinterpret_cast<HANDLE>(uintptr_t(1))
            || !IsWindowVisible(host) || GetWindow(host, GW_CHILD) != nullptr) return false;
        return SetWindowPos(host, nullptr, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOACTIVATE
            | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER) != FALSE;
    }
    // Presentation intent only. One nonce-bound property retains the latest
    // request while the child is busy; it never requests save/cancel or audio.
    uint64_t requestView(bool mixer, bool chooseFirstEffect = false)
    {
        DWORD owner = 0;
        if (!host || nonce.isEmpty() || !IsWindow(host)
            || !GetWindowThreadProcessId(host, &owner) || owner != GetCurrentProcessId()
            || !GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())
            || viewSequence >= (UINTPTR_MAX >> 2)) return 0;
        const auto token = viewSequence + 1;
        if (!SetPropW(host, ("AuraCabinetView-" + nonce).toWideCharPointer(),
            reinterpret_cast<HANDLE>((token << 2) | uintptr_t(mixer ? (chooseFirstEffect ? 3 : 2) : 1)))) return 0;
        viewSequence = token; return uint64_t(token);
    }
    bool reportedViewResult(uint64_t token, bool& accepted) const
    {
        if (!token || !host || !IsWindow(host) || !GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())) return false;
        const auto value = reinterpret_cast<uintptr_t>(GetPropW(host, ("AuraCabinetViewResult-" + nonce).toWideCharPointer()));
        const auto result = value & 3u;
        if (uint64_t(value >> 2) != token || (result != 1 && result != 2)) return false;
        accepted = result == 1; return true;
    }
    bool reportedView(bool& mixer) const
    {
        if (!host || !IsWindow(host) || !GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())) return false;
        const auto value = reinterpret_cast<uintptr_t>(GetPropW(host, ("AuraCabinetActualView-" + nonce).toWideCharPointer()));
        if (value != 1 && value != 2) return false;
        mixer = value == 2; return true;
    }
    bool requestUserExit()
    {
        return host && IsWindow(host) && GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())
            && SetPropW(host, ("AuraCabinetUserExit-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1)));
    }
    // One explicit Save intent for this exact slot. The child consumes it once
    // through RackView's ordinary validation; this never requests audio.
    bool requestUserSave()
    {
        DWORD owner = 0;
        if (!host || nonce.isEmpty() || !IsWindow(host)
            || !GetWindowThreadProcessId(host, &owner) || owner != GetCurrentProcessId()
            || !GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())
            || GetPropW(host, ("AuraCabinetUserSave-" + nonce).toWideCharPointer())
            || GetPropW(host, ("AuraCabinetParkedApply-" + nonce).toWideCharPointer())) return false;
        return SetPropW(host, ("AuraCabinetUserSave-" + nonce).toWideCharPointer(),
            reinterpret_cast<HANDLE>(uintptr_t(1))) != FALSE;
    }
    // Explicit System-page Apply only. Ordinary hidden Save remains refused
    // by the child; this separate one-shot never reveals or changes its view.
    bool requestParkedApply()
    {
        if (!ownsSlot() || IsWindowVisible(host)
            || GetPropW(host, ("AuraCabinetUserSave-" + nonce).toWideCharPointer())
            || GetPropW(host, ("AuraCabinetParkedApply-" + nonce).toWideCharPointer())) return false;
        RemovePropW(host, ("AuraCabinetParkedApplyResult-" + nonce).toWideCharPointer());
        return SetPropW(host, ("AuraCabinetParkedApply-" + nonce).toWideCharPointer(),
            reinterpret_cast<HANDLE>(uintptr_t(1))) != FALSE;
    }
    ParkedApplyResult takeParkedApplyResult()
    {
        if (!ownsSlot()) return ParkedApplyResult::none;
        const auto result = reinterpret_cast<uintptr_t>(RemovePropW(host, ("AuraCabinetParkedApplyResult-" + nonce).toWideCharPointer()));
        return result == uintptr_t(ParkedApplyResult::needsEditor) || result == uintptr_t(ParkedApplyResult::needsVisibleSave)
            ? ParkedApplyResult(result) : ParkedApplyResult::none;
    }
    void cancelParkedApply()
    {
        if (!ownsSlot()) return;
        RemovePropW(host, ("AuraCabinetParkedApply-" + nonce).toWideCharPointer());
        RemovePropW(host, ("AuraCabinetParkedApplyResult-" + nonce).toWideCharPointer());
    }
    bool requestFocus()
    { return host && SetPropW(host, ("AuraCabinetEnter-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1))); }
    // This is a navigation hint, not a control value. Scope it to the exact
    // accepted child, so closing a drawer cannot forward it to the next one.
    static uintptr_t faderKey(const juce::String& family, const juce::String& id, const juce::String& phrase = {})
    {
        auto address = family + ":" + id;
        if (phrase.isNotEmpty()) address << ":" << phrase;
        return uintptr_t(uint32_t(address.hashCode()));
    }
    bool requestFader(const control::EditorSurface& surface, DWORD pid, uintptr_t key) const
    {
        return key && ownsSlot() && accepts(surface, pid)
            && SetPropW(reinterpret_cast<HWND>(uintptr_t(surface.hwnd)), ("AuraRackFader-" + nonce).toWideCharPointer(),
                        reinterpret_cast<HANDLE>(key));
    }
    // A meter detour or quick fold may keep exactly the last accepted native peer.
    // The worker still acknowledges an ordinary close with an empty surface.
    static juce::String inspectionKey(const juce::String& token)
    { return "AuraRackInspect-" + token; }
    void keepForInspection(const control::EditorSurface& surface, DWORD pid)
    {
        if (ownsSlot() && !(GetWindowLongPtrW(host, GWL_STYLE) & WS_VISIBLE) && accepts(surface, pid))
            inspectionChild = SetPropW(host, inspectionKey(nonce).toWideCharPointer(),
                                       reinterpret_cast<HANDLE>(uintptr_t(surface.hwnd))) ? surface.hwnd : 0;
    }
    bool holdsInspection() const noexcept { return inspectionChild != 0; }
    uint64_t heldInspectionChild() const noexcept { return inspectionChild; }
    bool parkedChildReady(uint64_t child, DWORD pid) const
    {
        const auto window = reinterpret_cast<HWND>(uintptr_t(child));
        return child && child == inspectionChild && ownsSlot() && acceptsChild(child, pid)
            && GetPropW(host, inspectionKey(nonce).toWideCharPointer()) == window
            && !IsWindowEnabled(window) && !(GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE);
    }
    void endInspection()
    {
        if (!holdsInspection()) return;
        if (ownsSlot()) RemovePropW(host, inspectionKey(nonce).toWideCharPointer());
        inspectionChild = 0;
    }
    bool takeFocusReturn()
    { return host && RemovePropW(host, ("AuraCabinetReturn-" + nonce).toWideCharPointer()) != nullptr; }
    int takeWorkspaceRequest()
    {
        if (!host || !IsWindow(host) || !GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())) return 0;
        const auto value = reinterpret_cast<uintptr_t>(RemovePropW(host, ("AuraCabinetNavigate-" + nonce).toWideCharPointer()));
        return value >= 1 && value <= 3 ? int(value) : 0;
    }
    void clear()
    {
        endInspection();
        if (host)
        {
            const auto property = "AuraCabinetHost-" + nonce;
            // Its outer peer may already have destroyed this child. Never
            // destroy a subsequently recycled HWND with another slot identity.
            if (IsWindow(host) && GetPropW(host, property.toWideCharPointer()))
            {
                RemovePropW(host, ("AuraCabinetNavigate-" + nonce).toWideCharPointer());
                RemovePropW(host, ("AuraCabinetUserSave-" + nonce).toWideCharPointer());
                RemovePropW(host, ("AuraCabinetHome-" + nonce).toWideCharPointer());
                RemovePropW(host, ("AuraCabinetParkedApply-" + nonce).toWideCharPointer());
                RemovePropW(host, ("AuraCabinetParkedApplyResult-" + nonce).toWideCharPointer());
                RemovePropW(host, property.toWideCharPointer()); DestroyWindow(host);
            }
            host = nullptr;
        }
        nonce.clear(); viewSequence = 0; placedBounds.reset();
    }
    bool exists() const noexcept { return host != nullptr; }
private:
    bool ownsSlot() const
    {
        DWORD owner = 0;
        return host && nonce.isNotEmpty() && IsWindow(host) && GetWindowThreadProcessId(host, &owner)
            && owner == GetCurrentProcessId()
            && GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer()) == reinterpret_cast<HANDLE>(uintptr_t(1));
    }
    HWND host = nullptr;
    juce::String nonce;
    uint64_t inspectionChild = 0;
    uintptr_t viewSequence = 0;
    std::optional<juce::Rectangle<int>> placedBounds;
};
}
