#pragma once
#include "ui/SignalCabinet.h"

namespace aura
{
inline juce::var fixedTerminalChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    SignalCabinet cabinet; cabinet.setSize(1040, 636); cabinet.setVisible(true);
    SignalCabinet::Endpoint input, first, second, output;
    input.id = input.name = "INPUT"; input.kind = PatchGraph::Kind::source; input.inputPorts = 0;
    output.id = output.name = "OUTPUT"; output.kind = PatchGraph::Kind::sink; output.muteAvailable = true;
    first.id = "FIRST"; first.name = "Warmth"; first.slot = 0; first.lane = 0; first.editable = true;
    second = first; second.id = "SECOND"; second.name = "Clarity"; second.slot = 1;
    // Old, deliberately remote terminal metadata must never enter framing.
    input.position = {15000, 15000}; output.position = {16000, 16000};
    first.position = {36, 48}; second.position = {330, 48};
    for (auto* endpoint : {&input, &first, &second, &output})
    { endpoint->confirmed = endpoint->positioned = endpoint->gainAvailable = endpoint->meterAvailable = true; }
    const std::vector<MonoPatchPanel::Cable> leads{
        {"INPUT", "FIRST", 0, 0, 0}, {"INPUT", "FIRST", 1, 1, 0},
        {"FIRST", "SECOND", 0, 0, 0}, {"FIRST", "SECOND", 1, 1, 0},
        {"SECOND", "OUTPUT", 0, 0, 0}, {"SECOND", "OUTPUT", 1, 1, 0}};
    juce::String gainId, muteId; float gainValue = 0; bool muteValue = false;
    std::vector<juce::String> positioned;
    cabinet.actions.gain = [&](const auto& id, float value) { gainId = id; gainValue = value; };
    cabinet.actions.mute = [&](const auto& id, bool value) { muteId = id; muteValue = value; };
    cabinet.actions.position = [&](const auto& id, auto) { positioned.push_back(id); };
    cabinet.configure({input, first, second, output}, leads, true, true);
    cabinet.setNodeOverview(false); cabinet.stopNodeCamera();
    auto* left = cabinet.card("INPUT"); auto* right = cabinet.card("OUTPUT"); auto* machine = cabinet.card("FIRST");
    const auto screen = [&](juce::Component& component) { return cabinet.getLocalArea(&component, component.getLocalBounds()); };
    const auto terminals = [&] { return std::pair{screen(*left), screen(*right)}; };
    check("real endpoint Cards are fixed cabinet uprights without lifting ears", left && right && machine
        && left->getParentComponent() == &cabinet && right->getParentComponent() == &cabinet
        && machine->getParentComponent() == &cabinet.workspace && left->face == SignalCabinet::Card::Face::terminal
        && right->face == SignalCabinet::Card::Face::terminal && !left->handle.isVisible() && !right->handle.isVisible());
    check("central viewport excludes both full-height endpoint sidewalls", left->getBounds().getX() == cabinet.nodeBody.getX()
        && right->getRight() == cabinet.nodeBody.getRight() && left->getHeight() == cabinet.nodeBody.getHeight()
        && !cabinet.viewport.getBounds().intersects(left->getBounds()) && !cabinet.viewport.getBounds().intersects(right->getBounds()));
    bool aligned = true;
    for (const auto& socket : cabinet.patchPanel.ports())
    {
        const auto* owner = cabinet.card(socket.machine);
        if (socket.visible) aligned &= owner && socket.point.getDistanceFrom(cabinet.patchPanel.getLocalPoint(owner,
            owner->socket(socket.output, socket.channel, socket.port))) < .01f;
    }
    check("single unscaled cable layer projects actual inward jacks", aligned && cabinet.patchPanel.getParentComponent() == &cabinet
        && left->socket(true, 0, 0).x > left->getWidth() * .5f && right->socket(false, 0, 0).x < right->getWidth() * .5f);
    check("six original mono edges remain three physical stereo cables", cabinet.patchPanel.connections() == leads
        && cabinet.patchPanel.visualCableCount() == 3 && cabinet.patchPanel.visualSocketCount() == 6);
    bool protectedControls = true;
    cabinet.visitControls([&](auto box)
    { const auto point = box.getCentre(); protectedControls &= !cabinet.patchPanel.hitTest(point.x, point.y); });
    check("cables cannot intercept the actual endpoint or machine controls", protectedControls);

