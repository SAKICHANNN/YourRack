#pragma once
#include <juce_gui_extra/juce_gui_extra.h>
#include <algorithm>
#include <vector>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace aura
{
// JUCE clips its own painting, but HWNDComponent's child window bypasses that
// clip. Keep the JUCE-owned native bridge inside every ancestor's client area.
// Message-thread only; vendor dimensions and HWND parenting remain JUCE-owned.
class NativeHwndViewportClip final : private juce::ComponentListener,
                                     private juce::AsyncUpdater
{
public:
    ~NativeHwndViewportClip() override { detach(); }
    void attach(juce::Component& editor)
    {
        detach(); root = &editor; rebuild();
    }
    void detach()
    {
        cancelPendingUpdate();
        for (auto& component : watched) if (component) component->removeComponentListener(this);
        watched.clear(); bridges.clear(); root = nullptr;
        // Successful SetWindowRgn transfers ownership to Windows. Leave the
        // last clip in place during vendor teardown; HWND destruction frees it.
    }
private:
    using Weak = juce::Component::SafePointer<juce::Component>;
    struct Bridge
    {
        Weak component;
        void* window = nullptr;
        juce::Rectangle<int> clip;
        bool applied = false;
    };
    void watch(juce::Component& component)
    {
        if (std::any_of(watched.begin(), watched.end(), [&](const Weak& w) { return w == &component; })) return;
        watched.emplace_back(&component); component.addComponentListener(this);
    }
    void visit(juce::Component& component)
    {
        watch(component);
#if JUCE_WINDOWS
        if (dynamic_cast<juce::HWNDComponent*>(&component)) bridges.push_back({ &component });
#endif
        for (int i = 0; i < component.getNumChildComponents(); ++i) visit(*component.getChildComponent(i));
    }
    void rebuild()
    {
        if (updating) { triggerAsyncUpdate(); return; }
        for (auto& component : watched) if (component) component->removeComponentListener(this);
        watched.clear(); bridges.clear();
        if (!root) return;
        visit(*root);
        for (auto* ancestor = root->getParentComponent(); ancestor; ancestor = ancestor->getParentComponent()) watch(*ancestor);
        apply();
    }
    void apply()
    {
#if JUCE_WINDOWS
        if (updating) { triggerAsyncUpdate(); return; }
        juce::ScopedValueSetter<bool> guard(updating, true);
        for (auto& bridge : bridges)
        {
            auto* component = dynamic_cast<juce::HWNDComponent*>(bridge.component.getComponent());
            if (!component) continue;
            auto hwnd = static_cast<HWND>(component->getHWND());
            auto* peer = component->getPeer();
            DWORD pid = 0;
            if (!hwnd || !IsWindow(hwnd) || !peer
                || !GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId()
                || GetParent(hwnd) != static_cast<HWND>(peer->getNativeHandle())) continue;
            auto visible = component->getLocalBounds();
            if (!component->isShowing()) visible = {};
            else for (auto* ancestor = component->getParentComponent(); ancestor; ancestor = ancestor->getParentComponent())
                visible = visible.getIntersection(component->getLocalArea(ancestor, ancestor->getLocalBounds()));
            const auto scale = peer->getPlatformScaleFactor();
            // Use the same physical placement conversion as HWNDComponent.
            const auto nativeBounds = (peer->getAreaCoveredBy(*component).toFloat() * scale).getSmallestIntegerContainer();
            auto clip = visible.isEmpty() ? juce::Rectangle<int>()
                : (peer->getComponent().getLocalArea(component, visible).toFloat() * scale).getSmallestIntegerContainer()
                    .translated(-nativeBounds.getX(), -nativeBounds.getY())
                    .getIntersection(juce::Rectangle<int>(nativeBounds.getWidth(), nativeBounds.getHeight()));
            if (bridge.applied && bridge.window == hwnd && bridge.clip == clip) continue;
            auto region = CreateRectRgn(clip.getX(), clip.getY(), clip.getRight(), clip.getBottom());
            if (!region) continue;
            if (!SetWindowRgn(hwnd, region, TRUE)) { DeleteObject(region); continue; }
            bridge.window = hwnd; bridge.clip = clip; bridge.applied = true;
        }
#endif
    }
    void handleAsyncUpdate() override { rebuild(); }
    void componentMovedOrResized(juce::Component&, bool, bool) override { apply(); }
    void componentVisibilityChanged(juce::Component&) override { apply(); }
    void componentParentHierarchyChanged(juce::Component&) override { apply(); triggerAsyncUpdate(); }
    void componentChildrenChanged(juce::Component&) override { triggerAsyncUpdate(); }
    void componentBeingDeleted(juce::Component& component) override
    {
        // Do not traverse a hierarchy while its destructor is in progress.
        if (root == &component) root = nullptr;
        for (auto& w : watched) if (w == &component) w = nullptr;
        for (auto& b : bridges) if (b.component == &component) b.component = nullptr;
        triggerAsyncUpdate();
    }
    Weak root;
    std::vector<Weak> watched;
    std::vector<Bridge> bridges;
    bool updating = false;
};
}
