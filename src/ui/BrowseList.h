#pragma once
#include "ViewportTravel.h"

namespace aura
{
// Keep JUCE's virtual rows, focus, keyboard and accessibility. Its private
// ListViewport normally consumes every wheel detent as an instant jump.
// Let those events bubble to this list and keep a real, draggable thumb.
class BrowseList final : public juce::ListBox,
                         private juce::ComponentListener,
                         private juce::ScrollBar::Listener
{
    struct Rail final : juce::ScrollBar
    {
        Rail() : juce::ScrollBar(true) {}
        void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
        {
            juce::Component::mouseWheelMove(event, wheel);
        }
    };
    struct Interrupt final : juce::MouseListener
    {
        explicit Interrupt(hifi::ViewportTravel& driver) : travel(driver) {}
        void mouseDown(const juce::MouseEvent&) override { travel.cancel(); }
        hifi::ViewportTravel& travel;
    };
public:
    BrowseList()
    {
        auto& view = *getViewport();
        view.setScrollBarsShown(false, false, false, false);
        view.getViewedComponent()->addComponentListener(this);
        rail.setTitle(juce::String::fromUTF8("滚动列表"));
        rail.setMouseCursor(juce::MouseCursor::UpDownResizeCursor);
        rail.setAutoHide(false);
        rail.addListener(this);
        addChildComponent(rail);
        addMouseListener(&interrupt, true);
    }
    ~BrowseList() override
    {
        removeMouseListener(&interrupt);
        getViewport()->getViewedComponent()->removeComponentListener(this);
        rail.removeListener(this);
    }
    void resetTravel(bool draggableRows)
    {
        travel.cancel();
        // A one-press starter button owns its drag. Plain catalogue rows
        // may scroll without selecting an effect under the release point.
        allowDrag = draggableRows;
        fitRail();
    }
    void stopTravel() { travel.cancel(); }
    bool motionActive() const noexcept { return travel.active(); }
    void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
    {
        if (!travel.wheel(wheel, event.mods, float(getRowHeight()) * 14.f))
            juce::Component::mouseWheelMove(event, wheel);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        travel.cancel();
        return juce::ListBox::keyPressed(key);
    }
    void resized() override
    {
        travel.cancel();
        juce::ListBox::resized();
        fitRail();
    }
    void visibilityChanged() override
    {
        if (!isVisible()) travel.cancel();
        juce::ListBox::visibilityChanged();
    }
private:
    void componentMovedOrResized(juce::Component&, bool, bool sizeChanged) override
    {
        if (arranging) return;
        if (!travel.writing() || sizeChanged) travel.cancel();
        if (sizeChanged) fitRail();
        else sync();
    }
    void scrollBarMoved(juce::ScrollBar*, double position) override
    {
        travel.cancel();
        getViewport()->setViewPosition(0, juce::roundToInt(position));
    }
    void fitRail()
    {
        if (arranging) return;
        const juce::ScopedValueSetter<bool> guard(arranging, true);
        auto& view = *getViewport();
        auto room = getLocalBounds().reduced(getOutlineThickness());
        const int total = view.getViewedComponent()->getHeight();
        const bool scroll = !room.isEmpty() && total > room.getHeight();
        using Drag = juce::Viewport::ScrollOnDragMode;
        view.setScrollOnDragMode(scroll && allowDrag ? Drag::all : Drag::never);
        rail.setVisible(scroll);
        if (scroll)
        {
            rail.setBounds(room.removeFromRight(14));
            rail.setRangeLimits(0., total, juce::dontSendNotification);
            rail.setSingleStepSize(getRowHeight());
        }
        view.setBounds(room);
        sync();
    }
    void sync()
    {
        if (rail.isVisible())
            rail.setCurrentRange(getViewport()->getViewPositionY(), getViewport()->getViewHeight(),
                                 juce::dontSendNotification);
    }
    hifi::ViewportTravel travel{*getViewport()};
    Interrupt interrupt{travel};
    Rail rail;
    bool arranging = false, allowDrag = true;
};
} // namespace aura
