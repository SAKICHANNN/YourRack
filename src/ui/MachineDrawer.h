#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "HifiLookAndFeel.h"
#include <functional>
#include <vector>
#include <cmath>
#include <optional>

namespace aura
{
// Copied only from the pointer event that opened this drawer. Keyboard/menu
// opens never infer a gesture from the desktop's most recent click.
struct MachineOpeningPointer
{
    juce::Point<float> screenDown;
    bool touch = false;
    static MachineOpeningPointer from(const juce::MouseEvent& event)
    { return {event.source.getLastMouseDownPosition(), event.source.isTouch()}; }
};

// Owned by one drawer, mounted above its RackView. A new editor can appear
// under the opening pointer before the rest of a double/triple click arrives.
// Consume that small click area, never delay the editor or lock other controls.
class MachineOpeningClickFence final : public juce::Component, private juce::Timer
{
public:
    MachineOpeningClickFence()
    { setWantsKeyboardFocus(false); setMouseClickGrabsKeyboardFocus(false); }
    void arm(juce::Component& rack, const MachineOpeningPointer& pointer)
    {
        origin = pointer.screenDown; tolerance = pointer.touch ? 25.f : 8.f;
        rack.addChildComponent(*this); setBounds(rack.getLocalBounds());
        held = false; renew(); setVisible(true); toFront(false);
    }
    bool hitTest(int x, int y) override
    {
        if (juce::Time::getMillisecondCounterHiRes() >= until) return false;
        const auto point = localPointToGlobal(juce::Point<float>(float(x), float(y)));
        return std::abs(point.x-origin.x) < tolerance && std::abs(point.y-origin.y) < tolerance;
    }
    void parentSizeChanged() override
    { if (auto* owner=getParentComponent()) setBounds(owner->getLocalBounds()); }
    void mouseDown(const juce::MouseEvent&) override { held=true; renew(); }
    void mouseDrag(const juce::MouseEvent&) override {}
    void mouseUp(const juce::MouseEvent&) override { held=false; renew(); }
    void mouseDoubleClick(const juce::MouseEvent&) override {}
private:
    void renew()
    {
        // Start at visibility, so slow editor construction cannot let an
        // already-queued second click escape. Further click tails renew it.
        const int interval=juce::jmax(1,juce::MouseEvent::getDoubleClickTimeout());
        until=juce::Time::getMillisecondCounterHiRes()+interval; startTimer(interval);
    }
    void timerCallback() override
    {
        stopTimer();
        if (held) return; // Never remove the target mid-press.
        // An early timer tick should not shorten the guard. Recheck the
        // original cutoff, never grant an extra double-click interval.
        const double remaining = until - juce::Time::getMillisecondCounterHiRes();
        if (remaining > 0.) startTimer(juce::jmax(1, int(std::ceil(remaining))));
        else setVisible(false);
    }
    juce::Point<float> origin;
    double until=0;
    float tolerance=8;
    bool held=false;
};

struct MachineDrawerLayout
{
    static constexpr int minimumCabinetHeight = 64;
    static int clampCabinetHeight(int bodyHeight, int requestedHeight)
    {
        return juce::jlimit(minimumCabinetHeight, juce::jmax(minimumCabinetHeight, bodyHeight - 174), requestedHeight);
    }

