#pragma once
#include "ControlMotion.h"
#include <cmath>

namespace aura::hifi
{
// One cursor for a real JUCE viewport. Only coarse wheel notches ease.
// Touchpads already send a trajectory. Moving a scrollbar, focusing a
// row, dragging or reflowing content always supersedes pending travel.
class ViewportTravel final : private juce::Timer
{
public:
    explicit ViewportTravel(juce::Viewport& target) : view(target) {}
    ~ViewportTravel() override { stopTimer(); display.reset(); }

    bool active() const noexcept { return playing; }
    bool writing() const noexcept { return placing; }
    void cancel()
    {
        playing = false;
        fraction = {};
        if (!onDisplay) release();
    }
    bool wheel(const juce::MouseWheelDetails& motion, juce::ModifierKeys mods, float extent, bool sideways = false)
    {
        if (mods.isCtrlDown() || mods.isCommandDown() || mods.isAltDown() || !available()) return false;
        if (!(extent > 0) || !std::isfinite(extent)) return false;
        const auto edge = limits();
        if (edge.isOrigin()) { cancel(); return false; }
        float dx = motion.deltaX, dy = motion.deltaY;
        if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
        if (edge.x && (sideways || mods.isShiftDown() || !edge.y))
        {
            if (!dx) dx = dy;
            dy = 0;
        }
        if (!edge.x) dx = 0;
        if (!edge.y) dy = 0;
        if (!dx && !dy) return false;
        const auto here = view.getViewPosition();
        if (here != last || limit != edge) cancel();
        limit = edge;
        const bool precise = motion.isSmooth || motion.isInertial || juce::jmax(std::abs(dx), std::abs(dy)) <= .0625f;
        const bool direct = precise || !ControlMotion::allowed();
        const auto shift = [&](int origin, int target, float delta, int max, float& residual) {
            const auto step = -juce::jlimit(-1.f, 1.f, delta) * extent;
            const bool carry = !direct && playing && (target - origin) * step > 0.f;
            const auto value = juce::jlimit(0.f, float(max), float(carry ? target : origin) + step + (precise ? residual : 0.f));
            const auto rounded = juce::roundToInt(value);
            residual = precise ? value - float(rounded) : 0.f;
            return rounded;
        };
        const juce::Point<int> next { shift(here.x, end.x, dx, edge.x, fraction.x),
                                      shift(here.y, end.y, dy, edge.y, fraction.y) };
        return startTowards(here, next, direct);
    }

    // A navigation key can ask for an exact stop. Repeated presses
    // accumulate at the requested slot; a reversal uses the visible one.
    juce::Point<int> destination() const noexcept { return playing ? end : view.getViewPosition(); }
    bool scrollTo(juce::Point<int> next)
    {
        if (!available()) return false;
        limit = limits();
        fraction = {};
        next.x = juce::jlimit(0, limit.x, next.x);
        next.y = juce::jlimit(0, limit.y, next.y);
        return startTowards(view.getViewPosition(), next, !ControlMotion::allowed());
    }

private:
    bool startTowards(juce::Point<int> here, juce::Point<int> next, bool direct)
    {
        if (playing && !direct && next == end) return true;
        end = next;
        last = here;
        if (direct || next == here)
        {
            playing = false;
            if (!onDisplay) release();
            if (next != here) place(next);
            return true;
        }
        // Give the very first input frame a small visible displacement.
        // Retarget from that displayed position, even on a rapid reversal.
        const auto pickup = [](int distance)
        {
            if (distance == 0) return 0;
            return (distance > 0 ? 1 : -1) * juce::jmax(1, std::abs(distance) / 8);
        };
        start = here + juce::Point<int>(pickup(next.x - here.x), pickup(next.y - here.y));
        travel.set(0.f);
        travel.headTo(1.f, juce::Time::getMillisecondCounterHiRes(), 148.);
        playing = start != end;
        if (playing) arm();
        else if (!onDisplay) release();
        place(start);
        return true;
    }

    bool available() const
    {
        return view.getViewedComponent() && view.isEnabled() && view.isShowing()
            && !view.isCurrentlyBlockedByAnotherModalComponent() && !view.isCurrentlyScrollingOnDrag();
    }
    juce::Point<int> limits() const
    {
        if (const auto* content = view.getViewedComponent())
            return {juce::jmax(0, content->getWidth() - view.getViewWidth()),
                    juce::jmax(0, content->getHeight() - view.getViewHeight())};
        return {};
    }
    void place(juce::Point<int> position)
    {
        last = position;
        const juce::ScopedValueSetter<bool> guard(placing, true);
        view.setViewPosition(position);
    }
    void arm()
    {
        if (!isTimerRunning()) startTimerHz(60);
        if (display || !view.getPeer()) return;
        lastDisplay = 0;
        display = std::make_unique<juce::VBlankAttachment>(&view, [this]
        {
            if (!playing) return;
            const juce::ScopedValueSetter<bool> guard(onDisplay, true);
            lastDisplay = juce::Time::getMillisecondCounterHiRes();
            advance(lastDisplay);
        });
    }
    void release()
    {
        stopTimer();
        display.reset();
    }
    void timerCallback() override
    {
        const auto now = juce::Time::getMillisecondCounterHiRes();
        // A private desktop or a sleeping display can miss refresh events.
        if (playing && (!display || now - lastDisplay > 45.)) advance(now);
        if (!playing && !onDisplay) release();
    }
    void advance(double now)
    {
        if (!available() || last != view.getViewPosition() || limit != limits()) { cancel(); return; }
        const auto point = start + ((end - start).toFloat() * travel.at(now)).roundToInt();
        playing = point != end;
        if (point != last) place(point);
    }

    juce::Viewport& view;
    ControlMotion::Travel travel;
    std::unique_ptr<juce::VBlankAttachment> display;
    juce::Point<int> start, end, last, limit;
    juce::Point<float> fraction;
    double lastDisplay = 0;
    bool playing = false, onDisplay = false, placing = false;
};
}
