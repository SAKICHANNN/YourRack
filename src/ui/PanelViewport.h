#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <optional>

namespace aura
{
// Only the host's exposed metal is a handle. A plugin may use every
// point of its own editor, including apparently blank pixels and wheels.
class PanelViewport final : public juce::Viewport, private juce::Timer
{
    struct RailLook final : juce::LookAndFeel_V4
    {
        void drawScrollbar(juce::Graphics& g, juce::ScrollBar& bar, int x, int y, int w, int h,
                           bool vertical, int start, int span, bool over, bool held) override
        {
            g.fillAll(juce::Colour(0xff080909));
            if (span < 2 || w < 2 || h < 2) return;
            const auto track = juce::Rectangle<int>(x, y, w, h);
            auto handle = (vertical ? track.withY(start).withHeight(span) : track.withX(start).withWidth(span))
                              .toFloat().reduced(1.f);
            const auto lit = (over || held || bar.hasKeyboardFocus(false)) && bar.isEnabled();
            const auto base = held ? juce::Colour(0xffcb9865) : lit ? juce::Colour(0xffc4b293) : juce::Colour(0xff888783);
            const auto a = handle.getTopLeft(), b = vertical ? handle.getTopRight() : handle.getBottomLeft();
            juce::ColourGradient satin(base.darker(.48f), a, base.darker(.58f), b, false);
            satin.addColour(.22, base.brighter(.27f));
            satin.addColour(.65, base);
            g.setGradientFill(satin);
            g.fillRoundedRectangle(handle, 3.f);
            if (span < 20) return;
            for (int offset : {-3, 0, 3})
            {
                auto cut = vertical ? handle.withHeight(1.f).withCentre(handle.getCentre().translated(0.f, float(offset))).reduced(2.f, 0)
                                    : handle.withWidth(1.f).withCentre(handle.getCentre().translated(float(offset), 0.f)).reduced(0, 2.f);
                g.setColour(juce::Colours::black.withAlpha(.75f)); g.fillRect(cut);
                g.setColour(juce::Colours::white.withAlpha(.37f));
                g.fillRect(cut.translated(vertical ? 0.f : 1.f, vertical ? 1.f : 0.f));
            }
        }
    };
    struct Rail final : juce::ScrollBar, juce::SettableTooltipClient
    {
        PanelViewport& owner;
        Rail(PanelViewport& parent, bool vertical) : ScrollBar(vertical), owner(parent)
        {
            setMouseCursor(vertical ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::LeftRightResizeCursor);
            setTitle(juce::String::fromUTF8(vertical ? "上下移动面板" : "左右移动面板"));
            setTooltip(juce::String::fromUTF8("拖动或滚轮移动面板"));
            setLookAndFeel(&owner.railLook.get());
        }
        ~Rail() override { setLookAndFeel(nullptr); }
        void mouseDown(const juce::MouseEvent& e) override
        {
            owner.cancelMotion();
            juce::ScrollBar::mouseDown(e);
        }
        void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
        {
            owner.moveWheel(e, wheel, !isVertical());
        }
    };
public:
    PanelViewport()
    {
        recreateScrollbars();
        setScrollBarThickness(14);
        setScrollOnDragMode(ScrollOnDragMode::never);
        setScrollBarsShown(true, true);
    }
    ~PanelViewport() override
    {
        stopTimer();
        if (grip) grip->removeMouseListener(this);
        // Base-owned scrollbars outlive the shared look pointer.
        getVerticalScrollBar().setLookAndFeel(nullptr);
        getHorizontalScrollBar().setLookAndFeel(nullptr);
    }
    void useBlankMetal(juce::Component& component)
    {
        if (grip.getComponent() == &component) return;
        cancelMotion();
        if (grip)
        {
            grip->removeMouseListener(this);
            grip->setMouseCursor(juce::MouseCursor::NormalCursor);
        }
        gripEnabled = false;
        grip = &component;
        grip->addMouseListener(this, false);
        updatePointer();
    }
    void paintGrip(juce::Graphics& g, juce::Rectangle<int> ear) const
    {
        if (!gripEnabled || ear.getWidth() < 36 || ear.getHeight() < 104 || !limit().y) return;
        const auto p = ear.getCentre().toFloat();
        const float span = juce::jmin(14.f, ear.getWidth() * .28f);
        for (int row = -2; row <= 2; ++row)
        {
            const float y = p.y + 4.f * row;
            g.setColour(juce::Colours::white.withAlpha(.16f)); g.fillRect(p.x - span, y, 2.f * span, 1.f);
            g.setColour(juce::Colours::black.withAlpha(.65f)); g.fillRect(p.x - span, y - 1.f, 2.f * span, 1.f);
        }
        g.setColour(juce::Colour(0xffc09c75));
        for (float direction : {-1.f, 1.f})
        {
            const float y = p.y + direction * 15.f;
            for (float side : {-1.f, 1.f})
                g.drawLine(p.x, y + 3 * direction, p.x + side * 4.f, y, 1.f);
        }
    }
    void mouseDown(const juce::MouseEvent& e) override
    {
        cancelMotion();
        if (!fromGrip(e)) { juce::Viewport::mouseDown(e); return; }
        if (allowed() && !limit().isOrigin() && e.mods.isLeftButtonDown() && !e.mods.isPopupMenu())
            drag = Drag{e.getScreenPosition(), getViewPosition()};
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (drag && fromGrip(e) && allowed())
            moveTo(drag->origin + drag->pointer - e.getScreenPosition());
    }
    void mouseUp(const juce::MouseEvent& e) override
    {
        mouseDrag(e);
        drag.reset();
    }
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        // Board wheels bubble up inside a draft. The running plugin has
        // its grip outside the viewport and sends only the listener event.
        if (fromGrip(e))
        {
            if (e.eventComponent == this || !isParentOf(grip.getComponent()))
                moveWheel(e, wheel, false);
            return;
        }
        juce::Viewport::mouseWheelMove(e, wheel);
    }
    void visibleAreaChanged(const juce::Rectangle<int>&) override
    {
        if (!moving) cancelMotion();
        updatePointer();
    }
    void enablementChanged() override
    {
        if (!isEnabled()) cancelMotion();
        updatePointer();
    }
private:
    void cancelMotion()
    {
        stopTimer();
        drag.reset();
        fraction = {};
    }
    juce::ScrollBar* createScrollBarComponent(bool vertical) override { return new Rail(*this, vertical); }
    bool fromGrip(const juce::MouseEvent& e) const { return grip && e.originalComponent == grip.getComponent(); }
    bool allowed() const { return getViewedComponent() && isEnabled() && isShowing() && !isCurrentlyBlockedByAnotherModalComponent(); }
    juce::Point<int> limit() const
    {
        if (auto* editor = getViewedComponent())
            return {juce::jmax(0, editor->getWidth() - getViewWidth()), juce::jmax(0, editor->getHeight() - getViewHeight())};
        return {};
    }
    void updatePointer()
    {
        const bool enabled = isEnabled() && !limit().isOrigin();
        if (grip && enabled != gripEnabled)
        {
            gripEnabled = enabled;
            grip->repaint();
            grip->setMouseCursor(enabled ? juce::MouseCursor::DraggingHandCursor : juce::MouseCursor::NormalCursor);
        }
    }
    void moveWheel(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel, bool horizontal)
    {
        if (!allowed() || drag || e.mods.isCtrlDown() || e.mods.isCommandDown() || e.mods.isAltDown()) return;
        const auto edge = limit();
        if (edge.isOrigin()) return;
        const bool sideways = edge.x && (horizontal || e.mods.isShiftDown() || !edge.y);
        auto dx = wheel.deltaX, dy = wheel.deltaY;
        if (sideways) { if (dx == 0) dx = dy; dy = 0; }
        if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0 && dy == 0)) return;
        const auto origin = getViewPosition();
        // Windows also delivers fine deltas as ordinary wheel events.
        // Preserve subpixel travel and let a finger take over where the
        // panel actually is, even in the middle of a wheel animation.
        const bool direct = wheel.isSmooth || wheel.isInertial || juce::jmax(std::abs(dx), std::abs(dy)) <= .0625f;
        const auto advance = [&](int here, int target, int bound, float delta, float& remainder)
        {
            const auto step = -juce::jlimit(-1.f, 1.f, delta) * 320.f;
            const bool carry = !direct && isTimerRunning() && (target - here) * step > 0;
            const auto pos = juce::jlimit(0.f, float(bound), (carry ? target : here) + step + (direct ? remainder : 0.f));
            const int rounded = juce::roundToInt(pos);
            remainder = direct ? pos - rounded : 0.f;
            return rounded;
        };
        const juce::Point<int> next {advance(origin.x, end.x, edge.x, dx, fraction.x),
                                     advance(origin.y, end.y, edge.y, dy, fraction.y)};
        if (!direct && isTimerRunning() && end == next) return;
        stopTimer();
        if (next == origin) return;
        // A trackpad already supplies momentum. Mouse notches get immediate
        // feedback followed by a short ease-out, with no idle callback.
        if (direct) { moveTo(next); return; }
        end = next;
        begin = origin + (end - origin) / 4;
        started = juce::Time::getMillisecondCounterHiRes();
        moveTo(begin);
        startTimerHz(90);
    }
    void moveTo(juce::Point<int> position)
    {
        const juce::ScopedValueSetter<bool> guard(moving, true);
        setViewPosition(position);
    }
    void timerCallback() override
    {
        if (!allowed()) { cancelMotion(); return; }
        const auto u = juce::jlimit(0., 1., 1. - (juce::Time::getMillisecondCounterHiRes() - started) / 125.);
        const auto delta = (begin - end).toDouble() * (u * u * u);
        const auto next = end + delta.roundToInt();
        if (next == end) stopTimer();
        if (next != getViewPosition()) moveTo(next);
    }
    struct Drag { juce::Point<int> pointer, origin; };
    juce::SharedResourcePointer<RailLook> railLook;
    juce::Component::SafePointer<juce::Component> grip;
    std::optional<Drag> drag;
    juce::Point<int> begin, end;
    juce::Point<float> fraction;
    double started = 0;
    bool moving = false, gripEnabled = false;
};
} // namespace aura