    juce::Rectangle<int> editor, divider, cabinet;
    static MachineDrawerLayout in(juce::Rectangle<int> body, int requestedHeight = -1,
                                 int preferredEditorHeight = -1)
    {
        const int preferred = juce::jmax(80 + juce::jmax(0, body.getHeight() - 560) / 3,
            preferredEditorHeight > 0 ? body.getHeight() - 14 - preferredEditorHeight : 0);
        const int height = clampCabinetHeight(body.getHeight(), requestedHeight < 0 ? preferred : requestedHeight);
        auto cabinet = body.removeFromBottom(height);
        auto divider = body.removeFromBottom(14);
        return {body, divider, cabinet};
    }
    static MachineDrawerLayout playback(juce::Rectangle<int> body, int requestedHeight,
                                        int automaticHeight, int panelHeight)
    {
        if (requestedHeight >= 0) return in(body, requestedHeight);
        const auto usual = in(body, automaticHeight);
        if (panelHeight <= usual.editor.getHeight()) return usual;
        // Keep the identity and the selected slot even if the complete
        // plugin won't fit. Never store this temporary fit as a manual split.
        return in(body, juce::jmax(minimumCabinetHeight,
            body.getHeight() - usual.divider.getHeight() - panelHeight));
    }
};

// The actual cabinet remains mounted at its normal logical size. Its input
// transparent shield forwards camera gestures and admitted machine navigation,
// never dispatching input to disabled parameters or patch controls.
class CabinetContextViewport final : public juce::Viewport
{
public:
    CabinetContextViewport() : shield(*this)
    { addChildComponent(shield); shield.setComponentID("cabinet-context-pan"); shield.setMouseClickGrabsKeyboardFocus(false); }
    std::function<bool(juce::Point<float>,const juce::MouseWheelDetails&,juce::ModifierKeys)> contextWheel;
    std::function<bool(int,juce::Point<float>,juce::ModifierKeys)> contextPan;
    std::function<bool(const juce::KeyPress&)> contextKey;
    struct MachineTarget { juce::String id; std::function<void()> activate; };
    // Prepare the identity-bound action at press time, not after a graph change.
    std::function<MachineTarget(juce::Point<float>)> contextMachine;
    std::function<void()> contextViewChanged;
    bool contextOnly = false;
    bool contextUsesInnerCamera = false;
    void setContextOnly(bool value)
    {
        if(!value && cameraDrag && contextPan)contextPan(2,{},{});
        if(!value) { cameraDrag=false; pressedMachine={}; contextDragged=false; }
        contextOnly = value; shield.setMouseCursor(juce::MouseCursor::NormalCursor); shield.setVisible(value); resized();
        if (contextViewChanged) contextViewChanged();
    }
    void visibleAreaChanged(const juce::Rectangle<int>&) override
    {
        // The child can finish resizing after the viewport itself. Keep
        // gestures on the visible preview, leaving actual scrollbars free.
        if (contextOnly) shield.setBounds(0, 0, getViewWidth(), getViewHeight());
        if (contextViewChanged) contextViewChanged();
    }
    void resized() override
    {
        juce::Viewport::resized(); shield.setBounds(0, 0, getViewWidth(), getViewHeight());
        if (contextOnly) shield.toFront(false);
    }
    void mouseMove(const juce::MouseEvent& event) override
    {
        if (!contextOnly) return;
        const auto target = contextMachine ? contextMachine(event.getEventRelativeTo(this).position) : MachineTarget{};
        shield.setMouseCursor(target.activate ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
    }
    void mouseExit(const juce::MouseEvent&) override { shield.setMouseCursor(juce::MouseCursor::NormalCursor); }
    void mouseDown(const juce::MouseEvent& event) override
    {
        if (!contextOnly) { juce::Viewport::mouseDown(event); return; }
        const auto point=event.getEventRelativeTo(this).position;
        pressedMachine={};contextDragged=false;
        const auto mods=event.mods;
        if(contextMachine && mods.isLeftButtonDown() && !mods.isMiddleButtonDown() && !mods.isRightButtonDown()
            && !mods.isShiftDown() && !mods.isCtrlDown() && !mods.isAltDown() && !mods.isCommandDown()
            && juce::Rectangle<int>(0,0,getViewWidth(),getViewHeight()).toFloat().contains(point))
            pressedMachine=contextMachine(point);
        pressPoint=point;
        // A navigation click must not clear overview/first-fit state or stop
        // an in-flight camera before the user decides to keep an EQ draft.
        cameraDrag=!pressedMachine.activate && contextPan && contextPan(0,point,mods);
        dragStart = getViewPosition();
    }
    void mouseDrag(const juce::MouseEvent& event) override
    {
        if (!contextOnly) { juce::Viewport::mouseDrag(event); return; }
        contextDragged |= event.mouseWasDraggedSinceMouseDown() || event.getDistanceFromDragStart()>4;
        if(!contextDragged)return;
        if(!cameraDrag && pressedMachine.activate && contextPan)cameraDrag=contextPan(0,pressPoint,event.mods);
        if(cameraDrag) { if(contextPan)contextPan(1,event.getEventRelativeTo(this).position,event.mods); return; }
        if(contextUsesInnerCamera)return;
        setViewPosition(dragStart - event.getOffsetFromDragStart());
    }
    void mouseUp(const juce::MouseEvent& event) override
    {
        const auto point=event.getEventRelativeTo(this).position;
        if (cameraDrag && contextPan)
        {
            contextPan(1, point, event.mods);
            contextPan(2, point, event.mods);
        }
        cameraDrag=false;
        auto target=std::move(pressedMachine);pressedMachine={};
        const bool click=contextOnly && !contextDragged && !event.mouseWasDraggedSinceMouseDown()
            && event.getDistanceFromDragStart()<=4;
        contextDragged=false;
        if(click && target.activate && contextMachine
            && juce::Rectangle<int>(0,0,getViewWidth(),getViewHeight()).toFloat().contains(point)
            && contextMachine(point).id==target.id) target.activate();
        if(!contextOnly)juce::Viewport::mouseUp(event);
    }
    void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
    {
        if (!contextOnly) { juce::Viewport::mouseWheelMove(event, wheel); return; }
        if(!std::isfinite(wheel.deltaX) || !std::isfinite(wheel.deltaY))return;
        if(contextWheel && contextWheel(event.getEventRelativeTo(this).position,wheel,event.mods))return;
        if(contextUsesInnerCamera)return;
        const auto delta = juce::Point<int>(juce::roundToInt((wheel.deltaX + (event.mods.isShiftDown() ? wheel.deltaY : 0)) * 100),
                                           juce::roundToInt((event.mods.isShiftDown() ? 0 : wheel.deltaY) * 100));
        setViewPosition(getViewPosition() - delta);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (!contextOnly) return juce::Viewport::keyPressed(key);
        if (contextKey && contextKey(key)) return true;
        if (contextUsesInnerCamera) return false;
        if (key.getModifiers().isCtrlDown() || key.getModifiers().isAltDown() || key.getModifiers().isCommandDown())
            return juce::Viewport::keyPressed(key);
        auto position = getViewPosition();
        const auto code = key.getKeyCode();
        if (code == juce::KeyPress::upKey) position.y -= 32;
        else if (code == juce::KeyPress::downKey) position.y += 32;
        else if (code == juce::KeyPress::leftKey) position.x -= 32;
        else if (code == juce::KeyPress::rightKey) position.x += 32;
        else if (code == juce::KeyPress::pageUpKey) position.y -= getViewHeight();
        else if (code == juce::KeyPress::pageDownKey) position.y += getViewHeight();
        else if (code == juce::KeyPress::homeKey) position = {};
        else if (code == juce::KeyPress::endKey) position.y = 100000;
        else return juce::Viewport::keyPressed(key);
        setViewPosition(position); return true;
    }
private:
    class ScrollShield final : public juce::Component
    {
    public:
        explicit ScrollShield(CabinetContextViewport& value) : owner(value) {}
        void mouseMove(const juce::MouseEvent& event) override { owner.mouseMove(event); }
        void mouseExit(const juce::MouseEvent& event) override { owner.mouseExit(event); }
        void mouseDown(const juce::MouseEvent& event) override { owner.mouseDown(event); }
        void mouseDrag(const juce::MouseEvent& event) override { owner.mouseDrag(event); }
        void mouseUp(const juce::MouseEvent& event) override { owner.mouseUp(event); }
        void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
        { owner.mouseWheelMove(event, wheel); }
    private:
        CabinetContextViewport& owner;
    } shield;
    juce::Point<int> dragStart;
    juce::Point<float> pressPoint;
    bool cameraDrag=false, contextDragged=false;
    MachineTarget pressedMachine;
};

class MachineDrawerDivider final : public juce::TextButton
{
public:
    MachineDrawerDivider()
    {
        setWantsKeyboardFocus(true); setTitle(juce::String::fromUTF8("机柜显示高度"));
        setTooltip(juce::String::fromUTF8("上下拖动调整高度，单击切换，再次单击还原。方向键调整，按住 Shift 微调。"));
        setMouseCursor(juce::MouseCursor::UpDownResizeCursor);
        onClick = [this] { if (!dragged && !cancelClick && onToggle) onToggle(); };
    }
    std::function<int()> currentHeight;
    std::function<void(int)> onResize;
    std::function<void()> onToggle;
    // Keep the original request, including automatic sizing (-1), rather
    // than the transient height after a small window clamped the preview.
    void forgetToggle() noexcept { returnHeight.reset(); }
    int toggleHeight(int requested, int bodyHeight)
    {
        if (returnHeight)
        {
            const int saved = *returnHeight;
            forgetToggle();
            return saved;
        }
        returnHeight = requested;
        const int shown = currentHeight ? currentHeight() : requested;
        const int half = MachineDrawerLayout::clampCabinetHeight(bodyHeight, (bodyHeight - getHeight()) / 2);
        return shown <= MachineDrawerLayout::minimumCabinetHeight || (requested < 0 && shown < half)
            ? half : MachineDrawerLayout::minimumCabinetHeight;
    }
    void paintButton(juce::Graphics& g, bool over, bool down) override
    {
        hifi::rackFace(g, getLocalBounds(), hifi::RackRole::header);
        const auto centre = getLocalBounds().getCentre().toFloat();
        const bool lit = over || down || hasKeyboardFocus(false);
        const auto ink = hifi::copper.withAlpha(lit ? 1.f : .76f);
        const auto slot = juce::Rectangle<float>(118.f, 12.f).withCentre(centre);
        g.setColour(juce::Colours::black); g.fillRoundedRectangle(slot, 5.f);
        g.setColour(lit ? ink : juce::Colour(0xff414544));
        g.drawRoundedRectangle(slot.reduced(.5f), 4.5f, 1.f);
        // A ribbed pull with opposing arrows. The whole seam remains grabbable.
        const auto pull = slot.reduced(21.f, 2.f).translated(0, down ? .65f : 0.f);
        const auto silver = juce::Colour(0xffd0ccc0);
        juce::ColourGradient metal(down ? hifi::copper : silver, 0, pull.getY(),
                                   juce::Colour(0xff45494b), 0, pull.getBottom(), false);
        metal.addColour(.4, lit ? silver : juce::Colour(0xff91928c));
        metal.addColour(.78, juce::Colour(0xff646662));
        g.setGradientFill(metal); g.fillRoundedRectangle(pull, 2.5f);
        for (float y : {pull.getY() + 2.f, pull.getY() + 5.f})
        {
            g.setColour(juce::Colour(0xff393b3b)); g.fillRect(pull.getX() + 9.f, y, pull.getWidth() - 18.f, 1.f);
            g.setColour(juce::Colours::white.withAlpha(.32f)); g.fillRect(pull.getX() + 9.f, y + 1.f, pull.getWidth() - 18.f, 1.f);
        }
        g.setColour(ink);
        for (float side : {-1.f, 1.f})
        {
            const float x = centre.x + side * 48.f, tip = centre.y + side * 2.f;
            for (float wing : {-4.f, 4.f})
                g.drawLine(x + wing, centre.y - side * 1.5f, x, tip, 1.6f);
        }
    }
    void mouseDown(const juce::MouseEvent& event) override
    {
        if (event.mods.isPopupMenu()) return;
        pressed = true; dragged = cancelClick = false;
        startHeight = currentHeight ? currentHeight() : MachineDrawerLayout::minimumCabinetHeight;
        juce::TextButton::mouseDown(event);
    }
    void mouseDrag(const juce::MouseEvent& event) override
    {
        if (!pressed) return;
        followPointer(event);
        juce::TextButton::mouseDrag(event);
    }
    void mouseUp(const juce::MouseEvent& event) override
    {
        if (!pressed) return;
        pressed = false;
        // A release may be the only event carrying the final displacement.
        followPointer(event);
        juce::Component::SafePointer<MachineDrawerDivider> self(this);
        juce::TextButton::mouseUp(event);
        if (self != nullptr) self->dragged = self->cancelClick = false;
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (onResize && currentHeight && (key.getKeyCode() == juce::KeyPress::upKey || key.getKeyCode() == juce::KeyPress::downKey))
        {
            const int step = key.getModifiers().isShiftDown() ? 4 : 32;
            onResize(currentHeight() + (key.getKeyCode() == juce::KeyPress::upKey ? step : -step));
            return true;
        }
        return juce::TextButton::keyPressed(key);
    }
private:
    void followPointer(const juce::MouseEvent& event)
    {
        const int dy = event.getDistanceFromDragStartY();
        dragged |= std::abs(dy) > 2;
        cancelClick |= std::abs(event.getDistanceFromDragStartX()) > 4;
        const int target = startHeight - dy;
        if (dragged && onResize && (!currentHeight || target != currentHeight())) onResize(target);
    }
    std::optional<int> returnHeight;
    int startHeight = MachineDrawerLayout::minimumCabinetHeight;
    bool pressed = false, dragged = false, cancelClick = false;
};

class MachineDrawerCabinetState
{
public:
    // The owner supplies camera-only state; generic scroll restoration must
    // not overwrite this viewport after its mode has changed to/from Mixer.
    juce::Component::SafePointer<juce::Viewport> cameraViewport;
    std::function<void()> restoreCamera;
    bool begin(CabinetContextViewport& outer)
    {
        auto* content = outer.getViewedComponent();
        if (active && content && component == content) return false;
        restoreInput(); if(restoreCamera)restoreCamera();restoreCamera={};cameraViewport=nullptr;
        views.clear(); active = false; outer.setContextOnly(false); component = content;
        if (!content) return false;
        capture(outer); enabled = content->isEnabled(); content->getInterceptsMouseClicks(selfClicks, childClicks);
        content->setEnabled(false); content->setInterceptsMouseClicks(false, false);
        outer.setContextOnly(true); outer.setWantsKeyboardFocus(true);
        active = true; return true;
    }
    void restore(CabinetContextViewport& outer, const std::function<void()>& beforeViews = {})
    {
        if (!active) return;
        restoreInput(); outer.setContextOnly(false);
        // Owner geometry must be enabled and final before saved scroll is clamped.
        if (beforeViews) beforeViews();
        for (const auto& entry : views) if (entry.viewport && entry.viewport.getComponent()!=cameraViewport.getComponent()) entry.viewport->setViewPosition(entry.position);
        if(restoreCamera)restoreCamera();restoreCamera={};cameraViewport=nullptr;
        views.clear(); component = nullptr; active = false;
    }
    bool isActive() const noexcept { return active; }
private:
    struct View { juce::Component::SafePointer<juce::Viewport> viewport; juce::Point<int> position; };
    void capture(juce::Component& root)
    {
        if (auto* viewport = dynamic_cast<juce::Viewport*>(&root)) views.push_back({viewport, viewport->getViewPosition()});
        for (auto* child : root.getChildren()) capture(*child);
    }
    void restoreInput()
    { if (active && component) { component->setEnabled(enabled); component->setInterceptsMouseClicks(selfClicks, childClicks); } }
    std::vector<View> views;
    juce::Component::SafePointer<juce::Component> component;
    bool active = false, enabled = true, selfClicks = true, childClicks = true;
};
}
