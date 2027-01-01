#pragma once
#include "HifiLookAndFeel.h"
#include <vector>
#include <cmath>
#include <array>
#include <limits>
#include <optional>
#include <utility>

namespace aura
{
// Transparent physical patch surface. Only sockets/plugs receive pointer events;
// topology, revision gates and undo belong exclusively to the rack owner.
class MonoPatchPanel final : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
{
    friend class RackView; // Existing stopped raster calibration uses the actual private plug renderer.
public:
    struct Socket
    {
        juce::String machine, name;
        bool output;
        int channel = 0, port = 0;
        juce::Point<float> point;
        bool visible = true;
        // Empty keeps legacy radial targets. Cabinet plates may provide a
        // disjoint cell, including distinct L/R cells for a true breakout.
        juce::Rectangle<float> hitBounds;
        // View-only disclosure, independent of offscreen/reveal visibility.
        // All logical ports and their original order/coordinates remain here.
        bool presented = true;
        bool operator==(const Socket&) const = default;
    };
    struct Cable
    {
        juce::String source, destination;
        int sourceChannel = 0, destinationChannel = 0, inputPort = 0;
        bool operator==(const Cable&) const = default;
    };
    MonoPatchPanel()
    {
        setWantsKeyboardFocus(true); setViewportIgnoreDragFlag(true);
        setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        setTooltip(juce::String::fromUTF8("单击插孔选择接线，或拖线连接另一端。单击已连接的输入可改接或拔出。左右声道独立。Esc 取消，Enter 选择插孔。"));
    }
    ~MonoPatchPanel() override { stopTimer(); cableMotionVBlank.reset(); }
    std::function<void(const std::vector<Cable>&)> onChange;
    std::function<juce::String(const std::vector<Cable>&)> validate;
    std::function<void(const juce::String&)> onNotice;
    std::function<void()> onDragTick;
    std::function<void(juce::Point<float>, float)> onPointerDragFrame;
    // Presentation only. The owner may reproject geometry, never edit routing.
    std::function<void()> onPresentationStateChange;
    std::function<void(int)> onRevealSocket;
    // Owner decides whether this exact input port has a unique stereo chain.
    std::function<bool(const juce::String&, int)> canInsertBefore;
    std::function<void(const juce::String&, int)> onInsertBefore;
    std::function<bool(juce::Point<float>)> permitsHit;
    std::function<void(juce::Graphics&)> excludeControls;
    std::function<void(juce::Graphics&)> excludeChassis;
    using RailClipState = std::optional<juce::Graphics::ScopedSaveState>;
    std::function<void(juce::Graphics&, RailClipState&, const Socket&, juce::Point<float>,
        const Socket*, juce::Point<float>, juce::Rectangle<float>)> clipCableAtRails;
    std::function<const juce::RectangleList<int>*(const Socket&)> socketCovers;
    // Match the owner's outer paint clip before damage reaches its parents.
    // Keep the complete clipped surface, including old cable sag and legends;
    // Plug return needs the full surface. Pure seated-cable spring frames
    // separately cover old and new complete cable ink below.
    void setPaintDamageBounds(juce::Rectangle<int> bounds)
    {
        if (paintDamageLimited && paintDamageBounds == bounds) return;
        const auto previous = paintDamageLimited ? paintDamageBounds : getLocalBounds();
        paintDamageBounds = bounds; paintDamageLimited = true;
        repaint(previous.getUnion(bounds));
    }
    const std::vector<Socket>& ports() const noexcept { return sockets; }
    const std::vector<Cable>& connections() const noexcept { return cables; }
    // Presentation only: the owner continues to receive all actual mono edges.
    void setStereoBundling(bool enabled)
    {
        if (stereoBundling == enabled) return;
        cancel(); ++configurationGeneration; stereoBundling = enabled; rebuildViews();
        setTooltip(juce::String::fromUTF8(enabled
            ? "普通立体声插孔只需一根线。单击插孔选择接线，或拖线连接另一端。单击已接线的输入可添加效果、改接或拔线。右键或 Shift+Enter 选择整组、仅左或仅右。Esc 取消。"
            : "单击插孔选择接线，或拖线连接另一端。单击已连接的输入可改接或拔出。左右声道独立。Esc 取消，Enter 选择插孔。"));
        repaintPanel();
    }
    bool stereoBundlingEnabled() const noexcept { return stereoBundling; }
    void setCompactLegends(bool enabled)
    {
        if (compactLegends == enabled) return;
        compactLegends = enabled;
        repaintPanel();
    }
    void setNavigationPaintMode(bool enabled)
    {
        if (navigationPaintMode == enabled) return;
        navigationPaintMode = enabled;
        repaintPanel();
    }
    void setTracedMachine(juce::String machine)
    {
        if (tracedMachine == machine) return;
        const auto previous = std::exchange(tracedMachine, std::move(machine));
        if (!canLimitSpringDamage()) { repaintPanel(); return; }
        juce::RectangleList<int> damage;
        for (size_t i = 0; i < cableViews.size(); ++i)
        {
            if (attachedTo(cables[i], previous) == attachedTo(cables[i], tracedMachine)) continue;
            const auto& view = cableViews[i];
            addSpringCableDamage(damage, i, view.slack, predictedCableSlack(view));
        }
        for (const auto& bounds : damage) repaint(bounds);
    }
    void setMovingChassis(const juce::String& machine)
    {
        if (movingChassis == machine) return;
        const auto previous = std::exchange(movingChassis, machine);
        if (navigationPaintMode || !canLimitSpringDamage()) { repaintPanel(); return; }
        const auto affected = [&](const Socket& socket)
        { return socket.machine.isNotEmpty() && (socket.machine == movingChassis || socket.machine == previous); };
        juce::RectangleList<int> damage;
        for (const auto& socket : sockets)
            if (socket.visible && affected(socket))
                damage.add(juce::Rectangle<float>(socket.point.x - 32, socket.point.y - 32, 64, 72)
                    .getSmallestIntegerContainer());
        for (size_t i = 0; i < cableViews.size(); ++i)
        {
            const auto& view = cableViews[i];
            if ((view.from >= 0 && affected(sockets[size_t(view.from)]))
                || (view.to >= 0 && affected(sockets[size_t(view.to)])))
                addSpringCableDamage(damage, i, view.slack, view.slack);
        }
        const auto clip = paintDamageLimited ? paintDamageBounds : getLocalBounds();
        for (const auto& bounds : damage) repaint(bounds.getIntersection(clip));
    }
    juce::Point<float> socketHitPoint(size_t index) const noexcept
    { return index < sockets.size() ? cablePoint(int(index), false) : juce::Point<float>{}; }
    size_t visualCableCount() const noexcept
    {
        size_t count = 0;
        for (size_t i = 0; i < cableViews.size(); ++i)
            if (cableViews[i].from >= 0 && cableViews[i].to >= 0 && !hiddenPairMember(i)) ++count;
        return count;
    }
    size_t visualSocketCount() const noexcept
    { size_t count = 0; for (size_t i = 0; i < sockets.size(); ++i) if (sockets[i].visible && sockets[i].presented && !hiddenSocketMember(i)) ++count; return count; }
    bool holdsInputPresentation(const juce::String& machine, int port) const
    {
        const auto matches = [&](int index)
        { return index >= 0 && size_t(index) < sockets.size() && !sockets[size_t(index)].output
            && sockets[size_t(index)].machine == machine && sockets[size_t(index)].port == port; };
        if (matches(hovered)) return true;
        if ((hasKeyboardFocus(false) || armed || settling || menuPending) && matches(selected)) return true;
        if (armed || settling || menuPending)
        {
            if (matches(source) || matches(target)) return true;
            for (const int pickedIndex : {picked, pickedPartner})
                if (pickedIndex >= 0 && size_t(pickedIndex) < cableViews.size() && matches(cableViews[size_t(pickedIndex)].to)) return true;
        }
        return false;
    }
    struct CableGeometry
    {
        juce::Point<float> from, controlFrom, controlTo, to;
        bool stereo = false;
    };
    CableGeometry cableGeometry(size_t index) const noexcept
    {
        if (index >= cableViews.size()) return {};
        const auto& view = cableViews[index];
        if (view.from < 0 || view.to < 0) return {};
        const bool bundled = bundledCable(index);
        const auto animation = bundled && cables[index].sourceChannel == 1 ? size_t(view.partner) : index;
        return geometry(cablePoint(view.from, bundled), cablePoint(view.to, bundled),
            sockets[size_t(view.from)].visible, sockets[size_t(view.to)].visible,
            predictedCableSlack(cableViews[animation]), bundled);
    }
    bool cableMotionActive() const noexcept { return gravityMoving; }
    bool animationTimerRunning() const noexcept { return isTimerRunning(); }
    void setCableDropLimit(float pixels)
    {
        const auto next = std::isfinite(pixels) ? pixels : -1.f;
        if (cableDropLimit == next) return;
        cableDropLimit = next;
        for (auto& view : cableViews) if (view.from >= 0 && view.to >= 0)
        { view.slack = view.targetSlack = restingSlack(view); view.velocity = 0; view.motionFrames = 18; }
        gravityMoving = false;
        if (!armed && !settling) stopCableMotionDriver();
        repaintPanel();
    }
    void configure(std::vector<Socket> ports, std::vector<Cable> leads)
    {
        // Logical identities outlive a model reorder; old integer selections
        // must never become a different machine's newly folded input.
        const auto rebound = [&](int previous)
        {
            if (previous < 0 || size_t(previous) >= sockets.size()) return -1;
            const auto& old = sockets[size_t(previous)];
            for (size_t i = 0; i < ports.size(); ++i)
                if (ports[i].machine == old.machine && ports[i].output == old.output && ports[i].channel == old.channel && ports[i].port == old.port) return int(i);
            return -1;
        };
        const int nextSelected = rebound(selected), nextHovered = rebound(hovered);
        cancel(); ++configurationGeneration; sockets = std::move(ports); cables = std::move(leads);
        selected = nextSelected; hovered = nextHovered; rebuildViews();
        if (selected >= 0 && hiddenSocketMember(size_t(selected))) selected = socketPartners[size_t(selected)];
        repaintPanel();
    }
    void updateGeometry(std::vector<Socket> ports, bool cameraProjection = false)
    {
        updateGeometryReusing(ports, cameraProjection);
    }
    void updateGeometryReusing(std::vector<Socket>& ports, bool cameraProjection,
        juce::Rectangle<int> chassisDamage = {}, bool followingPointer = false)
    {
        if (ports.size() != sockets.size()) { configure(std::move(ports), cables); return; }
        for (size_t i = 0; i < ports.size(); ++i)
            if (ports[i].machine != sockets[i].machine || ports[i].output != sockets[i].output
                || ports[i].channel != sockets[i].channel || ports[i].port != sockets[i].port)
            { configure(std::move(ports), cables); return; }
        const bool localDrag = !chassisDamage.isEmpty() && !cameraProjection && canLimitSpringDamage();
        juce::RectangleList<int> dragDamage;
        const auto collectCableDamage = [&](const std::vector<Socket>& other)
        {
            const auto movedSocket = [&](int index)
            { return index >= 0 && sockets[size_t(index)] != other[size_t(index)]; };
            const auto movedEnds = [&](const CableView& view)
            { return movedSocket(view.from) || movedSocket(view.to); };
            for (size_t i = 0; i < cableViews.size(); ++i)
            {
                const auto& view = cableViews[i];
                if (movedEnds(view) || (view.partner >= 0 && movedEnds(cableViews[size_t(view.partner)])))
                {
                    const auto slack = predictedCableSlack(view);
                    addSpringCableDamage(dragDamage, i, slack, slack);
                }
            }
        };
        if (localDrag)
        {
            dragDamage.add(chassisDamage);
            collectCableDamage(ports);
            for (size_t i = 0; i < sockets.size(); ++i)
                if (sockets[i] != ports[i])
                    for (const auto point : {sockets[i].point, ports[i].point})
                        dragDamage.add(juce::Rectangle<float>(point.x - 32, point.y - 32, 64, 72)
                            .getSmallestIntegerContainer());
        }
        if (armed && !(followingPointer && acceptsPointerDrag()))
        {
            const auto lost = [&](int index) { return index >= 0 && size_t(index) < sockets.size() && sockets[size_t(index)].visible && !ports[size_t(index)].visible; };
            const int originInput = picked >= 0 && size_t(picked) < cableViews.size() ? cableViews[size_t(picked)].to : -1;
            if (lost(source) || lost(target) || lost(originInput)) { cancel(); ++configurationGeneration; }
        }
        // Anchor positions follow the actual jack immediately. Only the loose
        // cable body has inertia; no delayed position can change a hit target.
        if (!cameraProjection)
        {
            for (auto& view : cableViews) if (view.from >= 0 && view.to >= 0)
            {
                const auto from = size_t(view.from), to = size_t(view.to);
                const auto movement = (ports[from].point - sockets[from].point + ports[to].point - sockets[to].point) * .5f;
                if (movement.getDistanceFrom({}) > .1f)
                {
                    view.slack = juce::jmax(0.f, view.slack + juce::jlimit(-8.f, 8.f, -movement.y * .15f + std::abs(movement.x) * .03f));
                    view.motionFrames = 0; gravityMoving = true;
                }
            }
        }
        sockets.swap(ports); // Return the previous allocation to the camera projector.
        refreshExceptionalSockets();
        // Panning or zooming changes projection, not the position of the hardware.
        if (cameraProjection) gravityMoving = false;
        for (auto& view : cableViews) if (view.from >= 0 && view.to >= 0)
        {
            const auto targetSlack = restingSlack(view);
            if (cameraProjection)
            {
                view.slack = view.lastMotionSlack = targetSlack;
                view.velocity = 0.f;
                view.motionFrames = 18;
            }
            else if (std::abs(targetSlack - view.targetSlack) > .1f) { gravityMoving = true; view.motionFrames = 0; }
            view.targetSlack = targetSlack;
        }
        if (gravityMoving) startCableMotionDriver();
        else if (cameraProjection && !(armed && moved) && !settling) stopCableMotionDriver();
        if (localDrag)
        {
            collectCableDamage(ports); // After the swap, ports contains the previous socket positions.
            dragDamage.clipTo(paintDamageLimited ? paintDamageBounds : getLocalBounds());
            for (const auto& bounds : dragDamage) repaint(bounds);
        }
        else repaintPanel();
    }
    void setCaptionBounds(juce::Rectangle<int> bounds) { captionBounds = bounds; }
    // Compensate the cabinet camera only; explicit MIXER/breakout hit cells
    // remain disjoint and keep their original semantics.
    void setViewScale(float scale)
    {
        const auto next = std::isfinite(scale) && scale > 0.f ? juce::jlimit(.01f, 8.f, scale) : 1.f;
        if (next != viewScale) { cancel(); viewScale = next; }
    }
    // Geometric admission also serves the disabled drawer's input shield.
    bool hasSocketAt(juce::Point<float> point) const { return nearest(point,false)>=0; }
    bool acceptsPointerDrag() const noexcept { return acceptedPointer && armed && !menuPending; }
    bool hitTest(int x, int y) override { return isEnabled() && hasSocketAt({float(x),float(y)}); }
    void enablementChanged() override { if (!isEnabled()) { ++configurationGeneration; cancel(); presentationStateChanged(); } }
    void focusGained(juce::Component::FocusChangeType) override
    { if ((selected < 0 || size_t(selected) >= sockets.size()) && !sockets.empty()) selected = 0; repaintPanel(); presentationStateChanged(); }
    void focusLost(juce::Component::FocusChangeType) override { repaintPanel(); presentationStateChanged(); }
    void mouseDown(const juce::MouseEvent& event) override
    {
        if (!isEnabled()) return;
        // Arming also belongs to keyboard/menu and direct API operations. A
        // pointer may only consume the primary press which it accepted.
        if (!event.mods.isPopupMenu()
            && event.mods.withOnlyMouseButtons().getRawFlags() != juce::ModifierKeys::leftButtonModifier)
        { cancel(); presentationStateChanged(); return; }
        grabKeyboardFocus(); const int index = nearest(event.position, false);
        if (event.mods.isPopupMenu()) showConnectionModeMenu(index);
        else
        {
            beginConnection(index, false); acceptedPointer = armed; pickupPoint = event.position;
            if (armed && availableSocket(selected)) clickOrigin = selected;
            presentationStateChanged();
        }
    }
    void mouseDrag(const juce::MouseEvent& event) override
    {
        if (!isEnabled() || menuPending || !acceptedPointer) return;
        if (event.mods.withOnlyMouseButtons().getRawFlags() != juce::ModifierKeys::leftButtonModifier)
        { cancel(); presentationStateChanged(); return; }
        drag(event.position);
    }
    void mouseUp(const juce::MouseEvent& event) override
    {
        if (menuPending || !acceptedPointer) return;
        acceptedPointer = false;
        if (!isEnabled() || event.mods.withOnlyMouseButtons().getRawFlags() != juce::ModifierKeys::leftButtonModifier)
        { cancel(); presentationStateChanged(); return; }
        const int clicked = clickOrigin; clickOrigin = -1;
        if (clicked >= 0 && armed && isEnabled())
        {
            drag(event.position); // Include release motion even without a mouseDrag callback.
            if (!moved && selected == clicked && availableSocket(clicked) && nearest(event.position, false) == clicked)
            { showConnectionTargets(clicked); return; }
        }
        finish(event.position);
    }
    void mouseMove(const juce::MouseEvent& event) override
    { updateHover(nearest(event.position, false)); }
    void mouseExit(const juce::MouseEvent&) override { updateHover(-1); }
    void begin(int index)
    { beginConnection(index, false); presentationStateChanged(); }
    struct ChannelJack
    {
        juce::String machine, name;
        bool multiple = false;
    };
    bool openVacantStereoJack(const juce::String& machine, bool output,
                              std::optional<std::vector<ChannelJack>> choices = {})
    {
        const int index = find(machine, output, 0, 0);
        if (!isEnabled() || menuPending || !onChange || !availableSocket(index) || !stereoSocket(index)
            || std::any_of(cables.begin(), cables.end(), [&](const auto& cable)
                { return (output ? cable.source : cable.destination) == machine; })) return false;
        juce::Component::SafePointer<MonoPatchPanel> safe(this);
        begin(index);
        if (!safe || !armed || !isEnabled()) return false;
        channelChoices = std::move(choices);
        showConnectionTargets();
        return true;
    }
private:
    static bool attachedTo(const Cable& cable, const juce::String& machine) noexcept
    { return machine.isNotEmpty() && (cable.source == machine || cable.destination == machine); }
    void presentationStateChanged() { const auto callback = onPresentationStateChange; if (callback) callback(); }
    void repaintPanel()
    { repaint(paintDamageLimited ? paintDamageBounds : getLocalBounds()); }
    void updateHover(int next)
    {
        if (hovered == next) return;
        const int previous = std::exchange(hovered, next);
        const auto input = [&](int index) { return index >= 0 && !sockets[size_t(index)].output; };
        // Input hover can hold a folded mixer port open. Reproject that
        // presentation before narrowing damage to the highlighted ink.
        if (input(previous) || input(next))
        {
            repaintPanel();
            presentationStateChanged();
            return;
        }
        if (!canLimitSpringDamage()) { repaintPanel(); return; }
        const int keyboard = hasKeyboardFocus(false) ? selected : -1;
        const auto oldFocus = previous >= 0 ? previous : keyboard;
        const auto newFocus = next >= 0 ? next : keyboard;
        juce::RectangleList<int> damage;
        for (const int index : {previous, next})
            if (index >= 0)
            {
                const auto point = cablePoint(index, false);
                damage.add(juce::Rectangle<float>(point.x - 32, point.y - 32, 64, 72).getSmallestIntegerContainer());
            }
        if (oldFocus != newFocus)
            for (size_t i = 0; i < cableViews.size(); ++i)
            {
                const auto& view = cableViews[i];
                if ((oldFocus >= 0 && (view.from == oldFocus || view.to == oldFocus))
                    || (newFocus >= 0 && (view.from == newFocus || view.to == newFocus)))
                    addSpringCableDamage(damage, i, view.slack, view.slack);
            }
        const auto clip = paintDamageLimited ? paintDamageBounds : getLocalBounds();
        for (const auto& bounds : damage) repaint(bounds.getIntersection(clip));
    }
    void beginConnection(int index, bool singleChannel)
    {
        cancel(); selected = index;
        if (!isEnabled() || index < 0 || size_t(index) >= sockets.size()) return;
        if (!singleChannel && stereoSocket(index) && sockets[size_t(index)].channel == 1) index = socketPartners[size_t(index)];
        selected = index;
        const auto& socket = sockets[size_t(index)];
        if (!availableSocket(index)) return;
        explicitMono = singleChannel;
        ++gestureGeneration;
        origin = tip = pickupPoint = cablePoint(index, false);
        if (socket.output) { source = index; stereoGesture = !singleChannel && stereoSocket(index); monoDestinationChannel = socket.channel; }
        else
        {
            for (size_t i = 0; i < cables.size(); ++i) if (endsAt(cables[i], socket))
            {
                picked = int(i); source = cableViews[i].from; monoDestinationChannel = cables[i].destinationChannel;
                if (!singleChannel && bundledCable(i)) { pickedPartner = cableViews[i].partner; stereoGesture = true; }
                break;
            }
            if (picked < 0) { source = index; stereoGesture = !singleChannel && stereoSocket(index); monoDestinationChannel = socket.channel; }
        }
        armed = source >= 0; repaintPanel();
    }
public:
    void drag(juce::Point<float> point)
    {
        if (!armed || !isEnabled()) return;
        tip = point; moved |= point.getDistanceFrom(pickupPoint) > 8.f / viewScale;
        target = nearest(point, true); rejection.clear();
        if (moved) startCableMotionDriver();
        if (target >= 0 && moved)
        {
            const auto candidate = candidateFor(target);
            if (sockets[size_t(target)].machine == sockets[size_t(source)].machine)
                rejection = juce::String::fromUTF8("不能接回这台机器自己的插孔。");
            else if (stereoGesture && sockets[size_t(source)].output && !pairedGeometry(target)) rejection = juce::String::fromUTF8("这根线需要完整立体声插孔。");
            else if (onlyUnplugs(candidate))
                rejection = juce::String::fromUTF8("目标已接自同一输出，原线保留。要拔线，请拖到空白处。");
            else if (validate) rejection = validate(candidate);
        }
        repaintPanel();
    }
    void finish(juce::Point<float> point)
    {
        if (!armed || !isEnabled()) { cancel(); presentationStateChanged(); return; }
        drag(point);
        if (!moved) { cancel(); presentationStateChanged(); return; }
        if (target >= 0 && rejection.isEmpty()) request(candidateFor(target));
        // Releasing over a chassis or a covered control is a cancelled
        // drop. Only empty space on the exposed patch surface unplugs.
        else if (target < 0 && picked >= 0 && (!permitsHit || permitsHit(point)) && nearest(point, false) < 0)
        {
            request(withoutPicked());
        }
        else if (rejection.isNotEmpty() && onNotice) onNotice(rejection);
        // Visual spring return never adopts an unacknowledged connection.
        armed = moved = acceptedPointer = false; target = -1; settling = source >= 0; settleFrames = 0; velocity = {};
        if (settling)
        {
            startCableMotionDriver();
            // The first return segment begins at the released plug, even when
            // its drag already has a running display/physics clock.
            cableTipPredictionStart = cableMotionFraction;
        }
        repaintPanel();
        presentationStateChanged();
    }
    void cancel()
    {
        ++gestureGeneration; menuPending = explicitMono = false;
        channelChoices.reset();
        armed = moved = settling = acceptedPointer = false; source = picked = target = clickOrigin = -1;
        pickedPartner = -1; stereoGesture = false;
        rejection.clear();
        if (gravityMoving) startCableMotionDriver(); else stopCableMotionDriver();
        repaintPanel();
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key.getKeyCode() == juce::KeyPress::escapeKey) { cancel(); presentationStateChanged(); return true; }
        if ((key.getKeyCode() == juce::KeyPress::leftKey || key.getKeyCode() == juce::KeyPress::rightKey) && !sockets.empty())
        {
            const int delta = key.getKeyCode() == juce::KeyPress::leftKey ? -1 : 1;
            selected = (selected + delta + int(sockets.size())) % int(sockets.size());
            for (size_t n = 0; n < sockets.size() && (!sockets[size_t(selected)].presented || (stereoBundling && hiddenSocketMember(size_t(selected)))); ++n)
                selected = (selected + delta + int(sockets.size())) % int(sockets.size());
            const auto reveal = onRevealSocket; juce::Component::SafePointer<MonoPatchPanel> safe(this);
            if (reveal) reveal(selected);
            if (safe) { safe->repaintPanel(); safe->presentationStateChanged(); } return true;
        }
        if (!isEnabled() || selected < 0 || size_t(selected) >= sockets.size()) return false;
        if (key.getKeyCode() != juce::KeyPress::returnKey && key.getKeyCode() != juce::KeyPress::spaceKey) return false;
        if (key.getKeyCode() == juce::KeyPress::returnKey && key.getModifiers().isShiftDown())
        { showConnectionModeMenu(selected); return true; }
        begin(selected);
        if (!armed) return true;
        showConnectionTargets(); return true;
    }
private:
    bool availableSocket(int index) const
    {
        return index >= 0 && size_t(index) < sockets.size() && sockets[size_t(index)].visible
            && !socketCovered(sockets[size_t(index)], cablePoint(index, false))
            && (!permitsHit || permitsHit(cablePoint(index, false)));
    }
    bool socketCovered(const Socket& socket, juce::Point<float> point) const
    {
        const auto* covers = socketCovers ? socketCovers(socket) : nullptr;
        return covers && covers->containsPoint(point.toInt());
    }
    void clipSocketCovers(juce::Graphics& g, int index) const
    {
        if (const auto* covers = socketCovers ? socketCovers(sockets[size_t(index)]) : nullptr)
            for (auto cover : *covers) g.excludeClipRegion(cover);
    }
    static void clipSocketInk(juce::Graphics& g, std::optional<juce::Graphics::ScopedSaveState>& saved,
        const juce::RectangleList<int>& covers, juce::Rectangle<float> ink)
    {
        // The machine's occlusions cover its whole rail. Most are outside the
        // ink of any particular jack and need not change the graphics clip.
        const auto bounds = ink.expanded(4.f).getSmallestIntegerContainer();
        for (auto cover : covers)
            if (cover.intersects(bounds))
            {
                if (!saved) saved.emplace(g);
                g.excludeClipRegion(cover);
            }
    }
    juce::PopupMenu::Options connectionMenuOptions(int index)
    {
        auto options = juce::PopupMenu::Options().withTargetComponent(this).withParentComponent(getParentComponent());
        if (index >= 0 && size_t(index) < sockets.size() && sockets[size_t(index)].visible)
        {
            const auto point = cablePoint(index, false);
            options = options.withTargetScreenArea(localAreaToGlobal(
                juce::Rectangle<float>(point.x - 8.f, point.y - 8.f, 16.f, 16.f).getSmallestIntegerContainer()));
        }
        return options;
    }
    static constexpr int insertEffectChoice = 4;
    bool canInsertEffectAt(int index) const
    {
        if (!availableSocket(index) || !pairedGeometry(index) || !onInsertBefore || !canInsertBefore) return false;
        const auto& socket = sockets[size_t(index)];
        return !socket.output && canInsertBefore(socket.machine, socket.port);
    }
    void insertEffectAt(int index)
    {
        if (!canInsertEffectAt(index)) { cancel(); return; }
        const auto socket = sockets[size_t(index)];
        const auto callback = onInsertBefore;
        cancel(); // The owner may rebuild or destroy this panel.
        callback(socket.machine, socket.port);
    }
    void showConnectionModeMenu(int index)
    {
        cancel(); selected = index;
        if (!isEnabled() || !availableSocket(index)) return;
        juce::PopupMenu menu; menu.addSectionHeader(sockets[size_t(index)].name);
        const int left = find(sockets[size_t(index)].machine, sockets[size_t(index)].output, 0, sockets[size_t(index)].port);
        const int right = find(sockets[size_t(index)].machine, sockets[size_t(index)].output, 1, sockets[size_t(index)].port);
        menu.addItem(1, juce::String::fromUTF8("普通立体声 · 整组 L/R"), stereoSocket(index));
        menu.addItem(2, juce::String::fromUTF8("仅左 L"), left >= 0 && sockets[size_t(left)].visible);
        menu.addItem(3, juce::String::fromUTF8("仅右 R"), right >= 0 && sockets[size_t(right)].visible);
        if (!sockets[size_t(index)].output && onInsertBefore && canInsertBefore)
        {
            menu.addSeparator();
            menu.addItem(insertEffectChoice, juce::String::fromUTF8("在此添加效果…"), canInsertEffectAt(index));
        }
        juce::Component::SafePointer<MonoPatchPanel> safe(this);
        const auto configuration = configurationGeneration, gesture = gestureGeneration;
        menuPending = true;
        menu.showMenuAsync(connectionMenuOptions(index),
            [safe, index, left, right, configuration, gesture](int choice)
            {
                if (!safe || !safe->isEnabled() || safe->configurationGeneration != configuration || safe->gestureGeneration != gesture) return;
                const juce::ScopeGuard refresh([safe] { if (safe) safe->presentationStateChanged(); });
                if (choice == insertEffectChoice) { safe->insertEffectAt(index); return; }
                if (choice < 1 || choice > 3) { safe->cancel(); return; }
                const int socket = choice == 1 ? index : choice == 2 ? left : right;
                if (!safe->availableSocket(socket) || (choice == 1 && !safe->stereoSocket(socket))) { safe->cancel(); return; }
                safe->beginConnection(socket, choice != 1);
                if (safe->armed) safe->showConnectionTargets();
            });
    }
    // The mixer shortcut only offers entire stereo channel paths. The
    // physical jacks keep their unrestricted machine and individual ports.
    std::optional<std::vector<ChannelJack>> channelChoices;
    juce::PopupMenu connectionTargetsMenu(std::vector<int>& targets) const
    {
        juce::PopupMenu menu;
        targets.clear();
        if (!armed) return menu;
        struct Choice { juce::String fullLabel, portLabel; };
        struct Group { juce::String machine, name; std::vector<size_t> choices; };
        std::vector<Choice> choices; std::vector<Group> groups;
        const auto& originSocket = sockets[size_t(source)];
        if (picked >= 0)
        {
            const auto receiver = cableViews[size_t(picked)].to;
            const auto& input = sockets[size_t(receiver)];
            const auto originName = originSocket.name + (!stereoGesture && originSocket.channel != input.channel
                ? juce::String::fromUTF8(originSocket.channel ? " · 右 R" : " · 左 L") : juce::String());
            menu.addSectionHeader(originName + juce::String::fromUTF8(" → ") + input.name
                + juce::String::fromUTF8(" · 输入 ") + juce::String(input.port + 1) + connectionLabel(receiver));
            if (stereoGesture && canInsertEffectAt(selected))
                menu.addItem(insertEffectChoice, juce::String::fromUTF8("在此添加效果…"));
            menu.addItem(1, juce::String::fromUTF8("拔出这根线"));
        }
        else menu.addSectionHeader(originSocket.name + juce::String::fromUTF8(originSocket.output
            ? " · 选择目标输入" : " · 选择来源输出"));
        // The menu can select logical jacks in another bank; the owner validates the resulting graph.
        for (size_t i = 0; i < sockets.size(); ++i)
        {
            const auto& socket = sockets[i];
            if (socket.output == sockets[size_t(source)].output || socket.machine == sockets[size_t(source)].machine || (!explicitMono && hiddenSocketMember(i))
                || (stereoGesture && sockets[size_t(source)].output && !pairedGeometry(int(i)))) continue;
            const ChannelJack* guided = nullptr;
            if (channelChoices)
            {
                if (socket.channel != 0 || !pairedGeometry(int(i))) continue;
                const auto found = std::find_if(channelChoices->begin(), channelChoices->end(), [&](const auto& entry)
                    { return entry.machine == socket.machine && (entry.multiple || socket.port == 0); });
                if (found == channelChoices->end()) continue;
                guided = &*found;
            }
            const int destination = !explicitMono && !stereoGesture && stereoSocket(int(i)) && monoDestinationChannel == 1
                ? socketPartners[i] : int(i);
            const auto candidate = candidateFor(destination);
            // Moving onto an already-fed input can amount to just unplugging
            // the old end. Keep that change behind the explicit Unplug action.
            if (candidate == cables || onlyUnplugs(candidate)) continue;
            if (validate && validate(candidate).isNotEmpty()) continue;
            targets.push_back(destination);
            bool occupied = false; for (const auto& cable : cables) occupied |= targetsSocket(cable, gestureInput(destination));
            const auto suffix = connectionLabel(destination) + (occupied ? juce::String::fromUTF8("（替换原线）") : juce::String());
            const auto& name = guided ? guided->name : socket.name;
            choices.push_back({name + (socket.output || (guided && !guided->multiple) ? juce::String() : juce::String::fromUTF8(" · ") + juce::String(socket.port + 1)) + suffix,
                juce::String::fromUTF8(socket.output ? "输出" : "输入 ") + (socket.output ? juce::String() : juce::String(socket.port + 1)) + suffix});
            auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& item) { return item.machine == socket.machine; });
            if (group == groups.end()) { groups.push_back({socket.machine, name, {}}); group = groups.end() - 1; }
            group->choices.push_back(choices.size() - 1);
        }
        if (picked >= 0 && !targets.empty()) menu.addSectionHeader(juce::String::fromUTF8("改接到"));
        // Only a real multiport choice needs another level. Keep simple
        // processor and output connections directly reachable in one click.
        // IDs still index every actual target, including folded/offscreen ports.
        for (const auto& group : groups)
        {
            if (group.choices.size() > 2)
            {
                juce::PopupMenu ports;
                for (const auto choice : group.choices) ports.addItem(10 + int(choice), choices[choice].portLabel);
                menu.addSubMenu(group.name, std::move(ports));
            }
            else for (const auto choice : group.choices) menu.addItem(10 + int(choice), choices[choice].fullLabel);
        }
        if (targets.empty() && picked < 0) menu.addItem(2, juce::String::fromUTF8(channelChoices
            ? "没有可直连的通道，请在高级接线中选择插孔" : "没有可连接的插孔"), false);
        return menu;
    }
    void showConnectionTargets(int pointerOrigin = -1)
    {
        if (!armed || !isEnabled()) return;
        if (explicitMono && !availableSocket(selected)) { cancel(); return; }
        std::vector<int> targets; auto menu = connectionTargetsMenu(targets);
        juce::Component::SafePointer<MonoPatchPanel> safe(this);
        const auto generation = gestureGeneration, configuration = configurationGeneration;
        const int origin = selected;
        menuPending = true;
        menu.showMenuAsync(connectionMenuOptions(pointerOrigin >= 0 ? pointerOrigin : selected),
            [safe, targets, generation, configuration, origin](int choice)
            {
                if (!safe || !safe->isEnabled() || !safe->armed || safe->gestureGeneration != generation || safe->configurationGeneration != configuration) return;
                const juce::ScopeGuard refresh([safe] { if (safe) safe->presentationStateChanged(); });
                if (safe->explicitMono && !safe->availableSocket(safe->selected)) { safe->cancel(); return; }
                if (choice == insertEffectChoice && safe->picked >= 0 && safe->stereoGesture)
                { safe->insertEffectAt(origin); return; }
                std::vector<Cable> candidate; bool chosen = false;
                if (choice == 1 && safe->picked >= 0)
                { candidate = safe->withoutPicked(); chosen = true; }
                else if (choice >= 10 && size_t(choice - 10) < targets.size())
                { candidate = safe->candidateFor(targets[size_t(choice - 10)]); chosen = true; }
                safe->cancel();
                if (chosen) safe->request(std::move(candidate));
            });
    }
