#pragma once
#include <juce_gui_basics/juce_gui_basics.h>

namespace aura
{
// The desk, its drawer and a built-in editor may share a single native
// window. JUCE asks each TooltipWindow about the last hovered component
// on that peer, even when the component moved after the last mouse event.
class PanelTooltip final : private juce::ComponentListener
{
public:
    PanelTooltip(juce::Component* panel, int delay) : host(*panel), delayMs(delay)
    {
        host.getProperties().set(hostKey(), true);
        host.addComponentListener(this);
        refresh();
    }

    ~PanelTooltip() override
    {
        host.removeComponentListener(this);
        host.getProperties().remove(hostKey());
    }

    void displayTip(juce::Point<int> screen, const juce::String& message)
    {
        if (!isOutermost()) return;
        if (!window) window = std::make_unique<Window>(*this);
        window->displayTip(screen, message);
    }

    void hideTip() { if (window) window->hideTip(); }
    bool isVisible() const { return window && window->isVisible(); }

    bool ownsHover(juce::Component& control, juce::Point<float> windowPoint) const
    {
        return isOutermost() && (&control == &host || host.isParentOf(&control))
            && host.getTopLevelComponent()->getComponentAt(windowPoint) == &control;
    }

private:
    struct Window final : juce::TooltipWindow
    {
        explicit Window(PanelTooltip& panel)
            : juce::TooltipWindow(&panel.host, panel.delayMs), owner(panel)
        {
            setBufferedToImage(true);
            setInterceptsMouseClicks(false, false);
        }

        juce::String getTipFor(juce::Component& control) override
        {
            if (!control.isShowing() || juce::Time::getMillisecondCounter() - owner.lastMove < 220u) return {};
            const auto screen = juce::Desktop::getInstance().getMainMouseSource().getScreenPosition();
            const auto local = control.getTopLevelComponent()->getLocalPoint(nullptr, screen);
            if (!owner.ownsHover(control, local)) return {};
            return juce::TooltipWindow::getTipFor(control);
        }

        PanelTooltip& owner;
    };

    static const juce::Identifier& hostKey()
    {
        static const juce::Identifier key("yourRackTooltipHost");
        return key;
    }

    bool isOutermost() const
    {
        for (auto* p = host.getParentComponent(); p; p = p->getParentComponent())
            if (p->getProperties().contains(hostKey())) return false;
        return true;
    }

    // A nested panel needs neither a global mouse listener nor its own
    // polling timer. A detached editor becomes its own host automatically.
    void refresh()
    {
        if (!host.isVisible() || !host.getPeer() || !isOutermost()) window.reset();
        else if (!window) window = std::make_unique<Window>(*this);
        else hideTip();
    }

    void componentParentHierarchyChanged(juce::Component&) override { refresh(); }
    void componentVisibilityChanged(juce::Component&) override { refresh(); }

    void componentMovedOrResized(juce::Component&, bool, bool) override
    {
        lastMove = juce::Time::getMillisecondCounter();
        hideTip();
    }

    juce::Component& host;
    const int delayMs;
    juce::uint32 lastMove = 0;
    std::unique_ptr<Window> window;

    JUCE_DECLARE_NON_COPYABLE(PanelTooltip)
};
}
