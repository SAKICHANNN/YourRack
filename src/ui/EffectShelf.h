#pragma once
#include "HifiLookAndFeel.h"
#include "ViewportTravel.h"

namespace aura
{
// A tray of real, independently addressable machine keys. Only the tray
// travels. Find and Add stay on the fixed panel, outside its clip.
class EffectShelf final : public juce::Component
{
public:
    EffectShelf() : travel(view)
    {
        setComponentID("programme-shelf");
        view.setComponentID("programme-window");
        view.setScrollBarsShown(false, false, false, false);
        view.setScrollOnDragMode(juce::Viewport::ScrollOnDragMode::never);
        view.setWantsKeyboardFocus(false);
        view.setViewedComponent(&strip, false);
        view.moved = [this] { updateEnds(); };
        strip.addMouseListener(this, true);
        addAndMakeVisible(view);
        addAndMakeVisible(previous);
        addAndMakeVisible(next);
        previous.onClick = [this] { step(-1); };
        next.onClick = [this] { step(1); };
    }
    ~EffectShelf() override
    {
        travel.cancel();
        strip.removeMouseListener(this);
        view.moved = {};
        view.setViewedComponent(nullptr, false);
    }

    // Called only when there are hidden slots. Reflow preserves the
    // first visible machine or the end stop, never a raw pixel offset.
    void arrange(juce::Rectangle<int> area, int total)
    {
        const auto here = view.getViewPositionX();
        const bool atEnd = limit() > 0 && here == limit();
        const int anchor = firstSlot();
        stop();
        setBounds(area);
        const int ear = juce::jlimit(18, 28, (getWidth() - 106) / 2);
        const int space = getWidth() - ear * 2;
        const int visibleSlots = juce::jmax(1, (space + gap) / (106 + gap));
        pitch = (space + gap) / visibleSlots;
        const int window = visibleSlots * pitch - gap;
        previous.setBounds(0, 0, ear - 2, getHeight());
        next.setBounds(getWidth() - ear + 2, 0, ear - 2, getHeight());
        view.setBounds((getWidth()-window)/2, 0, window, getHeight());
        strip.setSize(total * pitch - gap, getHeight());
        view.setViewPosition(atEnd ? limit() : anchor * pitch, 0);
        updateEnds();
    }
    static int lookupWidth(int width) noexcept { return width >= 394 ? 110 : 36; }
    int keyWidth() const noexcept { return pitch - gap; }
    int firstSlot() const { return pitch > 0 ? juce::roundToInt(float(view.getViewPositionX()) / float(pitch)) : 0; }
    bool includes(const juce::Component& key) const
    {
        if (key.getParentComponent() != &strip || pitch <= 0) return false;
        const int left = (key.getX() / pitch) * pitch;
        const auto visible = view.getViewArea();
        return left >= visible.getX() && left + keyWidth() <= visible.getRight();
    }
    void startAt(const juce::Component& key)
    {
        if (key.getParentComponent() == &strip) view.setViewPosition(key.getX(), 0);
    }
    void place(juce::Component& key, int index, juce::Component* power = nullptr, int switchWidth = 0)
    {
        const auto fit = [this](juce::Component& contact, juce::Rectangle<int> area)
        {
            if (contact.getParentComponent() != &strip) strip.addAndMakeVisible(contact);
            contact.setBounds(area);
            if (contact.hasKeyboardFocus(false)) reveal(contact);
        };
        juce::Rectangle<int> box(index * pitch, 0, keyWidth(), getHeight());
        auto toggle = box.removeFromRight(switchWidth);
        fit(key, box);
        if (power) fit(*power, toggle);
    }
    void reveal(juce::Component& key)
    {
        if (key.getParentComponent() != &strip || pitch <= 0) return;
        stop();
        const int x = (key.getX() / pitch) * pitch;
        if (x < view.getViewPositionX()) view.setViewPosition(x, 0);
        else if (x + keyWidth() > view.getViewArea().getRight())
            view.setViewPosition(x + keyWidth() - view.getViewWidth(), 0);
    }
    bool navigate(juce::Component& key, const juce::KeyPress& press)
    {
        if (press.getModifiers().isAnyModifierKeyDown() || !ready()) return false;
        if (key.getParentComponent() != &strip) return false;
        const int last = (strip.getWidth() + gap) / pitch - 1;
        int i = key.getX() / pitch;
        if (press.isKeyCode(juce::KeyPress::leftKey)) --i;
        else if (press.isKeyCode(juce::KeyPress::rightKey)) ++i;
        else if (press.isKeyCode(juce::KeyPress::homeKey)) i = 0;
        else if (press.isKeyCode(juce::KeyPress::endKey)) i = last;
        else return false;
        // Stay on the same contact. Moving between names must never
        // leave Space aimed at the neighbouring bypass switch.
        const int x = juce::jlimit(0, last, i) * pitch + key.getX() % pitch;
        for (auto* target : strip.getChildren())
            if (target->getX() == x && target->isEnabled())
            {
                reveal(*target);
                target->grabKeyboardFocus();
                break;
            }
        return true;
    }
    void visibilityChanged() override { if (!isShowing()) stop(); }
    void enablementChanged() override { if (!isEnabled()) stop(); }
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        // The strip also reports descendant presses to this listener.
        // Only the wheel event bubbling through the viewport should move it.
        if (e.eventComponent != this || held || !ready() || e.mods.isAnyMouseButtonDown()
            || e.mods.isCtrlDown() || e.mods.isAltDown() || e.mods.isCommandDown()) return;
        const auto delta = std::abs(wheel.deltaX) > std::abs(wheel.deltaY) ? wheel.deltaX : wheel.deltaY;
        if (!std::isfinite(delta) || delta == 0.f) return;
        if (wheel.isSmooth || wheel.isInertial || std::abs(delta) <= .0625f)
            travel.wheel(wheel, e.mods, 3.f * float(pitch), true);
        else step(delta < 0 ? 1 : -1);
    }
private:
    struct Window final : juce::Viewport
    {
        std::function<void()> moved;
        void visibleAreaChanged(const juce::Rectangle<int>&) override { if (moved) moved(); }
    };
    struct Arrow final : juce::Button
    {
        explicit Arrow(bool after)
          : juce::Button(juce::String::fromUTF8(after ? "后一个效果" : "前一个效果")), direction(after ? 1.f : -1.f)
        {
            setComponentID(after ? "programme-next" : "programme-previous");
            setTitle(getButtonText());
            setTooltip(getButtonText() + juce::String::fromUTF8("  ·  也可拖动或滚轮浏览"));
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto pose = hifi::controlPose(*this, over, down);
            const auto area = getLocalBounds().toFloat().reduced(1);
            const auto ink = hifi::copper.interpolatedWith(hifi::ink, pose.light);
            g.setColour(ink.withAlpha(.1f * pose.light + .16f * pose.press));
            g.fillRoundedRectangle(area, 3);
            if (hasKeyboardFocus(false)) { g.setColour(ink); g.drawRoundedRectangle(area, 3, 1.2f); }
            const auto x = area.getCentreX() + direction * (pose.light + pose.press);
            const auto y = area.getCentreY();
            juce::Path mark;
            mark.startNewSubPath(x - direction * 2, y - 4.5f);
            mark.lineTo(x + direction * 2, y);
            mark.lineTo(x - direction * 2, y + 4.5f);
            hifi::screenPath(g, mark, isEnabled() ? ink : hifi::muted.withAlpha(.35f), 1.7f);
        }
        const float direction;
    };
    static constexpr int gap = 8;
    juce::Component strip;
    Window view;
    hifi::ViewportTravel travel;
    Arrow previous{false}, next{true};
    int pitch = 0, startX = 0;
    bool dragging = false, held = false;
    bool ready() const { return pitch > 0 && isShowing() && isEnabled() && !isCurrentlyBlockedByAnotherModalComponent(); }
    int limit() const { return juce::jmax(0, strip.getWidth() - view.getViewWidth()); }
    void updateEnds()
    {
        previous.setEnabled(view.getViewPositionX() > 0);
        next.setEnabled(view.getViewPositionX() < limit());
    }
    void stop() { travel.cancel(); dragging = held = false; }
    void step(int direction)
    {
        if (held || !ready()) return;
        const int x = view.getViewPositionX(), target = travel.destination().x;
        const int base = direction * (target - x) > 0 ? target : x;
        const int slot = direction > 0 ? base / pitch + 1 : (base + pitch - 1) / pitch - 1;
        travel.scrollTo({slot * pitch, 0});
    }
    void mouseDown(const juce::MouseEvent& e) override
    {
        stop();
        if (!ready() || e.mods.isAnyModifierKeyDown() || !e.mods.isLeftButtonDown() || e.mods.isPopupMenu()) return;
        held = true;
        startX = view.getViewPositionX();
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (!held) return;
        if (!ready() || e.mods.isAnyModifierKeyDown() || !e.mods.isLeftButtonDown()) { stop(); return; }
        const int offset = e.getEventRelativeTo(this).getDistanceFromDragStartX();
        if (!dragging && std::abs(offset) <= 4) return;
        dragging = true;
        view.setViewPosition(startX - offset, 0);
    }
    void mouseUp(const juce::MouseEvent&) override
    {
        const bool dock = held && dragging && ready();
        held = dragging = false;
        if (dock) travel.scrollTo({juce::roundToInt(float(view.getViewPositionX()) / float(pitch)) * pitch, 0});
    }
};
}