public:
    void paint(juce::Graphics& g) override
    {
        std::optional<juce::Graphics::ScopedSaveState> hardwareClip;
        if (armed && moved) hardwareClip.emplace(g);
        if (excludeControls) excludeControls(g);
        if (excludeChassis)
        {
            // Engraved legends sit on their own face, beneath the cables and
            // any hardware in front. The chassis still clips the cable ink.
            if (stereoBundling)
            {
                juce::Graphics::ScopedSaveState legendPass(g);
                for (size_t i = 0; i < sockets.size(); ++i)
                {
                    const auto& socket = sockets[i];
                    if (!socket.visible || !socket.presented || hiddenSocketMember(i)) continue;
                    const bool paired = stereoSocket(int(i));
                    if (compactLegends && paired) continue;
                    const auto point = cablePoint(int(i), false);
                    const juce::Rectangle<float> ink{point.x - 8, point.y - 22, 16, 16};
                    if (!inkIntersectsClip(g, ink)) continue;
                    std::optional<juce::Graphics::ScopedSaveState> legendClip;
                    if (const auto* covers = socketCovers ? socketCovers(socket) : nullptr)
                    {
                        if (covers->containsPoint(point.toInt())) continue;
                        clipSocketInk(g, legendClip, *covers, ink);
                    }
                    paintSocketLegend(g, socket, point, paired);
                }
            }
            excludeChassis(g);
        }
        juce::Path revealArrows;
        const bool focused = hasKeyboardFocus(false);
        const int focus = hovered >= 0 ? hovered : focused ? selected : -1;
        {
            for (size_t i = 0; i < cables.size(); ++i)
            {
                if (hiddenPairMember(i)) continue;
                const auto& cable = cables[i]; const auto& view = cableViews[i];
                const int from = view.from, to = view.to;
                if (from < 0 || to < 0) continue;
                if (!sockets[size_t(from)].visible && !sockets[size_t(to)].visible) continue;
                if (((armed && moved) || settling) && (int(i) == picked || int(i) == pickedPartner)) continue;
                if (armed && moved && target >= 0 && rejection.isEmpty() && targetsSocket(cable, gestureInput(target))) continue;
                const auto shape = cableGeometry(i);
                const auto label = stereoBundling && !shape.stereo
                    ? juce::String(cable.sourceChannel ? "R" : "L") + (cable.sourceChannel == cable.destinationChannel ? "" : (cable.destinationChannel ? " → R" : " → L"))
                    : juce::String();
                paintCable(g, shape, from, to, focus == from || focus == to, label, attachedTo(cable, tracedMachine));
                for (int end : {from, to}) if (!sockets[size_t(end)].visible)
                {
                    const auto point = cablePoint(end, shape.stereo);
                    revealArrows.addTriangle(point.x - 4, point.y + 5, point.x + 4, point.y + 5, point.x, point.y - 3);
                }
            }
        }
        if (!revealArrows.isEmpty()) { g.setColour(hifi::copper); g.fillPath(revealArrows); }
        bool nativeJacks = false;
       #if JUCE_WINDOWS
        if (excludeChassis && !g.getInternalContext().isVectorDevice())
        {
            const auto type = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
            nativeJacks = type && type->getTypeID() == juce::NativeImageType{}.getTypeID();
        }
       #endif
        for (size_t i = 0; i < sockets.size(); ++i)
        {
            const auto& socket = sockets[i];
            if (!socket.visible || !socket.presented || hiddenSocketMember(i)) continue;
            const auto point = cablePoint(int(i), false); const bool paired = stereoSocket(int(i));
            // Include jack, seated plug, channel halo, fanout adapter and focus ring.
            const juce::Rectangle<float> ink{point.x - 24.f, point.y - 24.f, 48.f, 56.f};
            if (!inkIntersectsClip(g, ink)) continue;
            std::optional<juce::Graphics::ScopedSaveState> socketClip;
            if (const auto* covers = socketCovers ? socketCovers(socket) : nullptr)
            {
                if (covers->containsPoint(point.toInt())) continue;
                clipSocketInk(g, socketClip, *covers, ink);
            }
            const int count = seatedCableCount(int(i));
            const bool fineDetail = (!navigationPaintMode && (movingChassis.isEmpty() || movingChassis != socket.machine))
                || hovered == int(i) || (focused && selected == int(i));
            const bool lifted = ((armed && moved) || settling) && picked >= 0 &&
                (endsAt(cables[size_t(picked)], socket) || (paired && pickedPartner >= 0 && endsAt(cables[size_t(pickedPartner)], socket)));
            const bool replacing = armed && moved && target >= 0 && rejection.isEmpty()
                && (target == int(i) || (stereoGesture && pairedGeometry(target) && socketPartners[size_t(target)] == int(i)));
            const bool seated = count > 0 && !lifted && !replacing;
            const int channel = paired ? 2 : socket.channel;
            const bool stamped = (seated || count == 0)
                && (nativeJacks || (!fineDetail && navigationPaintMode && excludeChassis))
                && paintConnector(g, point, channel, seated, fineDetail, nativeJacks);
            if (!stamped)
            {
                if (fineDetail) hifi::audioJack(g, point, 6, count > 0);
                else paintMovingJack(g, point, count > 0);
                if (seated) plug(g, point, channel, true, fineDetail);
            }
            if (!excludeChassis && stereoBundling) paintSocketLegend(g, socket, point, paired);
            if (socket.output && count > 1)
            {
                // A physical mult adapter at the one output socket; never
                // pretend several plugs fit inside a single jack.
                g.setColour(juce::Colour(0xff292929)); g.fillRoundedRectangle(point.x - 11, point.y + 14, 22, 13, 3);
                g.setColour(hifi::copper); g.setFont(juce::Font(juce::FontOptions(9)));
                hifi::glowText(g, "x" + juce::String(count), {int(point.x - 11), int(point.y + 14), 22, 13}, g.getCurrentFont(), hifi::copper, juce::Justification::centred);
            }
            if (focused && selected == int(i))
            { g.setColour(hifi::accent); g.drawEllipse(point.x - 13, point.y - 13, 26, 26, 1.5f); }
        }
        if ((armed && moved) || settling)
        {
            if (source >= 0)
            {
                const bool paired = target < 0 ? stereoGesture : gestureStereo(target);
                const int channel = target >= 0 && !sockets[size_t(source)].output ? sockets[size_t(target)].channel : sockets[size_t(source)].channel;
                const bool landing = armed && target >= 0 && rejection.isEmpty();
                const auto end = landing ? cablePoint(target, paired) : predictedCableTip();
                const auto from = cablePoint(source, paired);
                const auto& socket = sockets[size_t(source)];
                paintCable(g, geometry(from, end, socket.visible, true,
                    limitedSlack(slackFor(from, end, paired ? 0 : channel)), paired), source, landing ? target : -1, false,
                    stereoBundling && !paired ? juce::String(channel ? "R" : "L") : juce::String());
                if (landing)
                {
                    juce::Graphics::ScopedSaveState plugInk(g);
                    clipSocketCovers(g, target);
                    plug(g, end, paired ? 2 : channel, false);
                }
                else plug(g, end, paired ? 2 : channel, false);
            }
            if (armed && moved)
            {
                const auto colour = rejection.isNotEmpty() ? juce::Colour(0xffcf9386) : hifi::copper;
                if (target >= 0)
                {
                    juce::Graphics::ScopedSaveState ringInk(g);
                    clipSocketCovers(g, target);
                    const auto point = cablePoint(target, stereoGesture);
                    g.setColour(colour);
                    g.drawEllipse(point.x - 14, point.y - 14, 28, 28, 2);
                }
                juce::String caption = rejection;
                if (caption.isEmpty() && target >= 0)
                {
                    const auto& input = sockets[size_t(target)];
                    bool occupied = false; for (const auto& cable : cables) occupied |= targetsSocket(cable, gestureInput(target));
                    caption = juce::String::fromUTF8(occupied ? "松手替换原线 · " : "松手接到 ") + input.name
                        + (input.output ? juce::String() : juce::String::fromUTF8(" · ") + juce::String(input.port + 1)) + connectionLabel(target);
                }
                else if (caption.isEmpty()) caption = juce::String::fromUTF8(picked >= 0 ? "松手拔出这一根线 · Esc 取消"
                    : sockets[size_t(source)].output ? "拖到输入插孔 · Esc 取消" : "拖到输出插孔 · Esc 取消");
                // The drag readout belongs above the hardware, inside its own viewport.
                hardwareClip.reset();
                const auto visible = captionBounds.isEmpty() ? getLocalBounds().reduced(12) : captionBounds;
                if (!g.reduceClipRegion(visible)) return;
                const auto box = juce::Rectangle<int>(juce::jmin(360, visible.getWidth()), 40)
                    .withPosition(tip.toInt().translated(18, 18)).constrainedWithin(visible);
                hifi::chassis(g, box); g.setColour(colour); g.setFont(juce::Font(juce::FontOptions(12)));
                hifi::glowText(g, caption, box.reduced(9, 0), g.getCurrentFont(), colour, juce::Justification::centredLeft);
            }
        }
    }