    struct PaintProbe final : juce::ComponentListener
    {
        juce::Component& owner; int own = 0;
        explicit PaintProbe(juce::Component& component) : owner(component) { owner.addComponentListener(this); }
        ~PaintProbe() override { owner.removeComponentListener(this); }
        void componentPainted(juce::Component&, const juce::ComponentPaintDiagnostics& diagnostics) override
        { own += !diagnostics.paintDuration.isEmpty(); }
    };
    bool positive = false, warm = false, moved = false, noLayout = false;
    {
        auto raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds());
        PaintProbe leftPaint(*left), rightPaint(*right);
        left->repaint(); right->repaint(); raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds());
        positive = leftPaint.own > 0 && rightPaint.own > 0; leftPaint.own = rightPaint.own = 0;
        const auto bounds = terminals(); const auto machineBefore = screen(*machine);
        auto* leftCache = left->getCachedComponentImage(); auto* rightCache = right->getCachedComponentImage();
        const auto layouts = cabinet.nodeLayoutCount();
        const auto centre = cabinet.cameraCentre(); const auto anchor = (cabinet.nodeCameraPosition() + centre) / cabinet.nodeScale;
        cabinet.requestNodeCamera(1.45f, anchor, centre, true);
        bool stationary = true;
        for (int elapsed : {20, 60, 110, 160})
        {
            cabinet.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - elapsed; cabinet.timerCallback();
            raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds()); stationary &= terminals() == bounds;
        }
        moved = screen(*machine) != machineBefore;
        cabinet.stopNodeCamera();
        cabinet.setNodeCameraPosition({-32.25f, 20.5f}); raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds());
        warm = stationary && terminals() == bounds && left->getCachedComponentImage() == leftCache
            && right->getCachedComponentImage() == rightCache && leftPaint.own == 0 && rightPaint.own == 0;
        noLayout = cabinet.nodeLayoutCount() == layouts;
    }
    check("endpoint paint probes have actual full-damage positive controls", positive);
    check("warm zoom and pan retain fixed endpoint raster caches without own painting", warm);
    check("camera frames move real middle machines without cabinet layout", moved && noLayout);
    const auto fixed = terminals(); cabinet.frameNodeCamera(false);
    check("view all ignores remote legacy endpoint positions and keeps endpoints fixed", terminals() == fixed
        && cabinet.nodeCameraContent().getRight() < 2000 && cabinet.nodeCameraContent().getBottom() < 2000
        && cabinet.position("INPUT") == input.position && cabinet.position("OUTPUT") == output.position);
    cabinet.setSize(1040, 430); cabinet.move("SECOND", {1600, 48}, false); cabinet.frameNodeCamera(false);
    bool internal = false, hullInside = true;
    for (size_t index = 0; index < leads.size(); ++index)
    {
        const auto geometry = cabinet.patchPanel.cableGeometry(index);
        internal |= leads[index].source == "FIRST" && leads[index].destination == "SECOND";
        for (auto point : {geometry.from, geometry.controlFrom, geometry.controlTo, geometry.to})
            hullInside &= cabinet.nodeBody.toFloat().reduced(8).contains(point);
    }
    check("sub-unit view all fits actual physical internal and terminal cable hulls in the short production canvas",
        internal && cabinet.nodeScale < 1.f && hullInside);
    bool shortJacksClear = true;
    for (auto* terminal : {left, right})
    {
        const auto jack = terminal->socket(terminal == left, 0, 0);
        const juce::Rectangle<float> hit(jack.x - 14, jack.y - 14, 28, 37);
        for (auto* control : {static_cast<juce::Component*>(&terminal->gain), static_cast<juce::Component*>(&terminal->mute)})
            if (control->isVisible()) shortJacksClear &= !hit.intersects(control->getBounds().toFloat().expanded(1));
    }
    check("short sidewall jacks do not overlap actual gain or mute controls", shortJacksClear);
    bool readable = true, hanging = true;
    for (const int height : {136, 164, 185, 186, 200, 229, 249, 250, 300, 351})
    {
        cabinet.setSize(896, height + 54);
        cabinet.frameNodeCamera(false);
        for (auto* terminal : {left, right})
        {
            const auto centre = terminal->socket(terminal == left, 0, 0).roundToInt();
            const juce::Rectangle<int> jack(centre.x - 14, centre.y - 14, 28, 37);
            const std::array parts{terminal->terminalTitleBox(), terminal->gain.getBounds(), terminal->mute.getBounds(),
                                   terminal->terminalMeterBox(), terminal->lamp.getBounds(), jack};
            for (size_t i = 0; i < parts.size(); ++i)
            {
                readable &= !parts[i].isEmpty() && terminal->getLocalBounds().contains(parts[i]);
                for (size_t j = 0; j < i; ++j) readable &= !parts[i].intersects(parts[j]);
            }
            readable &= terminal->gain.isVisible() && terminal->gain.isTextBoxEditable()
                && (terminal != right || terminal->mute.isVisible());
        }
        for (size_t i = 0; i < leads.size(); ++i)
        {
            const auto curve = cabinet.patchPanel.cableGeometry(i);
            for (auto point : {curve.from, curve.controlFrom, curve.controlTo, curve.to})
                hanging &= cabinet.nodeBody.toFloat().contains(point);
        }
    }
    check("short editable endpoints keep the jack, level, numeric gain and mute in separate physical areas", readable);
    check("view all fits all hanging cables on a short board without changing the stereo routes",
          hanging && cabinet.patchPanel.connections() == leads);
    cabinet.move("SECOND", second.position, false); cabinet.setSize(1040, 636); cabinet.frameNodeCamera(false);
    const auto inPosition = cabinet.position("INPUT"), outPosition = cabinet.position("OUTPUT");
    cabinet.move("INPUT", {100, 100}); cabinet.beginMove("OUTPUT", {20, 20});
    cabinet.cardKey("INPUT", juce::KeyPress(juce::KeyPress::rightKey));
    check("drag move and arrow keys reject fixed endpoints without saved-position callbacks", !cabinet.moving && positioned.empty()
        && cabinet.position("INPUT") == inPosition && cabinet.position("OUTPUT") == outPosition);
    const auto before = cabinet.position("FIRST");
    cabinet.cardKey("FIRST", juce::KeyPress(juce::KeyPress::rightKey));
    check("the same arrow still moves a real middle machine", cabinet.position("FIRST") == before.translated(10, 0)
        && positioned.size() == 1 && positioned.back() == "FIRST");
    const auto firstBeforeArrange = cabinet.position("FIRST"), secondBeforeArrange = cabinet.position("SECOND");
    positioned.clear(); const bool arranged = cabinet.arrangeMachines(), restored = cabinet.arrangeMachines();
    check("arrange and restore touch only middle machine positions", arranged && restored
        && cabinet.position("FIRST") == firstBeforeArrange && cabinet.position("SECOND") == secondBeforeArrange
        && cabinet.position("INPUT") == inPosition && cabinet.position("OUTPUT") == outPosition
        && std::none_of(positioned.begin(), positioned.end(), [](const auto& id) { return id == "INPUT" || id == "OUTPUT"; }));
    left->gain.setValue(-4.5, juce::sendNotificationSync);
    right->mute.setToggleState(true, juce::dontSendNotification); right->mute.onClick();
    check("fixed gain and mute retain the original endpoint callbacks", gainId == "INPUT" && gainValue == -4.5f
        && muteId == "OUTPUT" && muteValue && left->gain.isVisible() && right->mute.isVisible());
    left->updateSignalMeter(.25f, true, 17);
    check("fixed terminal retains real meter state and bounded damage", left->state.peak == .25f && left->state.meterRevision == 17
        && left->signalMeterDamage().contains(left->terminalMeterBox()) && left->getLocalBounds().contains(left->signalMeterDamage()));
    const bool sameInk = !left->updateSignalMeter(.250001f, true, 18);
    check("subpixel terminal fluctuations preserve raw telemetry without repainting identical segments and text",
        sameInk && left->state.peak == .250001f && left->state.meterRevision == 18);
    left->updateSignalMeter(1.f, true, 19);
    check("overload colour changes even when bar length and displayed decibels stay the same",
        left->updateSignalMeter(1.00001f, true, 20));
    check("losing the terminal reading repaints the unavailable indicator", left->updateSignalMeter(0.f, false, 21));
    left->updateSignalMeter(.25f, true, 22);
    cabinet.move("SECOND", {2400, 48}, false); cabinet.setNodeOverview(false); cabinet.setNodeCameraPosition({});
    bool hidden = false, hiddenHit = false;
    for (const auto& socket : cabinet.patchPanel.ports()) if (socket.machine == "SECOND")
    { hidden |= !socket.visible; if (!socket.visible) hiddenHit |= cabinet.patchPanel.hitTest(int(socket.point.x), int(socket.point.y)); }
    check("offscreen machine ports are reveal markers and cannot intercept the sidewalls", hidden && !hiddenHit);
    {
        const auto fixed = terminals();
        const auto locations = cabinet.positions;
        const auto routes = cabinet.patchPanel.connections();
        const auto priorSelection = cabinet.selection();
        const bool priorMotion = cabinet.reduceCameraMotion;
        const auto reset = [&] { return cabinet.keyPressed(juce::KeyPress('1')); };
        const auto inkVisible = [&](const juce::String& id)
        {
            const auto ink = cabinet.nodeMachineInkBounds(*cabinet.card(id), cabinet.nodeViewScale());
            return cabinet.viewport.getLocalBounds().toFloat().contains(ink - cabinet.nodeCameraPosition());
        };
        cabinet.setReducedCameraMotion(false);
        cabinet.setNodeOverview(true);
        cabinet.select("SECOND");
        const auto start = cabinet.nodeViewScale();
        const bool started = start < .5f && inkVisible("SECOND") && reset() && cabinet.nodeCameraAnimating();
        cabinet.advanceNodeCameraAt(cabinet.cameraStartedAt + 60.);
        check("original size eases into the selected far machine without losing it or shifting the sidewalls",
            started && cabinet.nodeViewScale() > start && cabinet.nodeViewScale() < 1.f
            && inkVisible("SECOND") && terminals() == fixed);
        cabinet.advanceNodeCameraAt(cabinet.cameraStartedAt + 200.);
        check("original size lands with the selected chassis and plugs in view",
            !cabinet.nodeCameraAnimating() && !cabinet.isNodeOverview() && cabinet.nodeViewScale() == 1.f
            && cabinet.selection() == "SECOND" && inkVisible("SECOND") && terminals() == fixed);
        cabinet.setReducedCameraMotion(true);
        cabinet.setNodeOverview(true);
        cabinet.select("FIRST");
        check("reduced motion brings the opposite selected machine back immediately",
            reset() && !cabinet.nodeCameraAnimating() && cabinet.nodeViewScale() == 1.f && inkVisible("FIRST"));
        cabinet.setNodeCameraPosition({1100.f, 0.f});
        const auto deliberate = cabinet.nodeCameraPosition();
        check("original size respects a deliberate pan away from an old selection",
            !inkVisible("FIRST") && reset() && cabinet.nodeCameraPosition() == deliberate);
        cabinet.select("OUTPUT");
        cabinet.setNodeOverview(true);
        const auto world = cabinet.nodeVisibleWorldBounds().getCentre();
        check("selecting a fixed endpoint leaves original size centred on the canvas without editing the rack",
            reset() && cabinet.nodeVisibleWorldBounds().getCentre().getDistanceFrom(world) < .01f && terminals() == fixed
            && cabinet.positions == locations && cabinet.patchPanel.connections() == routes);
        auto* native = dynamic_cast<juce::Button*>(cabinet.findChildWithID("cabinet-original-size"));
        const auto allBounds = cabinet.overviewButton.getBounds();
        const auto direct = [&]
        {
            return native && native->isVisible() && native->isEnabled()
                && cabinet.getComponentAt(native->getBounds().getCentre()) == native
                && !cabinet.cameraHint.getBounds().intersects(native->getBounds())
                && native->getRight() < cabinet.overviewButton.getX();
        };
        const bool quiet = native && !native->isVisible();
        cabinet.select("SECOND");
        cabinet.setNodeOverview(true);
        const bool visible = direct();
        if (visible)
        {
            juce::FileOutputStream stream(directory.getChildFile("original-size-overview.png"));
            juce::PNGImageFormat png;
            png.writeImageToStream(cabinet.createComponentSnapshot(cabinet.getLocalBounds()), stream);
            native->onClick();
        }
        check("a single toolbar click restores the small selected machine and retires the action at 100 percent",
            quiet && visible && !native->isVisible() && cabinet.nodeViewScale() == 1.f && inkVisible("SECOND")
            && cabinet.overviewButton.getBounds() == allBounds && terminals() == fixed);
        cabinet.requestNodeCamera(1.6f, cabinet.card("SECOND")->getBounds().getCentre().toFloat(), cabinet.cameraCentre(), false);
        const bool enlarged = direct();
        if (enlarged) native->onClick();
        check("the same reset works above native zoom without rewiring or changing selection",
            enlarged && !native->isVisible() && cabinet.nodeViewScale() == 1.f && cabinet.selection() == "SECOND"
            && cabinet.positions == locations && cabinet.patchPanel.connections() == routes);
        cabinet.setNodeOverview(true);
        const auto size = cabinet.getLocalBounds();
        cabinet.setSize(680, size.getHeight());
        const bool compact = native && !native->isVisible() && cabinet.overviewButton.isVisible()
            && cabinet.viewTools.isVisible() && !cabinet.cameraHint.getBounds().intersects(cabinet.overviewButton.getBounds());
        cabinet.setSize(size.getWidth(), size.getHeight());
        check("narrow headers keep the overview and menu and restore the shortcut when space returns",
            compact && direct() && cabinet.overviewButton.getBounds() == allBounds);
        cabinet.setNodeOverview(false);
        cabinet.select(priorSelection);
        cabinet.setReducedCameraMotion(priorMotion);
    }
    cabinet.move("SECOND", secondBeforeArrange, false); cabinet.frameNodeCamera(false);
    directory.createDirectory(); bool saved = true, sizes = true;
    for (const auto size : {juce::Point<int>{1040, 636}, juce::Point<int>{1440, 940}})
    {
        cabinet.setSize(size.x, size.y); cabinet.frameNodeCamera(false);
        const auto current = terminals();
        cabinet.setNodeCameraPosition(cabinet.nodeCameraPosition() + juce::Point<float>{24.f, 12.f});
        sizes &= current == terminals() && right->getRight() == cabinet.nodeBody.getRight()
            && !cabinet.viewport.getBounds().intersects(left->getBounds()) && !cabinet.viewport.getBounds().intersects(right->getBounds());
        const auto image = cabinet.createComponentSnapshot(cabinet.getLocalBounds());
        juce::FileOutputStream stream(directory.getChildFile("node-" + juce::String(size.x) + "x" + juce::String(size.y) + ".png"));
        juce::PNGImageFormat png; saved &= stream.openedOk() && image.getBounds() == cabinet.getLocalBounds() && png.writeImageToStream(image, stream);
    }
    check("minimum and wide production Node layouts render with fixed full-height ends", saved && sizes);
    const auto normalEnds = terminals(); const auto normalViewport = cabinet.viewport.getBounds();
    const auto normalWorld = machine->getBounds(); const auto normalScale = cabinet.nodeScale;
    const auto normalBoard = cabinet.workspace.getLocalBounds(); const auto originalPositions = cabinet.positions;
    const auto centre = cabinet.cameraCentre();
    cabinet.requestNodeCamera(normalScale * 1.1f, (cabinet.nodeCameraPosition() + centre) / normalScale, centre, true);
    const auto beforeContext = cabinet.contextCameraState(); const auto contextLayouts = cabinet.nodeLayoutCount();
    bool compactGeometry = true;
    for (const auto region : {juce::Rectangle<int>(0, 0, cabinet.getWidth(), 64),
                             juce::Rectangle<int>(0, cabinet.nodeBody.getBottom() - 128, cabinet.getWidth(), 128),
                             juce::Rectangle<int>(0, cabinet.nodeBody.getBottom() - 237, cabinet.getWidth(), 237)})
    {
        cabinet.setNodeVisibleContext(region);
        compactGeometry &= cabinet.viewport.getHeight() == region.getHeight() && region.contains(cabinet.viewport.getBounds());
        for (auto* endpoint : {left, right})
        {
            const auto jack = endpoint->socket(endpoint == left, 0, 0);
            const juce::Rectangle<float> plug(jack.x - 14, jack.y - 14, 28, 46);
            const auto title = endpoint->terminalTitleBox(), meter = endpoint->terminalMeterBox();
            const auto target = cabinet.patchPanel.getLocalPoint(endpoint, jack);
            compactGeometry &= region.contains(endpoint->getBounds()) && endpoint->getHeight() == region.getHeight()
                && endpoint->contextTerminalCompact && !endpoint->gain.isVisible() && !endpoint->mute.isVisible()
                && endpoint->getLocalBounds().contains(title) && endpoint->getLocalBounds().contains(meter)
                && endpoint->getLocalBounds().toFloat().contains(plug) && !title.intersects(meter)
                && !title.toFloat().intersects(plug) && !meter.toFloat().intersects(plug)
                && cabinet.patchPanel.hitTest(int(target.x), int(target.y));
        }
    }
    check("64 128 and 237px contexts expose the real machine viewport and disjoint fixed terminals including toolbar-height crops", compactGeometry);
    const auto afterContext = cabinet.contextCameraState();
    bool quiet = false;
    {
        PaintProbe probe(*left); left->repaint(); auto raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds());
        const bool positivePaint = probe.own > 0; probe.own = 0;
        for (int index = 0; index < 20; ++index) cabinet.setNodeVisibleContext(cabinet.nodeVisibleContext);
        raster = cabinet.createComponentSnapshot(cabinet.getLocalBounds()); quiet = positivePaint && probe.own == 0;
    }
    check("context reflow changes only visible geometry and preview ease while repeated bounds stay quiet", quiet
        && cabinet.viewport.getHeight() == 237 && cabinet.viewport.getX() == normalViewport.getX()
        && cabinet.viewport.getWidth() == normalViewport.getWidth() && machine->getBounds() == normalWorld
        && cabinet.workspace.getLocalBounds() == normalBoard && cabinet.positions == originalPositions
        && cabinet.nodeLayoutCount() == contextLayouts && beforeContext.scale == afterContext.scale
        && !afterContext.animated && beforeContext.overview == afterContext.overview
        && beforeContext.eligible == afterContext.eligible && beforeContext.pending == afterContext.pending);
    cabinet.setMachineEditingContext(true);
    const auto allVisible = [&]
    {
        const auto visible = cabinet.viewport.getBounds().toFloat();
        bool inside = visible.contains(screen(*machine).toFloat());
        for (bool outputJack : {false, true})
        {
            const auto point = cabinet.patchPanel.getLocalPoint(machine, machine->socket(outputJack, 0, 0));
            inside &= visible.contains(juce::Rectangle<float>(point.x - 14, point.y - 14, 28, 46));
        }
        return inside;
    };
    const bool focusedContext = cabinet.revealContextMachine("FIRST");
    const bool focusedFits = allVisible();
    cabinet.applyNodeCamera(.35f, machine->getBounds().getCentre().toFloat(), cabinet.cameraCentre());
    check("selected context focus and lower scale expose the entire real machine title and unscaled plugs", focusedContext && focusedFits
        && allVisible() && cabinet.viewport.getHeight() == 237 && machine->getBounds() == normalWorld);
    cabinet.applyNodeCamera(1.5f, machine->getBounds().getCentre().toFloat(), cabinet.cameraCentre());
    const auto highPan = cabinet.nodeCameraPosition(); const auto dragOrigin = cabinet.cameraCentre();
    const bool started = cabinet.contextCameraDrag(0, dragOrigin, juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier));
    cabinet.contextCameraDrag(1, dragOrigin.translated(0, 96), juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier));
    cabinet.contextCameraDrag(2, dragOrigin.translated(0, 96), {});
    const auto title = cabinet.getLocalArea(machine, juce::Rectangle<int>(32, 8, machine->getWidth() - 64, 36));
    check("high-scale context pan can reveal a real title without moving world machine coordinates", started
        && cabinet.nodeCameraPosition() == highPan.translated(0.f, -96.f) && cabinet.viewport.getBounds().contains(title)
        && cabinet.nodeScale == 1.5f && machine->getBounds() == normalWorld && cabinet.positions == originalPositions);
    cabinet.applyNodeCamera(1.5f, {600, 300}, cabinet.cameraCentre());
    const auto mouse = cabinet.cameraCentre() * .8f;
    const auto mouseWorld = (cabinet.nodeCameraPosition() + mouse) / cabinet.nodeScale;
    juce::MouseWheelDetails wheel; wheel.deltaY = -.1f;
    const auto layoutsBeforeWheel = cabinet.nodeLayoutCount();
    const bool wheeled = cabinet.contextCameraWheel(mouse, wheel, {});
    cabinet.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - 200.; cabinet.timerCallback();
    const auto mouseAfter = (cabinet.nodeCameraPosition() + mouse) / cabinet.nodeScale;
    check("context wheel anchors to the actual short viewport without card layout", wheeled
        && mouseWorld.getDistanceFrom(mouseAfter) * cabinet.nodeScale < 2.5f && cabinet.nodeLayoutCount() == layoutsBeforeWheel);
    const auto panBeforeKey = cabinet.nodeCameraPosition();
    const bool down = cabinet.contextCameraKey(juce::KeyPress(juce::KeyPress::downKey));
    const bool pannedKey = cabinet.nodeCameraPosition() == panBeforeKey.translated(0.f, 40.f);
    const bool rejected = !cabinet.contextCameraKey(juce::KeyPress('I'))
        && !cabinet.contextCameraKey(juce::KeyPress(juce::KeyPress::downKey, juce::ModifierKeys::ctrlModifier, 0));
    const bool overviewKey = cabinet.contextCameraKey(juce::KeyPress(juce::KeyPress::homeKey));
    check("context keyboard is view-only and short view-all retains a useful machine scale", down && pannedKey && rejected
        && overviewKey && cabinet.nodeOverview && cabinet.nodeScale > .5f && cabinet.positions == originalPositions
        && cabinet.patchPanel.connections() == leads);
    const auto croppedEnds = terminals(); const auto crop = cabinet.nodeVisibleContext;
    cabinet.layoutCards(); const bool rebuildKeptContext = terminals() == croppedEnds && left->contextTerminalCompact;
    cabinet.setNodeVisibleContext({});
    const bool controlsStayLocked = !left->gain.isVisible() && !right->mute.isVisible();
    cabinet.setMachineEditingContext(false);
    cabinet.restoreContextCamera(beforeContext);
    const auto restoredCamera = cabinet.contextCameraState();
    check("later rebuild retains context and closing it restores normal terminal controls and real meter state", rebuildKeptContext && controlsStayLocked
        && terminals() == normalEnds && !left->contextTerminalCompact && !right->contextTerminalCompact
        && left->gain.isVisible() && right->mute.isVisible() && left->state.peak == .25f && left->state.meterRevision == 22
        && cabinet.viewport.getBounds() == normalViewport && restoredCamera.scale == beforeContext.scale
        && restoredCamera.view == beforeContext.view && restoredCamera.animated == beforeContext.animated
        && restoredCamera.overview == beforeContext.overview && restoredCamera.eligible == beforeContext.eligible
        && restoredCamera.pending == beforeContext.pending && restoredCamera.returnScale == beforeContext.returnScale
        && restoredCamera.returnView == beforeContext.returnView && restoredCamera.start == beforeContext.start
        && restoredCamera.target == beforeContext.target && restoredCamera.anchor == beforeContext.anchor
        && restoredCamera.from == beforeContext.from && restoredCamera.to == beforeContext.to
        && cabinet.nodeCameraViewportSize == beforeContext.viewportSize);
    cabinet.stopNodeCamera();
    std::vector<SignalCabinet::Endpoint> mixerModel{input, output};
    for (int index = 0; index < 8; ++index)
    {
        SignalCabinet::Endpoint channel; channel.id = "BUS" + juce::String(index); channel.name = "Channel " + juce::String(index + 1);
        channel.kind = PatchGraph::Kind::mixer; channel.lane = index; channel.confirmed = channel.gainAvailable = true;
        mixerModel.push_back(channel);
    }
    cabinet.setSize(1040, 636); cabinet.configure(mixerModel, {{"INPUT", "BUS0", 0, 0, 0}, {"INPUT", "BUS0", 1, 1, 0},
        {"BUS0", "OUTPUT", 0, 0, 0}, {"BUS0", "OUTPUT", 1, 1, 0}}, true, true);
    struct ReadoutChanges final : juce::ComponentListener
    {
        int changes = 0;
        void componentChildrenChanged(juce::Component&) override { ++changes; }
    } readout;
    auto& outputDial = cabinet.card("OUTPUT")->gain;
    outputDial.addComponentListener(&readout);
    cabinet.setMixerView(true, false); left = cabinet.card("INPUT"); right = cabinet.card("OUTPUT");
    outputDial.removeComponentListener(&readout);
    check("Dial to fader replaces the editable readout at most once", readout.changes <= 2
        && right->gain.getNumChildComponents() > 0 && right->gain.isTextBoxEditable()
        && right->gain.getTextBoxWidth() == 74 && right->gain.getTextBoxHeight() == 20);
    const auto faderGeometry = [](auto& strip)
    {
        auto& slider = strip.gain;
        const auto layout = slider.getLookAndFeel().getSliderLayout(slider);
        return std::array<int, 4>{slider.getY() + layout.sliderBounds.getY(), layout.sliderBounds.getHeight(),
                                  slider.getY() + layout.textBoxBounds.getY(), layout.textBoxBounds.getHeight()};
    };
    const auto savedStatus = right->state.status;
    right->state.status = "OK"; right->resized();
    const auto lit = faderGeometry(*right);
    right->state.status.clear(); right->resized();
    check("INPUT, channels and OUTPUT share one fader scale even when the status lamp changes",
          !right->lamp.isVisible() && faderGeometry(*right) == lit && faderGeometry(*left) == lit
          && faderGeometry(*cabinet.card("BUS0")) == lit);
    right->state.status = savedStatus; right->resized();
    const auto deskEnds = terminals(); cabinet.viewport.setViewPosition(160, 0);
    check("Mixer keeps real vertical faders and MASTER at the entire desk right edge", right->getRight() == cabinet.deskBounds.getRight()
        && right->getRight() == cabinet.getWidth() - 8
        && cabinet.inspector.getRight() == right->getX() && left->gain.getSliderStyle() == juce::Slider::LinearVertical
        && right->gain.getSliderStyle() == juce::Slider::LinearVertical && right->gain.getHeight() >= 200
        && cabinet.viewport.getViewPositionX() > 0 && terminals() == deskEnds
        && cabinet.deskPatchPanel.connections() == cabinet.patchPanel.connections());
    // Recompute in this cabinet's current coordinate space. The earlier
    // 1440x940 crop starts at y695 and is outside this resized 1040x636 view.
    const juce::Rectangle<int> mixerCrop(0, cabinet.getHeight() - 8 - 237, cabinet.getWidth(), 237);
    const bool cropAdmitted = cabinet.getLocalBounds().contains(mixerCrop);
    const auto mixerEnds = terminals(); cabinet.setNodeVisibleContext(mixerCrop);
    const bool mixerUnchanged = terminals() == mixerEnds && right->gain.getSliderStyle() == juce::Slider::LinearVertical;
    cabinet.setMixerView(false, false);
    const auto retainedEnds = terminals();
    const bool retained = left->contextTerminalCompact && right->contextTerminalCompact
        && left->getHeight() == mixerCrop.getHeight() && right->getHeight() == mixerCrop.getHeight()
        && mixerCrop.contains(left->getBounds()) && mixerCrop.contains(right->getBounds())
        && !left->gain.isVisible() && !right->mute.isVisible();
    cabinet.setMixerView(true, false); const auto mixerAgain = terminals(); cabinet.setNodeVisibleContext({});
    const bool clearUnchanged = terminals() == mixerAgain; cabinet.setMixerView(false, false);
    const bool normalControlsRestored = !left->contextTerminalCompact && !right->contextTerminalCompact
        && left->gain.isVisible() && right->mute.isVisible();
    check("context intent stores and clears through Mixer without changing its strips", cropAdmitted && mixerUnchanged
        && retained && clearUnchanged && normalControlsRestored);
    auto* result = new juce::DynamicObject; result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("checks", checks);
    auto* context = new juce::DynamicObject;
    context->setProperty("cabinetBounds", cabinet.getLocalBounds().toString()); context->setProperty("crop", mixerCrop.toString());
    context->setProperty("previousLargeCrop", crop.toString()); context->setProperty("cropAdmitted", cropAdmitted);
    context->setProperty("mixerUnchanged", mixerUnchanged); context->setProperty("retained", retained);
    context->setProperty("retainedInputBounds", retainedEnds.first.toString()); context->setProperty("retainedOutputBounds", retainedEnds.second.toString());
    context->setProperty("clearUnchanged", clearUnchanged); context->setProperty("normalControlsRestored", normalControlsRestored);
    result->setProperty("mixerContextDiagnostics", juce::var(context));
    result->setProperty("scope", "Production SignalCabinet Cards, camera, projected stereo jacks, callbacks, software rendering and real cache paint diagnostics. No audio, hardware input, session save, native FPS or ordinary window operation.");
    return juce::var(result);
}
}