private:
    struct CableView
    {
        int from = -1, to = -1, partner = -1, motionFrames = 0;
        float slack = 0, targetSlack = 0, velocity = 0, lastMotionSlack = 0, damageStartSlack = 0;
    };
    bool pairedGeometry(int index) const noexcept
    {
        if (!stereoBundling || index < 0 || size_t(index) >= socketPartners.size()) return false;
        const int mate = socketPartners[size_t(index)];
        return mate >= 0 && sockets[size_t(index)].point == sockets[size_t(mate)].point
            && sockets[size_t(index)].visible == sockets[size_t(mate)].visible;
    }
    bool stereoSocket(int index) const noexcept
    {
        // OUTPUT keeps its one stereo jack, including fanout with an existing
        // mono branch. Exceptional INPUTs expose L/R taps for precise repair.
        return pairedGeometry(index) && (sockets[size_t(index)].output || !exceptionalSockets[size_t(index)]);
    }
    bool hiddenSocketMember(size_t index) const noexcept
    { return stereoSocket(int(index)) && sockets[index].channel == 1; }
    bool bundledCable(size_t index) const noexcept
    {
        if (!stereoBundling || index >= cableViews.size()) return false;
        const auto& view = cableViews[index];
        return view.partner >= 0 && cableViews[size_t(view.partner)].partner == int(index)
            && pairedGeometry(view.from) && pairedGeometry(view.to);
    }
    bool hiddenPairMember(size_t index) const noexcept
    { return bundledCable(index) && cables[index].sourceChannel == 1; }
    int seatedCableCount(int index) const noexcept
    {
        const auto& socket = sockets[size_t(index)];
        const bool paired = stereoSocket(index);
        int count = 0;
        for (const size_t c : incidentCables[size_t(index)])
        {
            if (paired ? !hiddenPairMember(c)
                       : (socket.output ? cables[c].sourceChannel : cables[c].destinationChannel) == socket.channel)
                ++count;
        }
        return count;
    }
    juce::Point<float> cablePoint(int index, bool bundled) const noexcept
    {
        const auto& socket = sockets[size_t(index)];
        // Existing exceptional wiring has an explicit L/R breakout. Its two
        // hit targets are distinct even though the owner's physical jack is one.
        return !bundled && !socket.output && pairedGeometry(index) && exceptionalSockets[size_t(index)]
            ? socket.point.translated(socket.channel ? 9.f : -9.f, 0) : socket.point;
    }
    bool targetsSocket(const Cable& cable, int destination) const noexcept
    {
        const auto& socket = sockets[size_t(destination)];
        return stereoGesture && pairedGeometry(destination)
            ? cable.destination == socket.machine && cable.inputPort == socket.port : endsAt(cable, socket);
    }
    juce::String connectionLabel(int destination) const
    { return juce::String::fromUTF8(stereoGesture && pairedGeometry(destination) ? " / 立体声" : sockets[size_t(destination)].channel ? " / 右 R" : " / 左 L"); }
    void refreshExceptionalSockets()
    {
        exceptionalSockets.assign(sockets.size(), false);
        if (!stereoBundling) return;
        for (size_t i = 0; i < cableViews.size(); ++i) if (!bundledCable(i))
            for (int end : {cableViews[i].from, cableViews[i].to}) if (pairedGeometry(end))
            { exceptionalSockets[size_t(end)] = true; exceptionalSockets[size_t(socketPartners[size_t(end)])] = true; }
    }
    void rebuildViews()
    {
        socketPartners.assign(sockets.size(), -1);
        incidentCables.clear();
        incidentCables.resize(sockets.size());
        for (size_t i = 0; i < sockets.size(); ++i)
        {
            const auto& socket = sockets[i];
            if (socket.channel == 0 || socket.channel == 1)
                socketPartners[i] = find(socket.machine, socket.output, 1 - socket.channel, socket.port);
            // This list describes logical jacks. A camera move can split or
            // bundle their contacts without changing which edges touch them.
            for (size_t c = 0; c < cables.size(); ++c)
                if (socket.output ? cables[c].source == socket.machine
                                  : cables[c].destination == socket.machine && cables[c].inputPort == socket.port)
                    incidentCables[i].push_back(c);
        }
        cableViews.assign(cables.size(), {});
        for (size_t i = 0; i < cables.size(); ++i)
        {
            const auto& cable = cables[i]; auto& view = cableViews[i];
            view.from = find(cable.source, true, cable.sourceChannel, 0);
            view.to = find(cable.destination, false, cable.destinationChannel, cable.inputPort);
            if (cable.sourceChannel != 0 || cable.destinationChannel != 0) continue;
            for (size_t j = 0; j < cables.size(); ++j)
                if (cables[j].source == cable.source && cables[j].destination == cable.destination
                    && cables[j].inputPort == cable.inputPort && cables[j].sourceChannel == 1 && cables[j].destinationChannel == 1)
                { view.partner = int(j); cableViews[j].partner = int(i); break; }
        }
        refreshExceptionalSockets(); gravityMoving = false;
        for (auto& view : cableViews) if (view.from >= 0 && view.to >= 0) view.lastMotionSlack = view.slack = view.targetSlack = restingSlack(view);
        if (!armed && !settling) stopCableMotionDriver();
    }
    static float slackFor(juce::Point<float> from, juce::Point<float> to, int channel) noexcept
    { return juce::jlimit(26.f, 145.f, from.getDistanceFrom(to) * .18f + 24.f) + channel * 7.f; }
    float limitedSlack(float natural) const noexcept
    { return cableDropLimit < 0 ? natural : cableDropLimit * natural / (natural + 60.f); }
    float restingSlack(const CableView& view) const noexcept
    {
        const auto index = size_t(&view - cableViews.data()); const bool bundled = bundledCable(index);
        return limitedSlack(slackFor(cablePoint(view.from, bundled), cablePoint(view.to, bundled), bundled ? 0 : cables[index].sourceChannel));
    }
    CableGeometry geometry(juce::Point<float> from, juce::Point<float> to, bool fromVisible, bool toVisible,
                           float slack, bool stereo) const noexcept
    {
        const auto start = from.translated(0, fromVisible ? 9.f : 0.f), end = to.translated(0, toVisible ? 9.f : 0.f);
        const float anchorBottom = juce::jmax(start.y, end.y);
        const float bottom = cableDropLimit < 0 ? anchorBottom + slack
            : juce::jmax(anchorBottom, juce::jmin(float(getHeight() - 3), anchorBottom + juce::jmin(slack, cableDropLimit)));
        return {start, {start.x, bottom}, {end.x, bottom}, end, stereo};
    }
    static bool endsAt(const Cable& cable, const Socket& socket)
    { return cable.destination == socket.machine && cable.destinationChannel == socket.channel && cable.inputPort == socket.port; }
    int find(const juce::String& id, bool output, int channel, int port) const
    {
        for (size_t i = 0; i < sockets.size(); ++i)
            if (sockets[i].machine == id && sockets[i].output == output && sockets[i].channel == channel && sockets[i].port == port) return int(i);
        return -1;
    }
    bool gestureStereo(int other) const noexcept
    { return stereoGesture && (sockets[size_t(source)].output || pairedGeometry(other)); }
    int gestureInput(int other) const noexcept
    {
        if (sockets[size_t(source)].output) return other;
        return stereoGesture && !pairedGeometry(other) && sockets[size_t(other)].channel == 1
            ? socketPartners[size_t(source)] : source;
    }
    int nearest(juce::Point<float> point, bool targetsOnly) const
    {
        int best = -1; float distance = (std::numeric_limits<float>::max)();
        bool checkedPointer = false;
        const auto radius = (targetsOnly ? 20.f : 14.f) / viewScale;
        for (size_t i = 0; i < sockets.size(); ++i)
        {
            if (!sockets[i].visible || !sockets[i].presented || hiddenSocketMember(i)) continue;
            if (targetsOnly && (!armed || sockets[i].output == sockets[size_t(source)].output)) continue;
            const auto position = cablePoint(int(i), false);
            const auto& hit = sockets[i].hitBounds;
            if (!hit.isEmpty() && !hit.contains(point)) continue;
            float delta = point.getDistanceFrom(position);
            // A distant contact cannot be hit at its jack or seated plug. Do
            // this before the original occupancy scan; explicit cells may be
            // displaced from the centre and retain their own admission rule.
            if (hit.isEmpty() && delta >= radius
                && (targetsOnly || point.getDistanceFrom(position.translated(0, 9)) >= radius)) continue;
            if (!targetsOnly)
            {
                const auto& socket = sockets[i];
                const auto& incident = incidentCables[i];
                const bool occupied = std::any_of(incident.begin(), incident.end(), [&](size_t c)
                { return (socket.output ? cables[c].sourceChannel : cables[c].destinationChannel) == socket.channel; });
                if (occupied) delta = juce::jmin(delta, point.getDistanceFrom(position.translated(0, 9)));
            }
            if (hit.isEmpty() ? delta >= radius : !hit.contains(point)) continue;
            if (socketCovered(sockets[i], position) || socketCovered(sockets[i], point)) continue;
            if (delta < distance)
            {
                // The exposed fringe of a hidden jack must not capture the
                // pointer or become a drop target. Use the same centre test
                // as the keyboard, after the cheap geometric rejection.
                if (permitsHit && !checkedPointer)
                {
                    if (!permitsHit(point)) return -1;
                    checkedPointer = true;
                }
                if (permitsHit && position != point && !permitsHit(position)) continue;
                best = targetsOnly && armed && !stereoGesture && stereoSocket(int(i)) && monoDestinationChannel == 1
                    ? socketPartners[i] : int(i);
                distance = delta;
            }
        }
        return best;
    }
    std::vector<Cable> candidateFor(int destination) const
    {
        const int inputIndex = gestureInput(destination);
        const int outputIndex = sockets[size_t(source)].output ? source : destination;
        if (gestureStereo(destination))
        {
            if (!pairedGeometry(outputIndex) || !pairedGeometry(inputIndex)) return cables;
            const auto& input = sockets[size_t(inputIndex)]; const auto& output = sockets[size_t(outputIndex)];
            const std::array<Cable, 2> replacement{{{output.machine, input.machine, 0, 0, input.port},
                {output.machine, input.machine, 1, 1, input.port}}};
            int positions[2]{-1, -1}; bool existing[2]{};
            for (size_t i = 0; i < cables.size(); ++i)
            {
                const auto& cable = cables[i];
                if (cable.destination == input.machine && cable.inputPort == input.port
                    && cable.destinationChannel >= 0 && cable.destinationChannel < 2)
                    positions[cable.destinationChannel] = int(i);
                for (int ch = 0; ch < 2; ++ch) existing[ch] |= cable == replacement[size_t(ch)];
            }
            if (existing[0] && existing[1] && (picked < 0
                || (cables[size_t(picked)] == replacement[size_t(cables[size_t(picked)].destinationChannel)]
                    && pickedPartner >= 0 && cables[size_t(pickedPartner)] == replacement[size_t(cables[size_t(pickedPartner)].destinationChannel)]))) return cables;
            for (int ch = 0; ch < 2; ++ch) if (positions[ch] < 0)
                for (int old : {picked, pickedPartner}) if (old >= 0 && cables[size_t(old)].destinationChannel == ch) positions[ch] = old;
            std::vector<Cable> candidate; candidate.reserve(cables.size() + 2);
            for (size_t i = 0; i < cables.size(); ++i)
            {
                if (int(i) == positions[0]) candidate.push_back(replacement[0]);
                else if (int(i) == positions[1]) candidate.push_back(replacement[1]);
                else if (int(i) != picked && int(i) != pickedPartner && !targetsSocket(cables[i], inputIndex)) candidate.push_back(cables[i]);
            }
            for (int ch = 0; ch < 2; ++ch) if (positions[ch] < 0) candidate.push_back(replacement[size_t(ch)]);
            return candidate;
        }
        const auto& input = sockets[size_t(inputIndex)]; const auto& output = sockets[size_t(outputIndex)];
        const Cable replacement{output.machine, input.machine, output.channel, input.channel, input.port};
        if (picked >= 0 && cables[size_t(picked)] == replacement) return cables;
        if (picked < 0) for (const auto& cable : cables) if (cable == replacement) return cables;
        int position = picked;
        for (size_t i = 0; i < cables.size(); ++i) if (endsAt(cables[i], input)) { position = int(i); break; }
        std::vector<Cable> candidate;
        for (size_t i = 0; i < cables.size(); ++i)
        {
            if (int(i) == position) candidate.push_back(replacement);
            else if (int(i) != picked && !endsAt(cables[i], input)) candidate.push_back(cables[i]);
        }
        if (position < 0) candidate.push_back(replacement);
        return candidate;
    }
    std::vector<Cable> withoutPicked() const
    {
        std::vector<Cable> candidate; candidate.reserve(cables.size());
        for (size_t i = 0; i < cables.size(); ++i) if (int(i) != picked && int(i) != pickedPartner) candidate.push_back(cables[i]);
        return candidate;
    }
    bool onlyUnplugs(const std::vector<Cable>& candidate) const
    {
        if (picked < 0 || candidate.size() + (pickedPartner >= 0 ? 2u : 1u) != cables.size()) return false;
        auto next = candidate.begin();
        for (size_t i = 0; i < cables.size(); ++i)
        {
            if (int(i) == picked || int(i) == pickedPartner) continue;
            if (cables[i] != *next) return false;
            ++next;
        }
        return true;
    }
    void request(std::vector<Cable> candidate)
    {
        if (validate) if (const auto error = validate(candidate); error.isNotEmpty())
        { if (onNotice) onNotice(error); return; }
        if (candidate == cables) return;
        const auto callback = onChange; const auto generation = configurationGeneration, gesture = gestureGeneration;
        juce::Component::SafePointer<MonoPatchPanel> safe(this);
        juce::MessageManager::callAsync([safe, callback, generation, gesture, candidate = std::move(candidate)]
        { if (safe && safe->isEnabled() && safe->configurationGeneration == generation && safe->gestureGeneration == gesture && callback) callback(candidate); });
    }
    struct SocketLegendRaster
    {
        juce::Image image;juce::Font font;int backend=0;
    };
    std::array<SocketLegendRaster,6> socketLegendRasters;
    struct SocketLegendGlyph
    {
        juce::Font font;
        juce::GlyphArrangement glyph;
    };
    std::array<SocketLegendGlyph, 6> socketLegendGlyphs;
    void lookAndFeelChanged() override { socketLegendRasters = {}; socketLegendGlyphs = {}; repaint(); }
    void paintSocketLegend(juce::Graphics& g, const Socket& socket, juce::Point<float> point, bool paired)
    {
        if (compactLegends && paired) return;
        g.setFont(juce::Font(juce::FontOptions(compactLegends ? 7.f : 8.f)));
        drawSocketLegend(g, paired ? 2 : socket.channel, compactLegends,
            {int(point.x - 5), int(point.y - (compactLegends ? 15 : 19)), 10, 10});
    }
    void drawSocketLegend(juce::Graphics& g,int channel,bool compact,juce::Rectangle<int> box)
    {
        channel=juce::jlimit(0,2,channel);
        const auto text=juce::String(channel==2?"S":channel==1?"R":"L");
        const auto font=g.getCurrentFont();
        const auto direct=[&]{hifi::glowText(g,text,box,font,hifi::copper,juce::Justification::centred);};
        auto& context = g.getInternalContext();
        const float scale = context.getPhysicalPixelScaleFactor();
        const bool projectedScale = scale == 1.25f || scale == 1.5f || scale == 1.75f || scale == 2.f;
        if ((navigationPaintMode || excludeChassis) && !context.isVectorDevice()
            && projectedScale && box.getWidth() == 10 && box.getHeight() == 10)
        {
            // Keep glowText's clipped-pass colour for stationary node legends.
            if (!navigationPaintMode && !g.clipRegionIntersects(box.expanded(1)))
            {
                g.setColour(hifi::copper);
                return;
            }
            // The anchors have already been projected. Submit the same glyph
            // at each halo offset without changing the graphics clip/transform.
            auto& shape = socketLegendGlyphs[size_t(channel + (compact ? 3 : 0))];
            if (shape.glyph.getNumGlyphs() == 0 || shape.font != font)
            {
                shape.font = font;
                shape.glyph.clear();
                shape.glyph.addCurtailedLineOfText(font, text, 0, 0, 10, true);
                shape.glyph.justifyGlyphs(0, shape.glyph.getNumGlyphs(), 0, 0, 10, 10, juce::Justification::centred);
            }
            const auto anchor = box.getPosition().toFloat();
            if (hifi::copper.getBrightness() > .50f)
            {
                g.setColour(hifi::copper.withMultipliedAlpha(.060f));
                for (const auto offset : hifi::textHaloOffsets)
                    shape.glyph.draw(g, juce::AffineTransform::translation(anchor + offset));
            }
            g.setColour(hifi::copper);
            shape.glyph.draw(g, juce::AffineTransform::translation(anchor));
            return;
        }
        // Socket anchors already project through the camera. Only reuse a
        // unit-density, integer-position legend; other densities remain vector.
        if(g.getInternalContext().isVectorDevice() || g.getInternalContext().getPhysicalPixelScaleFactor()!=1.f)
        {direct();return;}
        for(auto* c=static_cast<juce::Component*>(this);c;c=c->getParentComponent())
            if(!c->getTransform().isIdentity()){direct();return;}
        auto type=g.getInternalContext().getPreferredImageTypeForTemporaryImages();
        if(!type){direct();return;}
        auto& stamp=socketLegendRasters[size_t(channel+(compact?3:0))];
        if(!stamp.image.isValid() || stamp.font!=font || stamp.backend!=type->getTypeID())
        {
            // Keep JUCE's default backup: a lost native bitmap must retain its pixels.
            juce::Image fresh(juce::Image::ARGB,14,14,true,*type);
            if(!fresh.isValid()){direct();return;}
            {juce::Graphics ink(fresh);hifi::glowText(ink,text,{2,2,10,10},font,hifi::copper,juce::Justification::centred);}
            stamp.image=std::move(fresh);stamp.font=font;stamp.backend=type->getTypeID();
        }
        // A nearby plug can finish with a translucent seam. A clipped repaint
        // may skip that plug entirely. The legend must keep its own opacity.
        g.setColour(hifi::copper);
        g.drawImageAt(stamp.image,box.getX()-2,box.getY()-2);
    }
    static void plug(juce::Graphics& g, juce::Point<float> point, int channel, bool seated, bool fineDetail = true)
    {
        const float x = point.x, y = point.y;
        const float bodyH = seated ? 9.f : 17.f;
        const float shellH = seated ? 6.6f : 11.5f;
        if (!seated)
        {
            juce::ColourGradient tip(juce::Colour(0xffb8ae94), -3, -11,
                juce::Colour(0xff5f5849), 3, -11, false);
            tip.addColour(.28, juce::Colour(0xfff0e8d2));
            tip.addColour(.6, juce::Colour(0xff9b9279));
            hifi::setLocalGradient(g,tip,point); g.fillRoundedRectangle(x - 3, y - 11, 6, 13, 2);
            g.setColour(juce::Colour(0xfffff4d6).withAlpha(.4f)); g.fillRect(x - 2.f, y - 9.5f, 1.f, 9.f);
            g.setColour(juce::Colours::black.withAlpha(.22f)); g.fillRect(x + 2.f, y - 9.5f, 1.f, 9.f);
            g.setColour(juce::Colour(0xff151515)); g.fillRect(x - 3, y - 5, 6.f, 1.f);
            if (channel == 2) g.fillRect(x - 3, y - 8, 6.f, 1.f);
        }
        // rubber strain relief under the metal cap
        const auto relief = juce::Rectangle<float>(x - 3.6f, y + shellH - 1.f, 7.2f, bodyH - shellH + 1.f);
        static const juce::ColourGradient rubber(juce::Colour(0xff3a3833), 0, 0,
            juce::Colour(0xff121210), 7.2f, 0, false);
        hifi::setLocalGradient(g, rubber, {relief.getX(), 0});
        g.fillRoundedRectangle(relief, 1.2f);
        if (fineDetail)
        {
            g.setColour(juce::Colour(0xff8c8270).withAlpha(.3f));
            g.fillRect(relief.getX() + .8f, relief.getY() + 1.6f, .8f, relief.getHeight() - 2.4f);
        }
        if (!seated)
        {
            g.setColour(juce::Colours::black.withAlpha(.5f));
            g.fillRect(x - 3.6f, y + 13.5f, 7.2f, .7f);
            g.fillRect(x - 3.6f, y + 15.5f, 7.2f, .7f);
        }
        // right-angle cap shell, lit from the upper left
        static const auto shell = []
        {
            juce::ColourGradient gradient(juce::Colour(0xff9d9889), -5, 0, juce::Colour(0xff2a2c2b), 5, 0, false);
            gradient.addColour(.2, juce::Colour(0xffd9d2bd));
            gradient.addColour(.5, juce::Colour(0xff97968d));
            return gradient;
        }();
        hifi::setLocalGradient(g, shell, point); g.fillRoundedRectangle(x - 5, y, 10, shellH, 2.f);
        g.setColour(juce::Colours::black.withAlpha(.5f));
        g.drawRoundedRectangle(x - 4.6f, y + .4f, 9.2f, shellH - .8f, 1.8f, .8f);
        if (fineDetail)
        {
            g.setColour(juce::Colour(0xfffff1d0).withAlpha(.28f)); g.fillRect(x - 3.5f, y + .6f, 7.f, .8f);
            g.setColour(juce::Colours::black.withAlpha(.25f)); g.fillRect(x + 3.6f, y + 1.5f, .8f, shellH - 3.f);
        }
        // colour band
        g.setColour(juce::Colour(channel == 1 ? 0xff9a6f72 : 0xffc7b99a));
        g.fillRect(x - 4.3f, y + 3.f, 8.6f, 2.f);
        if (fineDetail)
        {
            g.setColour(juce::Colours::white.withAlpha(.2f)); g.fillRect(x - 4.3f, y + 3.f, 8.6f, .6f);
            g.setColour(juce::Colours::black.withAlpha(.3f)); g.fillRect(x - 4.3f, y + 4.3f, 8.6f, .7f);
        }
        // seams
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.fillRect(x - 4.6f, y + shellH - .8f, 9.2f, .8f);
        if (!seated) { g.setColour(juce::Colours::black.withAlpha(.4f)); g.fillRect(x - 4.6f, y + 8.f, 9.2f, .7f); }
    }
    std::array<juce::Image, 3> movingConnectors;
    std::array<juce::Image, 6> nativeConnectors;
    bool paintConnector(juce::Graphics& g, juce::Point<float> point, int channel, bool seated,
                        bool fineDetail, bool native)
    {
        constexpr int density = 3;
        auto& context = g.getInternalContext();
        const auto scale = context.getPhysicalPixelScaleFactor();
        if (context.isVectorDevice() || !std::isfinite(scale) || scale <= 0.f || scale > density) return false;
        // Only the nickel ring and the seated plug are fixed. The point,
        // shadows cast by other units, cable and interaction remain live.
        // Seated stereo and left plugs share the same colour band.
        const size_t index = seated ? size_t(channel == 1) : 2;
        auto& image = native ? nativeConnectors[index + (fineDetail ? 3 : 0)] : movingConnectors[index];
        if (!image.isValid())
        {
            juce::Image stamp(juce::Image::ARGB, 24 * density, 24 * density, true, juce::SoftwareImageType{});
            if (!stamp.isValid()) return false;
            {
                juce::Graphics ink(stamp);
                ink.addTransform(juce::AffineTransform::scale(float(density)));
                if (fineDetail) hifi::audioJack(ink, {12, 12}, 6, seated);
                else paintMovingJack(ink, {12, 12}, seated);
                if (seated) plug(ink, {12, 12}, channel, true, fineDetail);
            }
            // Close the CPU writer before uploading. Keep JUCE's native
            // backup so display changes and device loss can recover.
            image = native ? juce::NativeImageType{}.convert(stamp) : std::move(stamp);
            if (!image.isValid()) return false;
        }
        g.setOpacity(1.f);
        g.drawImageTransformed(image, juce::AffineTransform::scale(1.f / density).translated(point.x - 12, point.y - 12));
        return true;
    }
    static void paintMovingJack(juce::Graphics& g, juce::Point<float> point, bool plugged)
    {
        // Keep the stationary jack's outline and nickel ring. At small zooms
        // in motion, the engraved highlights and recess shading add little.
        constexpr float radius = 6.f;
        const auto ring = juce::Rectangle<float>(point.x - radius, point.y - radius, radius * 2, radius * 2);
        static const auto nickel = []
        {
            juce::ColourGradient gradient(juce::Colour(0xffe2dac6), 0, 0, juce::Colour(0xff4d473c), 12, 12, false);
            gradient.addColour(.32, juce::Colour(0xffbdb4a0));
            gradient.addColour(.62, juce::Colour(0xff8b8474));
            return gradient;
        }();
        g.setColour(juce::Colours::black.withAlpha(.7f));
        g.fillEllipse(ring.expanded(1.2f).translated(0, 1));
        hifi::setLocalGradient(g, nickel, ring.getPosition());
        g.fillEllipse(ring);
        g.setColour(juce::Colour(0xff17150f));
        g.fillEllipse(ring.reduced(radius * .24f));
        g.setColour(juce::Colour(0xff060605));
        g.fillEllipse(ring.reduced(radius * .39f));
        if (plugged)
        {
            g.setColour(juce::Colour(0xff9a927f));
            g.fillEllipse(ring.reduced(radius * .43f));
            g.setColour(juce::Colour(0xff151410));
            g.fillEllipse(ring.reduced(radius * .43f + 1.f));
        }
    }
    static bool inkIntersectsClip(juce::Graphics& g, juce::Rectangle<float> ink)
    {
        const float scale = g.getInternalContext().getPhysicalPixelScaleFactor();
        // At an unsupported/degenerate transform keep the original rendering.
        if (!std::isfinite(scale) || scale < .0001f) return true;
        return g.clipRegionIntersects(ink.expanded(2.f / scale).getSmallestIntegerContainer());
    }
    using CableHull = std::array<juce::Point<double>,4>;
    static std::array<CableHull,2> splitCableHull(const CableHull& p) noexcept
    {
        const auto a=(p[0]+p[1])*.5,b=(p[1]+p[2])*.5,c=(p[2]+p[3])*.5;
        const auto d=(a+b)*.5,e=(b+c)*.5,middle=(d+e)*.5;
        return {CableHull{p[0],a,d,middle}, CableHull{middle,e,c,p[3]}};
    }
    static bool curveInkIntersectsClip(juce::Graphics& g, const CableHull& p, int depth)
    {
        const auto scale=g.getInternalContext().getPhysicalPixelScaleFactor();
        if(!std::isfinite(scale) || scale<.0001f)return true;
        for(const auto& point:p)if(!std::isfinite(point.x) || !std::isfinite(point.y))return true;
        // The fixed 4.2/3.6px cable material extends at most 5.41px, including
        // the translated widest shadow. Labels are checked separately below.
        const auto ink=juce::Rectangle<double>::findAreaContainingPoints(p.data(),4).expanded(6.+2./scale);
        if(!g.clipRegionIntersects(ink.getSmallestIntegerContainer()))return false;
        if(depth==0)return true;
        const auto halves = splitCableHull(p);
        return curveInkIntersectsClip(g, halves[0], depth - 1) || curveInkIntersectsClip(g, halves[1], depth - 1);
    }
    void paintCable(juce::Graphics& g, const CableGeometry& shape, int start, int end,
        bool highlighted, const juce::String& label, bool traced = false) const
    {
        // The cubic and its label stay within this padded control-point hull.
        const std::array<juce::Point<float>, 4> hull{shape.from, shape.controlFrom, shape.controlTo, shape.to};
        const auto inkBounds = juce::Rectangle<float>::findAreaContainingPoints(hull.data(), int(hull.size()))
            .expanded(24.f);
        if (!inkIntersectsClip(g, inkBounds)) return;
        RailClipState railClip;
        if (clipCableAtRails)
            clipCableAtRails(g, railClip, sockets[size_t(start)], cablePoint(start, shape.stereo),
                end >= 0 ? &sockets[size_t(end)] : nullptr, end >= 0 ? cablePoint(end, shape.stereo) : juce::Point<float>{},
                inkBounds);
        if(!g.getClipBounds().toFloat().contains(inkBounds))
        {
            const auto middle=(shape.from+shape.controlFrom*3.f+shape.controlTo*3.f+shape.to)*.125f;
            const auto labelInk=juce::Rectangle<int>(label.length()>1?38:16,14).withCentre(middle.toInt()).toFloat().expanded(6.f);
            const bool labelVisible=label.isNotEmpty() && inkIntersectsClip(g,labelInk);
            const std::array<juce::Point<double>,4> points{shape.from.toDouble(),shape.controlFrom.toDouble(),shape.controlTo.toDouble(),shape.to.toDouble()};
            if(!labelVisible && !curveInkIntersectsClip(g,points,2))return;
        }
        juce::Path path; path.startNewSubPath(shape.from);
        // A cable hangs between its actual sockets. There is no remote routing
        // gutter: moving a machine changes this geometry, never the connection.
        path.cubicTo(shape.controlFrom, shape.controlTo, shape.to);
        const bool movingLead = movingChassis.isNotEmpty() && (movingChassis == sockets[size_t(start)].machine
            || (end >= 0 && movingChassis == sockets[size_t(end)].machine));
        hifi::patchCable(g, path, shape.stereo ? 4.2f : 3.6f, (!navigationPaintMode && !movingLead) || highlighted);
        if (highlighted || traced)
        {
            g.setColour(hifi::copper.withAlpha(highlighted ? .8f : .72f));
            g.strokePath(path, juce::PathStrokeType(highlighted ? 1.3f : 1.7f));
        }
        if (label.isNotEmpty())
        {
            const auto middle = (shape.from + shape.controlFrom * 3.f + shape.controlTo * 3.f + shape.to) * .125f;
            const int width = label.length() > 1 ? 38 : 16;
            const auto box = juce::Rectangle<int>(width, 14).withCentre(middle.toInt());
            g.setColour(juce::Colour(0xff202421)); g.fillRoundedRectangle(box.toFloat(), 3);
            g.setColour(hifi::copper); g.setFont(juce::Font(juce::FontOptions(8))); hifi::glowText(g, label, box, g.getCurrentFont(), hifi::copper, juce::Justification::centred);
        }
    }
    static std::array<double,4> cableFractionTransition(double fraction)
    {
        if(!std::isfinite(fraction) || fraction<=0.)return {1.,0.,0.,1.};
        if(fraction>=1.)return {.864,.68,-.136,.68};
        // M has determinant .68 and complex conjugate eigenvalues r*exp(+/-i*theta).
        // This real fractional power predicts a display pose, never the authoritative float state.
        const double r=std::sqrt(.68),cosTheta=.772/r,theta=std::acos(cosTheta);
        const double decay=std::pow(r,fraction),c=std::cos(theta*fraction),s=std::sin(theta*fraction)/std::sin(theta);
        return {decay*(c+s*(.864/r-cosTheta)),decay*s*.68/r,decay*s*(-.136)/r,decay*(c+s*(.68/r-cosTheta))};
    }
    float predictedCableSlack(const CableView& view) const noexcept
    {
        if(cableMotionFraction<=0.)return view.slack;
        const auto nextVelocity=(view.velocity+(view.targetSlack-view.slack)*.2f)*.68f;
        const auto nextSlack=juce::jmax(0.f,view.slack+nextVelocity);
        if(view.motionFrames+1>=18 || (std::abs(view.targetSlack-nextSlack)<.15f && std::abs(nextVelocity)<.15f))
            return view.slack+(view.targetSlack-view.slack)*float(cableMotionFraction);
        return juce::jmax(0.f,float(view.targetSlack+cableMotionTransition[0]*(double(view.slack)-view.targetSlack)+cableMotionTransition[1]*view.velocity));
    }
    juce::Point<float> predictedCableTip() const noexcept
    {
        if(!settling || cableMotionFraction<=0.)return tip;
        const int end=picked>=0 && size_t(picked)<cableViews.size()?cableViews[size_t(picked)].to:source;
        if(end<0 || size_t(end)>=sockets.size())return tip;
        const auto destination=cablePoint(end,stereoGesture);
        const auto fraction=settleFrames==0 ? juce::jlimit(0.,1.,(cableMotionFraction-cableTipPredictionStart)
            /juce::jmax(1.e-9,1.-cableTipPredictionStart)) : cableMotionFraction;
        const auto nextVelocity=(velocity+(destination-tip)*.2f)*.68f;
        const auto nextTip=tip+nextVelocity;
        if(settleFrames+1>=12 || (nextTip.getDistanceFrom(destination)<.3f && nextVelocity.getDistanceFrom({})<.3f))
            return tip+(destination-tip)*float(fraction);
        const auto transition=settleFrames==0 && cableTipPredictionStart>0. ? cableFractionTransition(fraction) : cableMotionTransition;
        return {float(destination.x+transition[0]*(double(tip.x)-destination.x)+transition[1]*velocity.x),
                float(destination.y+transition[0]*(double(tip.y)-destination.y)+transition[1]*velocity.y)};
    }
    bool cableMotionDisplayAvailable() const
    {
        const auto* peer=getPeer();
        // The peer checks native visibility too (IsWindowVisible on Windows),
        // without exposing platform headers/macros to every patch consumer.
        return peer && isShowing() && peer->isShowing();
    }
    void attachCableMotionVBlank()
    {
        if(cableMotionVBlank || !isTimerRunning() || !cableMotionDisplayAvailable())return;
        cableMotionVBlank=std::make_unique<juce::VBlankAttachment>(this,[this](double timestamp)
        {
            if(!isTimerRunning() || !cableMotionDisplayAvailable())return;
            const juce::ScopedValueSetter<bool> dispatch(cableMotionVBlankDispatching,true);
            advanceCableMotionFromVBlank(timestamp,juce::Time::getMillisecondCounterHiRes());
        });
    }
    void detachCableMotionVBlank()
    {
        cableMotionVBlankClockValid=false;if(!cableMotionVBlank)return;
        if(!cableMotionVBlankDispatching){cableMotionVBlank.reset();return;}
        if(cableMotionVBlankDetachQueued)return;cableMotionVBlankDetachQueued=true;
        juce::Component::SafePointer<MonoPatchPanel> safe(this);
        juce::MessageManager::callAsync([safe]
        {
            if(!safe)return;safe->cableMotionVBlankDetachQueued=false;
            if(!safe->isTimerRunning() || !safe->cableMotionDisplayAvailable())safe->detachCableMotionVBlank();
        });
    }
    void startCableMotionDriver()
    {
        if(isTimerRunning())return;++cableMotionGeneration;
        cableMotionAdvancedAt=cableMotionSteppedAt=cableMotionLastDragTickAt=juce::Time::getMillisecondCounterHiRes();
        cableMotionVBlankClockValid=false;cableMotionFraction=0.;cableMotionTransition={1.,0.,0.,1.};
        for(auto& view:cableViews)view.lastMotionSlack=view.slack;cableMotionLastTip=tip;
        cableMotionUnavailableAt=cableMotionAdvancedAt;startTimerHz(60);attachCableMotionVBlank();
    }
    void stopCableMotionDriver()
    {
        ++cableMotionGeneration;stopTimer();detachCableMotionVBlank();cableMotionFraction=0.;cableMotionTransition={1.,0.,0.,1.};
    }
    bool cableMotionVBlankRecent(double now) const
    {
        const auto mapped=cableMotionLocalOrigin+(cableMotionLastStamp-cableMotionStampOrigin)*1000.;
        return cableMotionVBlankClockValid && now>=cableMotionReceivedAt && now-cableMotionReceivedAt<50. && now-mapped<50.;
    }
    void advanceCableMotionFromVBlank(double timestamp,double receivedAt)
    {
        if(!isTimerRunning() || !std::isfinite(timestamp) || !std::isfinite(receivedAt))return;
        if(cableMotionVBlankClockValid && (timestamp<=cableMotionLastStamp || receivedAt<cableMotionReceivedAt))
            return; // Retain the last good mapping; rejected arrivals must not renew freshness.
        auto mapped=cableMotionVBlankClockValid?cableMotionLocalOrigin+(timestamp-cableMotionStampOrigin)*1000.:receivedAt;
        if(!cableMotionVBlankClockValid || !std::isfinite(mapped) || mapped>receivedAt+50.)
        {cableMotionStampOrigin=timestamp;cableMotionLocalOrigin=receivedAt;mapped=receivedAt;}
        cableMotionLastStamp=timestamp;cableMotionReceivedAt=receivedAt;cableMotionVBlankClockValid=true;
        advanceCableMotionAt(mapped);
    }
    bool stepCableMotion30Hz()
    {
        const bool wasSettling = settling;
        gravityMoving = false;
        for (auto& view : cableViews) if (view.from >= 0 && view.to >= 0)
        {
            view.velocity = (view.velocity + (view.targetSlack - view.slack) * .2f) * .68f;
            view.slack = juce::jmax(0.f, view.slack + view.velocity);
            if (++view.motionFrames >= 18 || (std::abs(view.targetSlack - view.slack) < .15f && std::abs(view.velocity) < .15f))
            { view.slack = view.targetSlack; view.velocity = 0; }
            else gravityMoving = true;
        }
        if (settling)
        {
            const int end = picked >= 0 && size_t(picked) < cableViews.size() ? cableViews[size_t(picked)].to : source;
            if (!isEnabled() || end < 0 || size_t(end) >= sockets.size())
            { settling = false; source = picked = pickedPartner = -1; }
            else
            {
                const auto destination = cablePoint(end, stereoGesture);
                velocity = (velocity + (destination - tip) * .2f) * .68f; tip += velocity;
                if (++settleFrames >= 12 || (tip.getDistanceFrom(destination) < .3f && velocity.getDistanceFrom({}) < .3f))
                { settling = false; source = picked = pickedPartner = -1; }
            }
        }
        return wasSettling!=settling;
    }
    void queueCablePresentationChange()
    {
        // This announces current presentation state, independent of a motion
        // driver restart. Configuration/gesture replacement supersedes it.
        juce::Component::SafePointer<MonoPatchPanel> safe(this);const auto gesture=gestureGeneration,configuration=configurationGeneration;
        juce::MessageManager::callAsync([safe,gesture,configuration]
        {
            if(!safe || safe->gestureGeneration!=gesture || safe->configurationGeneration!=configuration)return;
            const auto callback=safe->onPresentationStateChange;if(callback)callback(); // No owner access after an external callback.
        });
    }
    bool canLimitSpringDamage() const
    {
        if (armed || settling || menuPending) return false;
        for (auto* c = static_cast<const juce::Component*>(this); c; c = c->getParentComponent())
            if (!c->getTransform().isIdentity()) return false;
        return true;
    }
    void addSpringCableDamage(juce::RectangleList<int>& damage, size_t index, float before, float after) const
    {
        const auto clip = (paintDamageLimited ? paintDamageBounds : getLocalBounds()).getIntersection(getLocalBounds());
        if (clip.isEmpty()) return;
        if (index >= cableViews.size() || !std::isfinite(before) || !std::isfinite(after)) { damage.add(clip); return; }
        const auto& view = cableViews[index];
        if (view.from < 0 || view.to < 0 || hiddenPairMember(index)) return;
        const bool bundled = bundledCable(index);
        const auto from = cablePoint(view.from, bundled), to = cablePoint(view.to, bundled);
        const auto hull = [&](float slack) -> CableHull
        {
            const auto shape = geometry(from, to, sockets[size_t(view.from)].visible, sockets[size_t(view.to)].visible, slack, bundled);
            return {shape.from.toDouble(), shape.controlFrom.toDouble(), shape.controlTo.toDouble(), shape.to.toDouble()};
        };
        const auto previous = hull(before);
        const auto current = before == after ? previous : hull(after);
        for (const auto* curve : {&previous, &current})
            for (const auto point : *curve)
                if (!std::isfinite(point.x) || !std::isfinite(point.y)) { damage.add(clip); return; }

        // Keep the shadow, crossed-channel labels and glow on both poses.
        // Clip in floating point before converting to the peer's pixel bounds.
        const auto ink = [](const CableHull& points)
        { return juce::Rectangle<double>::findAreaContainingPoints(points.data(), 4).expanded(32.); };
        const auto clipped = [&](const CableHull& a, const CableHull& b)
        { return ink(a).getUnion(ink(b)).getIntersection(clip.toDouble()).getSmallestIntegerContainer(); };
        const auto whole = clipped(previous, current);
        if (whole.isEmpty()) return;
        // A distant pair of sockets can span an entire rack. Follow the hanging
        // curve so a spring tick need not redraw every static control in between.
        // Bound the work on short leads and already fragmented multi-cable edits.
        if (whole.getWidth() < 320 || whole.getHeight() < 192 || damage.getNumRectangles() >= 16)
        {
            damage.add(whole);
            return;
        }
        std::array<juce::Rectangle<int>,4> pieces;
        const auto oldHalves = splitCableHull(previous), newHalves = splitCableHull(current);
        for (size_t i = 0; i < oldHalves.size(); ++i)
        {
            const auto a = splitCableHull(oldHalves[i]), b = splitCableHull(newHalves[i]);
            for (size_t j = 0; j < a.size(); ++j) pieces[2 * i + j] = clipped(a[j], b[j]);
        }
        // A cut through a ring changes antialias coverage on its bevel.
        // RectangleList may extend a cut across a neighbouring piece while
        // merging overlaps. Keep both axes clear of each visible connector.
        for (size_t i = 0; i < sockets.size(); ++i)
        {
            const auto& socket = sockets[i];
            if (!socket.visible || !socket.presented || hiddenSocketMember(i)) continue;
            const auto point = socket.point;
            if (!std::isfinite(point.x) || !std::isfinite(point.y)) { damage.add(clip); return; }
            // A crossed stereo input exposes two jacks 9px either side.
            const float radius = !socket.output && pairedGeometry(int(i)) && exceptionalSockets[i] ? 21.f : 12.f;
            const auto jack = juce::Rectangle<float>(point.x - radius, point.y - 12, 2 * radius, 26)
                .getIntersection(clip.toFloat()).getSmallestIntegerContainer();
            if (!whole.intersects(jack)) continue;
            for (auto& piece : pieces)
            {
                if (piece.isEmpty()) continue;
                if (piece.getRight() > jack.getX() && piece.getX() < jack.getRight())
                {
                    piece.setLeft(std::min(piece.getX(), jack.getX()));
                    piece.setRight(std::max(piece.getRight(), jack.getRight()));
                }
                if (piece.getBottom() > jack.getY() && piece.getY() < jack.getBottom())
                {
                    piece.setTop(std::min(piece.getY(), jack.getY()));
                    piece.setBottom(std::max(piece.getBottom(), jack.getBottom()));
                }
            }
        }
        for (const auto piece : pieces) damage.add(piece);
    }
    juce::RectangleList<int> advanceCableMotionAt(double now)
    {
        if(!isTimerRunning() || !std::isfinite(now) || now<=cableMotionAdvancedAt)return {};
        const auto elapsed = float(juce::jmin(1.0 / 30.0, (now - cableMotionAdvancedAt) / 1000.0));
        const bool springOnly = canLimitSpringDamage();
        for (auto& view : cableViews) view.damageStartSlack = predictedCableSlack(view);
        cableMotionAdvancedAt=now;constexpr double period=1000./30.;
        const auto due=std::floor(juce::jmax(0.,now-cableMotionSteppedAt+1.e-7)/period);
        const int steps=int(juce::jmin(18.,due));bool presentationChanged=false;
        for(int i=0;i<steps;++i){presentationChanged |= stepCableMotion30Hz();cableMotionSteppedAt+=period;}
        if(due>18.)cableMotionSteppedAt=now; // No unbounded replay after suspension.
        if(!(armed && moved) && !settling && !gravityMoving)stopCableMotionDriver();
        else
        {
            cableMotionFraction=juce::jlimit(0.,1.,(now-cableMotionSteppedAt)/period);
            cableMotionTransition=cableFractionTransition(cableMotionFraction);
        }
        bool displayChanged=presentationChanged; juce::RectangleList<int> springDamage;
        for(size_t i=0;i<cableViews.size();++i)
        {
            auto& view=cableViews[i];if(view.from<0 || view.to<0)continue;
            const auto slack=predictedCableSlack(view);
            if(!hiddenPairMember(i) && (sockets[size_t(view.from)].visible || sockets[size_t(view.to)].visible)
                && (slack!=view.lastMotionSlack || slack!=view.damageStartSlack))
            {
                displayChanged=true;
                if (springOnly) addSpringCableDamage(springDamage, i, view.damageStartSlack, slack);
            }
            view.lastMotionSlack=slack;
        }
        const auto shownTip=predictedCableTip();const bool tipChanged=shownTip!=cableMotionLastTip;
        displayChanged |= tipChanged;cableMotionLastTip=shownTip;
        if(displayChanged)
        {
            if(!springOnly || presentationChanged || tipChanged)
            {
                springDamage.clear();springDamage.add(paintDamageLimited ? paintDamageBounds : getLocalBounds());
            }
            for(const auto& damage:springDamage)repaint(damage);
        }
        if(presentationChanged)queueCablePresentationChange();
        if (acceptsPointerDrag() && moved && target < 0 && onPointerDragFrame)
        {
            const auto follow = onPointerDragFrame;
            follow(tip, elapsed);
        }
        return springDamage; // The exact submitted region; callers may discard it.
    }
    void serviceCableDragTickAt(double now)
    {
        if(!isTimerRunning() || !std::isfinite(now) || now<cableMotionLastDragTickAt)return;
        constexpr double period=1000./30.;const auto due=std::floor((now-cableMotionLastDragTickAt+1.e-7)/period);
        if(due<1.)return;cableMotionLastDragTickAt+=due*period;
        if(armed && moved && onDragTick){const auto callback=onDragTick;callback();} // Caller validates its SafePointer/generation.
    }
    void visibilityChanged() override
    {
        if(!isShowing())
        {
            detachCableMotionVBlank();if(armed && moved){cancel();queueCablePresentationChange();}
        }
        else if(isTimerRunning()){cableMotionVBlankClockValid=false;attachCableMotionVBlank();}
    }
    void parentHierarchyChanged() override { visibilityChanged(); }
    void timerCallback() override
    {
        if(!isTimerRunning())return;const auto now=juce::Time::getMillisecondCounterHiRes();
        if(cableMotionDisplayAvailable()){cableMotionUnavailableAt=now;attachCableMotionVBlank();}
        else
        {
            detachCableMotionVBlank();
            if(armed && moved && (getPeer()!=nullptr || now-cableMotionUnavailableAt>=600.)){cancel();queueCablePresentationChange();}
        }
        juce::Component::SafePointer<MonoPatchPanel> safe(this);const auto generation=cableMotionGeneration,gesture=gestureGeneration,configuration=configurationGeneration;
        serviceCableDragTickAt(now);
        if(!safe || safe->cableMotionGeneration!=generation || safe->gestureGeneration!=gesture || safe->configurationGeneration!=configuration)return;
        if(!cableMotionVBlankRecent(now))advanceCableMotionAt(now);
    }
    std::vector<Socket> sockets;
    float cableDropLimit = -1;
    float viewScale = 1.f;
    std::vector<Cable> cables;
    std::vector<CableView> cableViews;
    std::vector<std::vector<size_t>> incidentCables;
    std::vector<int> socketPartners;
    std::vector<bool> exceptionalSockets;
    juce::Rectangle<int> captionBounds;
    juce::Rectangle<int> paintDamageBounds;
    bool paintDamageLimited = false;
    bool navigationPaintMode = false;
    juce::String movingChassis, tracedMachine;
    int selected = -1, hovered = -1, source = -1, picked = -1, pickedPartner = -1, target = -1, clickOrigin = -1, settleFrames = 0, monoDestinationChannel = 0;
    bool armed = false, moved = false, settling = false, acceptedPointer = false, stereoBundling = false, stereoGesture = false, gravityMoving = false, compactLegends = false;
    bool menuPending = false, explicitMono = false;
    juce::Point<float> origin, tip, velocity, pickupPoint;
    juce::String rejection;
    uint64_t gestureGeneration = 0, configurationGeneration = 0;
    std::unique_ptr<juce::VBlankAttachment> cableMotionVBlank;
    juce::Point<float> cableMotionLastTip;
    std::array<double,4> cableMotionTransition{1.,0.,0.,1.};
    double cableMotionSteppedAt=0,cableMotionAdvancedAt=0,cableMotionLastDragTickAt=0,cableMotionFraction=0,cableMotionUnavailableAt=0,cableTipPredictionStart=0;
    double cableMotionStampOrigin=0,cableMotionLocalOrigin=0,cableMotionLastStamp=0,cableMotionReceivedAt=0;
    uint64_t cableMotionGeneration=0;
    bool cableMotionVBlankClockValid=false,cableMotionVBlankDispatching=false,cableMotionVBlankDetachQueued=false;
};
}
