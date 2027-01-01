#pragma once
#include "SignalMeterStyle.h"
#include "EffectSwitchFace.h"
#include "MonoPatchPanel.h"
#include "CameraAwareCardCache.h"
#include "ParameterText.h"
#include "audio/PatchGraph.h"
#include "DeskProjection.h"
#include "DeskApronLayout.h"
#include "ChassisGlass.h"
#include "MachineDrawer.h"
#include "StarterEffects.h"
#include "ListeningBanks.h"
#include "StarterEffectSymbol.h"
#include "ListeningStart.h"
#include "RackDropDisplay.h"
#include "ListeningControlSearch.h"
#include <algorithm>
#include <map>
#include <optional>
#include <utility>
#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#endif

namespace aura
{
// Two physical presentations of the owner's endpoints. This component owns no
// processors, routing model or audio parameters: every edit goes to its owner.
class SignalCabinet final : public juce::Component, private juce::Timer
{
    friend juce::var cameraCardCacheChecks(const juce::File&);
    friend juce::var fixedTerminalChecks(const juce::File&);
    friend class RackView;
    // One owner, no process-global pool. Sliders weakly opt in; only this
    // cabinet's known hifi renderer family may exchange immutable paint images.
    std::shared_ptr<MeteredSlider::SharedPaintCache> sliderPaintCache =
        std::make_shared<MeteredSlider::SharedPaintCache>([](const juce::LookAndFeel& theme)
        { return dynamic_cast<const hifi::LookAndFeel*>(&theme) != nullptr; });
    // All strips in the bank share a geometry. Cache only the transparent
    // lamp ink, never a channel value or the metal/glass below it.
    struct LadderBank
    {
        std::array<juce::Image, 68> frames; // unavailable, 0..64, full scale, over
        juce::Rectangle<int> bounds;
        float density = 0;
        void paint(juce::Graphics& g, juce::Rectangle<int> well, float peak, bool live)
        {
            auto& context = g.getInternalContext();
            const auto scale = context.getPhysicalPixelScaleFactor();
            const auto cells = hifi::meterLadderCells(well, peak, live);
            if (!cells.body) return;
            const auto local = well.withPosition(0, 0);
            // Retain exact subpixel coverage for fractional transforms. Bound
            // the entire bank to 4 MiB of ARGB pixels even on tall monitors.
            if (context.isVectorDevice() || (scale != 1.f && scale != 2.f) || cells.body > 64
                || double(local.getWidth()) * local.getHeight() * scale * scale * 4 * frames.size() > 4194304.0)
            {
                hifi::meterLadder(g, well, peak, live);
                return;
            }
            if (well != bounds || density != scale)
            {
                frames.fill(juce::Image());
                bounds = well;
                density = scale;
            }
            const auto index = !cells.available ? 0 : cells.over ? 67 : cells.fullScale ? 66 : 1 + cells.lit;
            auto& frame = frames[size_t(index)];
            if (frame.isNull())
            {
                frame = juce::Image(juce::Image::ARGB, local.getWidth()*int(scale), local.getHeight()*int(scale),
                    true, juce::SoftwareImageType());
                if (frame.isNull()) { hifi::meterLadder(g, well, peak, live); return; }
                juce::Graphics lamps(frame);
                // Use card-space lamp positions before rounding. Recomputing
                // the pitch at y=0 can move half-pixel ties on an odd origin.
                lamps.addTransform(juce::AffineTransform::translation(-float(well.getX()), -float(well.getY())).scaled(scale));
                hifi::meterLadder(lamps, well, peak, live);
            }
            juce::Graphics::ScopedSaveState save(g);
            g.setOpacity(1.f);
            g.drawImageTransformed(frame, juce::AffineTransform::scale(1.f / scale)
                .translated(float(well.getX()),float(well.getY())));
        }
    } ladderBank;
public:
    // 116px console frame + 128px fader surroundings + 20px value field
    // + two 12px thumb margins + 180px actual fader travel.
    static constexpr int minimumMixerHeight = 468;
    static constexpr int minimumNodeBody = 136;
    static constexpr int minimumNodeHeight = minimumNodeBody + 54; // toolbar and chassis
    static constexpr int mixerApronAllowance = 64;
    static constexpr int mixerWiringControlsHeight = 34;
    static constexpr int mixerStripWidth = 104;
    struct Endpoint
    {
        juce::String id, name, detail, controlPrefix, status;
        juce::String editName; // Unadorned label, before derived SEND decoration.
        juce::String reportedLatency; // Prepared processor report; empty when unconfirmed.
        juce::String bypassBlockReason;
        int statusTone = 0; // Local display only: normal, held, silenced, unconfirmed.
        PatchGraph::Kind kind = PatchGraph::Kind::processor;
        int inputPorts = 1, lane = -2, slot = -1;
        hifi::MachineFinish finish = hifi::MachineFinish::aluminium;
        juce::Point<int> position;
        bool positioned = false, gainAvailable = false, panAvailable = false, sendLevel = false, hostMixAvailable = false;
        juce::String sendSource, sendDestination;
        bool muteAvailable = false, soloAvailable = false, editable = false, repairable = false, duplicable = false, replaceable = false, removable = false;
        bool bypassAvailable = false, bypass = false, editorOpen = false, mute = false, solo = false;
        bool offlineExcluded = false;
        bool confirmed = false, meterAvailable = false;
        bool nodeSingleClickEditor = false; // Owner-proven, entirely JUCE editor.
        bool auditionAvailable = false, audition = false;
        bool renamable = false;
        bool sidechainAvailable = false, externalSidechain = false;
        float gainDb = 0, pan = 0, peak = 0, hostMix = 1;
        uint64_t meterRevision = 0; // Existing worker snapshot generation, never a UI repaint count.
        juce::String inputEndpoint; // Real input SUM owned by this channel, if any.
        bool hasProcessingDelay = false;
        uint32_t reportedDelayFrames = 0;
        juce::String originalName; // Search metadata only. Never used to address an editor.
        juce::String controlFamily; // Supplied only for editors with direct control navigation.
        MachineSymbol symbol = MachineSymbol::module;
        bool meterSubscale = false; // Instantaneous signal only, independent of the ladder envelope.
        bool draft = false; // Local editing state, independent of meter availability or bypass.
        bool quietMaster = false;
        bool operator==(const Endpoint&) const = default;
        bool sameControls(const Endpoint& other) const
        {
            auto copy=*this;copy.peak=other.peak;copy.meterRevision=other.meterRevision;copy.meterAvailable=other.meterAvailable;
            copy.meterSubscale=other.meterSubscale;
            return copy==other;
        }
        bool sameLayout(const Endpoint& other) const
        {
            auto copy=*this;copy.gainDb=other.gainDb;copy.pan=other.pan;copy.hostMix=other.hostMix;
            copy.mute=other.mute;copy.bypass=other.bypass;
            // A worker may acknowledge an editor handover with both the open
            // flag and a pending bypass lock. Neither changes slot geometry.
            copy.editorOpen=other.editorOpen;
            copy.bypassBlockReason=other.bypassBlockReason;
            return copy.sameControls(other);
        }
        bool gainAdjusted() const { return gainAvailable && std::abs(gainDb)>1.e-5f; }
        bool mixAdjusted() const { return hostMixAvailable && std::abs(hostMix-1.f)>1.e-5f; }
        bool adjustedUtilities() const { return gainAdjusted() || mixAdjusted() || externalSidechain; }
    };
    static bool isTerminal(const Endpoint& endpoint) noexcept
    { return endpoint.kind == PatchGraph::Kind::source || endpoint.kind == PatchGraph::Kind::sink; }
    struct TimingButton;
    struct DelaySnapshot
    {
        juce::String queue, dsp, period;
        std::function<void()> devices;
        juce::String trialTitle;
        std::function<void()> trial;
        std::function<void(TimingButton&)> attach;
        juce::String reserve;
        std::function<void()> choosePrefill, chooseReserve, choosePeriod;
    };
    struct Actions
    {
        std::function<DelaySnapshot()> readDelays;
        std::function<void(const juce::String&, const juce::String&, const ListeningControlMatch::Option&)> focusControl;
        std::function<void(const juce::String&, float)> gain, pan, hostMix;
        std::function<void(const juce::String&, bool)> mute, solo, bypass;
        std::function<void(const juce::String&, bool)> audition;
        std::function<void(const juce::String&, bool)> sidechain;
        std::function<void(const juce::String&)> edit, repair, duplicate, replace, remove;
        std::function<void(const juce::String&)> removeAndReconnect;
        std::function<bool(const juce::String&)> canRemoveAndReconnect;
        std::function<void(const juce::String&)> moveToNewParallel;
        std::function<bool(const juce::String&)> canMoveToNewParallel;
        std::function<bool(const juce::String&, const juce::String&, const juce::String&)> rename;
        std::function<void(const juce::String&, juce::Point<int>)> position;
        std::function<void(const std::vector<juce::String>&)> order;
        std::function<void()> addMachine, addChannel, addParallelChannel, addParallelEffect;
        std::function<juce::String()> parallelChannelBlockReason, parallelEffectBlockReason;
        std::function<void(const juce::String&)> addInsert;
        std::function<void(const juce::String&, int)> addInsertAtSocket;
        std::function<void(const char*, std::optional<MachineOpeningPointer>)> addStarterEffect;
        std::function<void(const juce::String&, const ListeningStart::Option&)> addListening;
        std::function<void(const juce::String&, const char*, std::optional<MachineOpeningPointer>)> addChannelStarter;
        std::function<void()> openRackDraft;
        std::function<void(const juce::String&, const juce::String&)> searchInsert;
        std::function<bool()> searchInsertReady;
        std::function<bool()> rackDraftReady;
        std::function<bool(const juce::String&, int)> canInsert;
        std::function<juce::String()> appendUnavailableReason;
        std::function<void(const juce::String&, const juce::String&, int)> moveInsert;
        std::function<void(const juce::String&, const juce::String&)> removeInsert, send;
        std::function<void(const juce::String&)> removeLiveInsert;
        std::function<bool()> liveInsertChangeReady;
        std::function<void(bool)> view;
    } actions;
    std::function<void()> onMixerWiringLayoutChanged;
    std::optional<MachineOpeningPointer> openingPointerGesture() const { return pointerOpening; }
    class WorkspaceViewport final : public juce::Viewport, private juce::Timer
    {
    public:
        explicit WorkspaceViewport(bool vertical = false) : verticalAxis(vertical) {}
        ~WorkspaceViewport() override { stopTimer(); wheelVBlank.reset(); }
        std::function<void()> changed, wheelSettled;
        std::function<bool(const juce::MouseEvent&, const juce::MouseWheelDetails&)> wheel;
        std::function<bool(const juce::KeyPress&)> cameraKey;
        void visibleAreaChanged(const juce::Rectangle<int>&) override
        { if (!writingWheel) stopWheelMotion(); if (changed) changed(); }
        void resized() override { stopWheelMotion(); juce::Viewport::resized(); }
        void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& details) override
        { if (!wheel || !wheel(event, details)) juce::Viewport::mouseWheelMove(event, details); }
        void mouseDown(const juce::MouseEvent& event) override
        {
            if (verticalAxis) stopWheelMotion();
            juce::Viewport::mouseDown(event);
        }
        bool keyPressed(const juce::KeyPress& key) override
        { return (cameraKey && cameraKey(key)) || juce::Viewport::keyPressed(key); }
        void stopWheelMotion() { stopWheelDriver(); wheelValid = false; }
        bool wheelMotionActive() const { return isTimerRunning(); }
        bool scrollHorizontally(const juce::MouseWheelDetails& details, bool animate, bool moveOnFirstDetent)
        {
            const double delta = details.deltaX != 0.f ? details.deltaX : details.deltaY;
            if (!std::isfinite(delta) || delta == 0) return false;
            return scrollWheel(juce::jlimit(-1., 1., delta) * 320., isWheelDetent(details, delta), animate, moveOnFirstDetent);
        }
        bool scrollVerticalDetent(const juce::MouseWheelDetails& details)
        {
            const auto delta = details.deltaY;
            if (!getVerticalScrollBar().isVisible() || !isWheelDetent(details, delta)) return false;
            // Match Viewport's normal step distance, changing only how the
            // legacy notch reaches its destination.
            const double extent = axisExtent();
            const auto distance = juce::roundToInt(juce::jlimit(-extent, extent,
                double(delta) * 14. * getVerticalScrollBar().getSingleStepSize()));
            return distance != 0 && scrollWheel(distance, true, true, true);
        }
        static bool isWheelDetent(const juce::MouseWheelDetails& details, double delta)
        {
            // Windows JUCE does not mark high-resolution WM_MOUSEWHEEL as
            // smooth. Ease only legacy 120-unit-sized notches (120/512 here).
            // This is a delta-size heuristic, not hardware identification.
            if (!std::isfinite(delta)) return false;
            const double notches = std::abs(delta) / .234375;
            return !details.isSmooth && !details.isInertial && notches >= .9999
                && std::abs(notches - std::round(notches)) < .0001;
        }
    private:
        friend class RackView;
        int axisPosition() const { return verticalAxis ? getViewPositionY() : getViewPositionX(); }
        int axisExtent() const
        {
            const auto* content = getViewedComponent();
            return content ? juce::jmax(0, verticalAxis ? content->getHeight() - getViewHeight() : content->getWidth() - getViewWidth()) : 0;
        }
        bool scrollWheel(double distance, bool detent, bool animate, bool moveOnFirstDetent)
        {
            if (!getViewedComponent()) return false;
            const auto now = juce::Time::getMillisecondCounterHiRes();
            if (!wheelValid || now - lastWheelAt > 300 || axisPosition() != lastWheelPosition
                || (!detent && isTimerRunning())) stopWheelMotion();
            if (!wheelValid) { wheelPosition = wheelTarget = axisPosition(); wheelValid = true; lastWheelPosition = axisPosition(); }
            lastWheelAt = now;
            wheelExtent = axisExtent();
            // A burst can queue several detents before the next display frame.
            // Keep the full same-direction distance. If subtracting one detent
            // would STILL move the wrong way, discard only the unseen backlog.
            const auto here = double(axisPosition());
            auto next = (detent ? wheelTarget : wheelPosition) - distance;
            if (detent && isTimerRunning() && (next - here) * distance > 0.)
                next = here - distance;
            next = juce::jlimit(0., double(wheelExtent), next);
            if (animate && detent && isTimerRunning() && next == wheelTarget
                && isShowing() && isEnabled() && !juce::Component::getCurrentlyModalComponent()) return true;
            wheelTarget = next;
            if (animate && detent && isShowing() && isEnabled() && !juce::Component::getCurrentlyModalComponent()
                && std::abs(wheelTarget - axisPosition()) > .5)
            {
                const bool starting = !isTimerRunning();
                if (starting && moveOnFirstDetent)
                {
                    // Move just enough for the next paint to show the input,
                    // even if that paint precedes the first animation callback.
                    const double from = axisPosition(), travel = wheelTarget - from;
                    wheelPosition = from + juce::jlimit(-6., 6., travel * .08);
                    writeWheelPosition();
                }
                wheelFrom = axisPosition(); wheelStartedAt = now;
                // Retarget the curve without postponing a pending frame.
                if (starting) { wheelAdvancedAt = now; startTimerHz(60); }
                attachWheelVBlank();
            }
            else { stopWheelDriver(); wheelPosition = wheelTarget; writeWheelPosition(); }
            return true;
        }
        bool wheelDisplayAvailable() const
        {
            const auto* peer = getPeer();
            if (!peer || !isShowing()) return false;
           #if JUCE_WINDOWS
            return IsWindowVisible(static_cast<HWND>(peer->getNativeHandle())) != FALSE;
           #else
            return true;
           #endif
        }
        void attachWheelVBlank()
        {
            if (wheelVBlank || !isTimerRunning() || !wheelDisplayAvailable()) return;
            wheelVBlank = std::make_unique<juce::VBlankAttachment>(this, [this]
            {
                if (!isTimerRunning() || !wheelDisplayAvailable()) return;
                const juce::ScopedValueSetter<bool> dispatch(wheelVBlankDispatching, true);
                // Input and animation use one clock. This is delivery time, not
                // an assumption about the epoch of the display timestamp.
                const auto now = juce::Time::getMillisecondCounterHiRes();
                wheelVBlankReceivedAt = now; wheelVBlankReceived = true;
                advanceWheelAt(now);
            });
        }
        void detachWheelVBlank()
        {
            wheelVBlankReceived = false;
            if (!wheelVBlank) return;
            if (!wheelVBlankDispatching) { wheelVBlank.reset(); return; }
            // Do not destroy the std::function while it is executing. A new
            // gesture may retain this attachment before cleanup is delivered.
            if (wheelVBlankDetachQueued) return;
            wheelVBlankDetachQueued = true;
            juce::Component::SafePointer<WorkspaceViewport> safe(this);
            juce::MessageManager::callAsync([safe]
            {
                if (!safe) return;
                safe->wheelVBlankDetachQueued = false;
                if (!safe->isTimerRunning() || !safe->wheelDisplayAvailable()) safe->detachWheelVBlank();
            });
        }
        void stopWheelDriver() { stopTimer(); detachWheelVBlank(); }
        void writeWheelPosition()
        {
            lastWheelPosition = juce::roundToInt(wheelPosition);
            const juce::ScopedValueSetter<bool> guard(writingWheel, true);
            if (lastWheelPosition != axisPosition())
                setViewPosition(verticalAxis ? getViewPositionX() : lastWheelPosition, verticalAxis ? lastWheelPosition : 0);
            if (axisPosition() != lastWheelPosition) stopWheelMotion();
        }
        void timerCallback() override
        {
            if (wheelDisplayAvailable()) attachWheelVBlank(); else detachWheelVBlank();
            const auto now = juce::Time::getMillisecondCounterHiRes();
            // Timer is only the finite missing/stale-display fallback. It must
            // not insert an independent pose between fresh display callbacks.
            if (!wheelVBlankReceived || now < wheelVBlankReceivedAt || now - wheelVBlankReceivedAt >= 50.)
                advanceWheelAt(now);
        }
        void advanceWheelAt(double now)
        {
            if (!isTimerRunning() || !std::isfinite(now)) return;
            if (!isShowing() || !isEnabled() || juce::Component::getCurrentlyModalComponent() || !getViewedComponent()
                || axisPosition() != lastWheelPosition || axisExtent() != wheelExtent)
            { stopWheelMotion(); return; }
           #if JUCE_WINDOWS
            if (getPeer() && !wheelDisplayAvailable()) { stopWheelMotion(); return; }
           #endif
            now = juce::jmax(now, wheelAdvancedAt); wheelAdvancedAt = now;
            const double t = juce::jlimit(0., 1., (now - wheelStartedAt) / 140.);
            const double rest = 1. - t;
            wheelPosition = wheelFrom + (wheelTarget - wheelFrom) * (1. - rest * rest * rest);
            if (t >= 1.) { wheelPosition = wheelTarget; stopWheelDriver(); }
            writeWheelPosition();
            // The rounded last pixel often arrives before the end of the
            // curve. There may be no later paint to prime neighbouring strips.
            if (t >= 1. && wheelSettled) wheelSettled();
        }
        double wheelPosition = 0, wheelTarget = 0, wheelFrom = 0, wheelStartedAt = 0, lastWheelAt = 0;
        const bool verticalAxis;
        int lastWheelPosition = 0, wheelExtent = 0;
        bool writingWheel = false, wheelValid = false;
        std::unique_ptr<juce::VBlankAttachment> wheelVBlank;
        double wheelAdvancedAt = 0, wheelVBlankReceivedAt = 0;
        bool wheelVBlankReceived = false, wheelVBlankDispatching = false, wheelVBlankDetachQueued = false;
    };
    // A cold bank can expose many identical mute, solo and rack keys in
    // one paint. Keep only the resting ink, never the button or its state.
    // Hover, focus and intermediate press frames use the real control.
    struct StripButtonFaces
    {
        struct Key
        {
            juce::Rectangle<int> box;
            juce::String caption;
            juce::Colour fill, text;
            juce::Point<float> phase;
            hifi::Skin skin;
            int backend;
            float scale;
            bool rack, enabled, latched;
            bool operator==(const Key&) const = default;
        };
        struct Stamp { Key key{}; juce::Image image; };
        std::array<Stamp, 12> stamps;
        size_t next = 0;
        template <typename Draw>
        bool paint(juce::Graphics& g, juce::TextButton& button, bool rack, Draw&& draw)
        {
            if (button.hasKeyboardFocus(false) || button.getAlpha() != 1.f || button.isTransformed()
                || button.getConnectedEdgeFlags() || button.getProperties().contains("auraButtonRole")
                || !dynamic_cast<hifi::LookAndFeel*>(&button.getLookAndFeel())) return false;
            auto& context = g.getInternalContext();
            const float scale = context.getPhysicalPixelScaleFactor();
            if (context.isVectorDevice() || !std::isfinite(scale) || scale < 1.f || scale > 2.f) return false;
            const auto box = button.getLocalBounds();
            // A 25-unit rack key is 37.5 pixels tall at 150%. Paint the
            // engraved face on the parent's actual pixel grid rather than
            // rescaling a rounded texture through the text a second time.
            const auto at = button.getPosition().toFloat() * scale;
            const auto phase = rack ? at - at.roundToInt().toFloat() : juce::Point<float>{};
            const auto pixels = rack ? (box.toFloat() * scale).translated(phase.x, phase.y).getSmallestIntegerContainer()
                                     : box * scale;
            const auto offset = phase - pixels.getPosition().toFloat();
            if (pixels.isEmpty() || pixels.getWidth() > 240 || pixels.getHeight() > 64) return false;
            const auto type = context.getPreferredImageTypeForTemporaryImages();
            if (!type) return false;
            const bool on = button.getToggleState();
            const Key key {box, button.getButtonText(),
                button.findColour(on ? juce::TextButton::buttonOnColourId : juce::TextButton::buttonColourId),
                button.findColour(on ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId),
                phase, hifi::currentSkin(), type->getTypeID(), scale, rack, button.isEnabled(), on};
            auto hit = std::find_if(stamps.begin(), stamps.end(), [&](const auto& s) { return s.image.isValid() && s.key == key; });
            if (hit == stamps.end())
            {
                juce::Image image(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, *type);
                if (!image.isValid()) return false;
                {
                    juce::Graphics target(image);
                    target.addTransform(juce::AffineTransform::scale(scale).translated(offset));
                    draw(target);
                }
                hit = stamps.begin() + (next++ % stamps.size());
                *hit = {key, std::move(image)};
            }
            g.setOpacity(1.f);
            const auto transform = rack ? juce::AffineTransform::translation(-offset).scaled(1.f / scale)
                : juce::AffineTransform::scale(float(box.getWidth()) / pixels.getWidth(), float(box.getHeight()) / pixels.getHeight());
            g.drawImageTransformed(hit->image, transform);
            return true;
        }
    } stripButtons;
    struct Card final : public juce::Component
    {
        // Lives in the unscaled viewport layer but dies with this machine.
        // A release must never follow a label to a different machine or pose.
        struct OverviewKey final : juce::TextButton
        {
            explicit OverviewKey(Card& c) : owner(c)
            {
                setComponentID("overview-key-" + c.state.id);
                setMouseCursor(juce::MouseCursor::PointingHandCursor);
                setWantsKeyboardFocus(false); // Arrow keys and Return already navigate the chassis.
                setMouseClickGrabsKeyboardFocus(false);
                onClick = [this]
                {
                    auto& panel = owner.cabinet;
                    if (cancelled || !isShowing() || !owner.isEnabled() || !panel.showOverviewKeys()) return;
                    const auto id = owner.state.id;
                    owner.grabKeyboardFocus();
                    panel.revealNode(id, NodeFraming::centre);
                };
            }
            void mouseEnter(const juce::MouseEvent& e) override
            {
                juce::TextButton::mouseEnter(e);
                auto& panel = owner.cabinet;
                if (!e.mods.isAnyMouseButtonDown() && isShowing() && panel.showOverviewKeys())
                {
                    panel.overviewHover = owner.state.id;
                    panel.refreshNodeTrace();
                }
            }
            void mouseExit(const juce::MouseEvent& e) override
            {
                juce::TextButton::mouseExit(e);
                auto& panel = owner.cabinet;
                if (panel.overviewHover == owner.state.id) panel.clearOverviewHover();
            }
            void mouseDown(const juce::MouseEvent& e) override
            {
                pressedAt = getBounds();
                cancelled = !e.mods.isLeftButtonDown() || e.mods.isPopupMenu();
                juce::TextButton::mouseDown(e);
            }
            void mouseUp(const juce::MouseEvent& e) override
            {
                cancelled |= e.mouseWasDraggedSinceMouseDown() || pressedAt != getBounds()
                    || !getLocalBounds().contains(e.getPosition());
                juce::Component::SafePointer<OverviewKey> alive(this);
                juce::TextButton::mouseUp(e);
                if (alive) cancelled = false;
            }
            void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
            {
                auto& panel = owner.cabinet;
                if (!e.mods.isAnyMouseButtonDown() && panel.showOverviewKeys())
                    panel.wheelCameraAt(e.getEventRelativeTo(&panel.viewport).position, wheel);
            }
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                const bool active = owner.cabinet.selectedId == owner.state.id;
                const auto rim = active || over || down ? hifi::copper : hifi::muted;
                auto glass = getLocalBounds().toFloat().reduced(1.f);
                hifi::lacquerGlass(g, glass, 4.f);
                g.setColour(rim.withAlpha(down ? .28f : over || active ? .13f : .035f));
                g.fillRoundedRectangle(glass, 4.f);
                g.setColour(rim.withAlpha(over || active ? .96f : .6f));
                g.drawRoundedRectangle(glass, 4.f, 1.f);
                auto area = getLocalBounds().reduced(9, 3);
                const auto lens = area.removeFromRight(14).toFloat().getCentre().translated(-2.f, -1.f);
                g.setColour(hifi::copper);
                g.drawEllipse(lens.x - 5, lens.y - 5, 10, 10, 1.4f);
                g.drawLine(lens.x + 3.5f, lens.y + 3.5f, lens.x + 7, lens.y + 7, 1.6f);
                g.drawLine(lens.x - 2.5f, lens.y, lens.x + 2.5f, lens.y, 1.f);
                g.drawLine(lens.x, lens.y - 2.5f, lens.x, lens.y + 2.5f, 1.f);
                hifi::screenText(g, getButtonText(), area.withTrimmedRight(6), 15.f,
                    active || over ? hifi::copper : hifi::ink, juce::Justification::centredLeft, 1, true);
            }
            Card& owner;
            juce::Rectangle<int> pressedAt;
            bool cancelled = false;
        };
        std::unique_ptr<OverviewKey> overviewKey;
        struct StatusLamp final : juce::Label
        {
            void paint(juce::Graphics& g) override
            { hifi::screenText(g, getText(), getLocalBounds().reduced(3, 1), getFont().getHeight(), findColour(juce::Label::textColourId)); }
        } lamp;
        // A channel with an ordinary status can use the same window for
        // direct rack selection. Warnings always get the original lamp back.
        struct RackKey final : juce::TextButton
        {
            explicit RackKey(Card& channel) : owner(channel) {}
            Card& owner;
            void focusGained(FocusChangeType cause) override
            {
                juce::TextButton::focusGained(cause);
                if (cause != focusChangedByMouseClick) owner.cabinet.revealControl(owner);
            }
            bool keyPressed(const juce::KeyPress& key) override
            {
                if (key.getKeyCode() == juce::KeyPress::leftKey || key.getKeyCode() == juce::KeyPress::rightKey)
                    return owner.cabinet.cardKey(owner.state.id, key);
                return juce::TextButton::keyPressed(key);
            }
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                const auto touch = hifi::controlPose(*this, over, down);
                if (!over && !down && touch.light == 0.f && touch.press == 0.f
                    && owner.cabinet.stripButtons.paint(g, *this, true, [this](juce::Graphics& target)
                       { draw(target, 0.f, 0.f); })) return;
                draw(g, touch.light, touch.press);
            }
            void draw(juce::Graphics& g, float over, float down)
            {
                const auto glass = getLocalBounds().toFloat().reduced(1.5f);
                hifi::lacquerGlass(g, glass, 3.f);
                const bool active = getToggleState();
                const auto accent = active ? hifi::copper : hifi::ink;
                if (active || over > 0.f || down > 0.f)
                {
                    g.setColour(accent.withAlpha(juce::jmax(active ? .17f : .09f * over, .30f * down)));
                    g.fillRoundedRectangle(glass.reduced(1.f), 2.f);
                }
                g.setColour(hasKeyboardFocus(false) ? hifi::accent : accent.withAlpha(active ? .82f : .25f + .57f * over));
                g.drawRoundedRectangle(glass, 3.f, hasKeyboardFocus(false) ? 1.6f : 1.f);
                auto text = getLocalBounds().reduced(6, 1);
                const auto pilot = text.removeFromLeft(12).toFloat().getCentre();
                if (active)
                {
                    g.setColour(accent.withAlpha(.18f));
                    g.fillEllipse(pilot.x - 5, pilot.y - 5, 10, 10);
                }
                g.setColour(active ? accent : hifi::muted.withAlpha(.65f));
                g.fillEllipse(pilot.x - 2.5f, pilot.y - 2.5f, 5, 5);
                const auto arrow = text.removeFromRight(12);
                hifi::screenText(g, getButtonText(), text, 12.f, accent, juce::Justification::centred);
                hifi::screenText(g, juce::String::fromUTF8("›"), arrow, 14.f, accent, juce::Justification::centred);
            }
        };
        std::unique_ptr<RackKey> rackKey;
        enum class Face { node, terminal, input, strip, output, insert, patch, send };
        Face face = Face::node;
        juce::String mixerRouteCaption, mixerRouteSource, mixerRouteDestination;
        std::vector<bool> nodeInputPresentation;
        int nodeUnusedInputs = 0;
        bool nodeInputPresented(int port) const
        { return port >= 0 && port < state.inputPorts && (face != Face::node || nodeInputPresentation.size() != size_t(state.inputPorts)
            || nodeInputPresentation[size_t(port)]); }
        struct FocusSlider final : MeteredSlider
        {
            std::function<bool(juce::Rectangle<int>)> repaintLights;
            void repaintSignalLights(juce::Rectangle<int> area) override
            {
                if (!repaintLights || !repaintLights(area)) MeteredSlider::repaintSignalLights(area);
            }
            std::function<void(FocusChangeType)> reveal;
            std::function<bool(const juce::MouseEvent&, const juce::MouseWheelDetails&)> navigateWheel;
            // Both JUCE setters rebuild the editable label. When the dial
            // becomes a fader (or vice versa), let the style change build
            // it once, with the final readout geometry already in place.
            bool deferReadoutRefresh = false;
            void lookAndFeelChanged() override
            {
                if (!deferReadoutRefresh) MeteredSlider::lookAndFeelChanged();
            }
            void setFaceStyle(SliderStyle style, TextEntryBoxPosition position, int width, int height)
            {
                {
                    juce::ScopedValueSetter<bool> defer(deferReadoutRefresh, getSliderStyle() != style);
                    setTextBoxStyle(position, false, width, height);
                }
                setSliderStyle(style);
            }
            bool hitTest(int x, int y) override
            {
                if (getSliderStyle() != juce::Slider::LinearVertical || !bool(getProperties()["auraGainFader"]))
                    return MeteredSlider::hitTest(x,y);
                // Keep the whole readout editable, and a generous 48px lane
                // around the 36px cap. Blank chassis belongs to bank panning.
                const auto layout=getLookAndFeel().getSliderLayout(*this);
                const auto lane=layout.sliderBounds.expanded(0,10).withX(layout.sliderBounds.getCentreX()-24).withWidth(48);
                return MeteredSlider::hitTest(x,y) && (lane.contains(x,y) || layout.textBoxBounds.contains(x,y));
            }
            void focusGained(FocusChangeType cause) override { MeteredSlider::focusGained(cause); if (reveal) reveal(cause); }
            void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
            {
                if (navigateWheel && navigateWheel(event, wheel)) return;
                if (!bool(getProperties()["auraGainFader"]) || !event.mods.isCommandDown()
                    || getInterval() <= 0 || getMaximum() <= getMinimum())
                    return MeteredSlider::mouseWheelMove(event, wheel);

                // One native gain step per deliberate wheel event. Keep
                // JUCE's direction, gesture bracketing and duplicate filter,
                // including events forwarded by the editable number.
                const auto magnitude = juce::jmax(std::abs(wheel.deltaX), std::abs(wheel.deltaY));
                if (!(magnitude > 0.f)) return;
                const auto step = float(getInterval() / (getMaximum() - getMinimum()));
                auto fine = wheel;
                fine.deltaX = (wheel.deltaX / magnitude) * step;
                fine.deltaY = (wheel.deltaY / magnitude) * step;
                MeteredSlider::mouseWheelMove(event, fine);
            }
        };
        struct FocusButton final : juce::TextButton
        {
            std::function<void(FocusChangeType)> reveal;
            bool captureOpeningPointer = false;
            std::optional<MachineOpeningPointer> pointerRelease;
            void mouseUp(const juce::MouseEvent& event) override
            {
                if (!captureOpeningPointer) { juce::TextButton::mouseUp(event); return; }
                const juce::Component::SafePointer<FocusButton> owner(this);
                const auto previous = pointerRelease;
                const juce::ScopeGuard restore {[owner,previous] { if (owner) owner->pointerRelease=previous; }};
                // Button::mouseUp calls onClick synchronously. Keyboard and
                // queued triggerClick never inherit this release-only scope.
                pointerRelease=MachineOpeningPointer::from(event);
                juce::TextButton::mouseUp(event);
            }
            StripButtonFaces* stripButtons = nullptr;
            bool screenGlyph = false, screenActive = false, effectSwitch = false;
            bool previewNavigation = false, selectedInsert = false, draftSwitch = false;
            bool screenMultiline = false;
            std::array<juce::String, 2> screenRows;
            juce::String screenSubtitle, starterID;
            float screenSize = 15.f;
            void focusGained(FocusChangeType cause) override { juce::TextButton::focusGained(cause); if (reveal) reveal(cause); }
            void paintEffectSwitchFace(juce::Graphics& g, juce::Colour colour)
            {
                hifi::effectSwitchFace(g, getLocalBounds(), !getToggleState(), draftSwitch, colour.getFloatAlpha());
            }
            void paintEffectSwitch(juce::Graphics& g, juce::Colour colour)
            {
                const float target = getToggleState() ? 0.f : 1.f;
                const auto thumb = hifi::controlPose(*this, false, false, target).position;
                // Never store a transitional position in the shared static faces.
                if (thumb != target)
                {
                    hifi::effectSwitchFace(g, getLocalBounds(), !getToggleState(), draftSwitch, colour.getFloatAlpha(), thumb);
                    return;
                }
                auto& context = g.getInternalContext();
                const auto scale = context.getPhysicalPixelScaleFactor();
                if (context.isVectorDevice() || !std::isfinite(scale) || scale < 1.f || scale > 2.f)
                { paintEffectSwitchFace(g, colour); return; }
                const auto bounds = getLocalBounds();
                const auto pixels = bounds.toFloat() * scale;
                const auto raster = pixels.toNearestInt();
                if (pixels != raster.toFloat() || raster.isEmpty() || raster.getWidth() > 192 || raster.getHeight() > 96)
                { paintEffectSwitchFace(g, colour); return; }
                const auto type = context.getPreferredImageTypeForTemporaryImages();
                if (!type) { paintEffectSwitchFace(g, colour); return; }

                struct Key
                {
                    juce::Rectangle<int> bounds;
                    juce::String text;
                    juce::Colour colour;
                    hifi::Skin skin;
                    float scale;
                    int backend;
                    bool enabled, bypassed, draft;
                    bool operator==(const Key&) const = default;
                };
                struct Stamp { Key key{}; juce::Image image; };
                // Shared by compact switches on the message thread. Pending
                // commands often alternate the same enabled/disabled faces.
                static std::array<Stamp, 8> faces;
                static size_t next = 0;
                const Key key{bounds, getButtonText(), colour, hifi::currentSkin(), scale,
                    type->getTypeID(), isEnabled(), getToggleState(), draftSwitch};
                auto stamp = std::find_if(faces.begin(), faces.end(),
                    [&](const auto& entry) { return entry.image.isValid() && entry.key == key; });
                if (stamp == faces.end())
                {
                    juce::Image image(juce::Image::ARGB, raster.getWidth(), raster.getHeight(), true, *type);
                    if (!image.isValid()) { paintEffectSwitchFace(g, colour); return; }
                    {
                        juce::Graphics face(image);
                        face.addTransform(juce::AffineTransform::scale(scale));
                        paintEffectSwitchFace(face, colour);
                    }
                    stamp = faces.begin() + next;
                    *stamp = {key, std::move(image)};
                    next = (next + 1) % faces.size();
                }
                g.setOpacity(1.f);
                g.drawImageTransformed(stamp->image, juce::AffineTransform::scale(1.f / scale));
            }
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                if (!screenGlyph)
                {
                    if (stripButtons && !over && !down)
                    {
                        const auto touch = hifi::controlPose(*this, false, false);
                        if (touch.light == 0.f && touch.press == 0.f
                            && stripButtons->paint(g, *this, false, [this](juce::Graphics& target)
                               { juce::TextButton::paintButton(target, false, false); })) return;
                    }
                    juce::TextButton::paintButton(g, over, down);
                    return;
                }
                // A drawer locks the controls underneath, but its shield still
                // routes Open and Close. Only those keys retain full contrast.
                const auto colour = (screenActive ? hifi::copper : hifi::ink).withMultipliedAlpha(isEnabled() || previewNavigation ? 1.f : .4f);
                if (selectedInsert)
                {
                    // This is a position marker in the locked preview. The
                    // drawer header owns Back. The same row remains clickable.
                    const auto area = getLocalBounds().reduced(3, 2);
                    g.setColour(hifi::copper.withAlpha(.09f));
                    g.fillRoundedRectangle(area.toFloat(), 3.f);
                    g.setColour(hifi::copper);
                    g.fillRoundedRectangle(float(area.getX()), float(area.getY() + 3), 2.f,
                                           float(juce::jmax(1, area.getHeight() - 6)), 1.f);
                    hifi::screenText(g, getButtonText(), area.withTrimmedLeft(3), 13.f, colour, juce::Justification::centred);
                    return;
                }
                if (!effectSwitch) hifi::lacquerGlass(g,getLocalBounds().toFloat().reduced(1),2);
                if (effectSwitch) paintEffectSwitch(g, colour);
                else if (screenSubtitle.isNotEmpty())
                {
                    const auto touch = hifi::controlPose(*this, over, down);
                    const int travel = juce::roundToInt(3.f * touch.light);
                    auto text = getLocalBounds().reduced(12, 5).withTrimmedRight(14).translated(travel, juce::roundToInt(touch.press));
                    if (text.getWidth() >= 186)
                    {
                        paintStarterSymbol(g, text.removeFromLeft(34), starterID, isEnabled());
                        text.removeFromLeft(12);
                    }
                    const bool roomy = text.getHeight() >= 46 && text.getWidth() >= 170;
                    text = text.withSizeKeepingCentre(text.getWidth(), roomy ? 44 : 36);
                    hifi::screenText(g, getButtonText(), text.removeFromTop(roomy ? 23 : 18), roomy ? 17.f : 15.f, colour);
                    hifi::screenText(g, screenSubtitle, text, roomy ? 13.f : 12.f, hifi::muted.withMultipliedAlpha(isEnabled() ? 1.f : .55f));
                    hifi::screenText(g, juce::String::fromUTF8("›"), getLocalBounds().withTrimmedRight(5 - travel).removeFromRight(16),
                        16.f, hifi::copper.withMultipliedAlpha(isEnabled() ? 1.f : .4f), juce::Justification::centred);
                }
                else if (screenMultiline)
                {
                    for (int row = 0; row < 2; ++row)
                        hifi::screenText(g,screenRows[size_t(row)],
                            getLocalBounds().withY(row*20).withHeight(18).reduced(5,0).withTrimmedRight(14),screenSize,colour);
                    const float x=float(getWidth()-9),y=float(getHeight())*.5f;
                    juce::Path arrow;arrow.startNewSubPath(x-3,y-2);arrow.lineTo(x,y+2);arrow.lineTo(x+3,y-2);
                    hifi::screenPath(g,arrow,colour,1.2f);
                }
                else hifi::screenText(g,getButtonText(),getLocalBounds().reduced(2),screenSize,colour,juce::Justification::centred);
                if (over || down || hasKeyboardFocus(false))
                { g.setColour(hifi::copper.withAlpha(.65f)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.5f),2,1); }
            }
        };
        struct TargetPlate final : juce::TextButton
        {
            std::function<void(FocusChangeType)> reveal;
            void focusGained(FocusChangeType cause) override { juce::TextButton::focusGained(cause); if (reveal) reveal(cause); }
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                hifi::lacquerGlass(g, getLocalBounds().toFloat(), 2);
                hifi::screenText(g, getButtonText(), getLocalBounds().reduced(3,1).withTrimmedRight(14), 12.f, hifi::ink);
                hifi::screenText(g, juce::String::fromUTF8("↗"), getLocalBounds().removeFromRight(16), 12.f, hifi::copper);
                if (over || down || hasKeyboardFocus(false))
                { g.setColour(hifi::copper.withAlpha(.65f)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.5f),2,1); }
            }
        } sendTarget;
        struct Ear final : public juce::Component, public juce::SettableTooltipClient
        {
            std::function<void(int, const juce::MouseEvent&)> gesture;
            std::function<bool(const juce::KeyPress&)> key;
            std::function<void()> cancelled;
            bool rackGrip = false;
            Ear() { setRepaintsOnMouseActivity(true); }
            void focusGained(FocusChangeType) override { repaint(); }
            void focusLost(FocusChangeType) override { if (cancelled) cancelled(); repaint(); }
            void mouseDown(const juce::MouseEvent& e) override { grabKeyboardFocus(); if (gesture) gesture(0, e); }
            void mouseDrag(const juce::MouseEvent& e) override { if (gesture) gesture(1, e); }
            void mouseUp(const juce::MouseEvent& e) override { if (gesture) gesture(2, e); }
            bool keyPressed(const juce::KeyPress& e) override { return key && key(e); }
            void paint(juce::Graphics& g) override
            {
                const float x = getWidth() * .5f;
                if (rackGrip)
                {
                    const auto grip = getLocalBounds().toFloat().reduced(2.f);
                    g.setColour(juce::Colour(0xff17191a)); g.fillRoundedRectangle(grip, 3.f);
                    const float y = grip.getCentreY();
                    g.setColour(isMouseOverOrDragging() ? hifi::copper : hifi::muted);
                    for (float offset : {-4.f, 0.f, 4.f})
                        for (float column : {-2.f, 2.f})
                            g.fillEllipse(x + column - 1.f, y + offset - 1.f, 2.f, 2.f);
                }
                else
                {
                    juce::Path p; p.startNewSubPath(x - 4, 9); p.lineTo(x - 4, float(getHeight() - 10));
                    p.quadraticTo(x, float(getHeight() - 5), x + 4, float(getHeight() - 10)); p.lineTo(x + 4, 9);
                    g.setColour(juce::Colours::black.withAlpha(.75f)); g.strokePath(p, juce::PathStrokeType(6));
                    g.setColour(juce::Colour(isMouseOverOrDragging() ? 0xffb1b4ae : 0xff737873)); g.strokePath(p, juce::PathStrokeType(2));
                }
                if (hasKeyboardFocus(false)) { g.setColour(hifi::copper); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1), 3, 1); }
            }
        } handle;
        struct Nameplate final : juce::Label
        {
            Card& owner;
            explicit Nameplate(Card& item) : owner(item) {}
            bool adjustmentKey = false;
            void setAdjustmentKey(bool available)
            {
                if (std::exchange(adjustmentKey, available) != available)
                    invalidateAccessibilityHandler();
            }
            std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
            {
                if (!adjustmentKey) return juce::Label::createAccessibilityHandler();
                auto actions = juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press, [this]
                {
                    if (!adjustmentKey || !isEnabled() || !isShowing() || isBeingEdited()
                        || owner.cabinet.insertDrag.active || owner.cabinet.machineEditingContext
                        || isCurrentlyBlockedByAnotherModalComponent() || !singleClickAvailable || !singleClickAvailable()) return;
                    owner.activateEdit();
                });
                return std::make_unique<juce::AccessibilityHandler>(*this, juce::AccessibilityRole::button, std::move(actions));
            }
            bool ownsRackGesture() const
            {
                const auto& drag = owner.cabinet.insertDrag;
                return drag.fromName && drag.source.getComponent() == &owner;
            }
            static bool unmodified(const juce::MouseEvent& e)
            {
                return !e.mods.isAnyModifierKeyDown() && !e.mods.isPopupMenu() && !e.mods.isMiddleButtonDown();
            }
            std::function<void()> selected, edited, rejected, popup;
            std::function<void(const juce::MouseEvent&)> activatedByPointer;
            std::function<bool()> activated, singleClickAvailable;
            bool primaryPress = false, singleDispatched = false;
            void mouseDown(const juce::MouseEvent& event) override
            {
                if (event.getNumberOfClicks() <= 1) singleDispatched = false;
                primaryPress = getLocalBounds().toFloat().contains(event.position) && isEnabled() && isVisible() && !isBeingEdited() && singleClickAvailable && singleClickAvailable()
                    && event.mods.isLeftButtonDown() && !event.mods.isPopupMenu() && !event.mods.isMiddleButtonDown()
                    && !event.mods.isAnyModifierKeyDown();
                if (event.mods.isPopupMenu()) { if (popup) popup(); return; }
                juce::Label::mouseDown(event);
                if (selected) selected();
                // Pin the row and routing at press time. A later graph refresh,
                // Escape or focus change must not arm a new move on mouseDrag.
                auto& rack = owner.cabinet;
                if (primaryPress && event.getNumberOfClicks() == 1 && event.source.isMouse()
                    && rack.isGuidedEffectsRack() && rack.canDragInsert(owner))
                    rack.insertHandleGesture(owner.state.id, 0, event.getEventRelativeTo(&rack.rackViewport).position, true);
            }
            void mouseDrag(const juce::MouseEvent& event) override
            {
                if (ownsRackGesture())
                {
                    auto& rack = owner.cabinet;
                    const int dx = std::abs(event.getDistanceFromDragStartX());
                    const int dy = std::abs(event.getDistanceFromDragStartY());
                    if (!unmodified(event) || !event.mods.isLeftButtonDown()
                        || (!rack.insertDrag.moved && dx >= 8 && dx > dy))
                        rack.cancelInsertDrag(true);
                    else if (rack.insertDrag.moved || dy >= 8)
                    {
                        primaryPress = false;
                        rack.insertHandleGesture(owner.state.id, 1, event.getEventRelativeTo(&rack.rackViewport).position);
                        return;
                    }
                }
                if (event.mods.isAnyModifierKeyDown() || !event.mods.isLeftButtonDown()
                    || event.mods.isPopupMenu() || event.mods.isMiddleButtonDown()
                    || event.mouseWasDraggedSinceMouseDown() || event.getDistanceFromDragStart() >= 5)
                    primaryPress = false;
                juce::Label::mouseDrag(event);
            }
            void mouseUp(const juce::MouseEvent& event) override
            {
                const bool activate = primaryPress && !event.mouseWasDraggedSinceMouseDown() && event.getNumberOfClicks() == 1
                    && event.mods.isLeftButtonDown() && !event.mods.isPopupMenu() && !event.mods.isMiddleButtonDown() && !event.mods.isAnyModifierKeyDown()
                    && getLocalBounds().toFloat().contains(event.position) && isEnabled() && isVisible() && !isBeingEdited()
                    && singleClickAvailable && singleClickAvailable();
                primaryPress = false;
                if (ownsRackGesture())
                {
                    auto& rack = owner.cabinet;
                    if (rack.insertDrag.moved && unmodified(event))
                    {
                        rack.insertHandleGesture(owner.state.id, 2, event.getEventRelativeTo(&rack.rackViewport).position);
                        return;
                    }
                    rack.cancelInsertDrag(true);
                }
                if (!activate) { juce::Label::mouseUp(event); return; }
                // A live editor action may toggle or destroy its owner. Retire
                // this press before dispatch, then consume the paired double click.
                singleDispatched = true;
                const auto pointerAction = activatedByPointer;
                if (pointerAction) { pointerAction(event); return; }
                const auto action = activated;
                if (action) action();
            }
            void mouseDoubleClick(const juce::MouseEvent& event) override
            {
                if (!event.mods.isLeftButtonDown() || event.mods.isPopupMenu() || event.mods.isMiddleButtonDown()) return;
                if (singleClickAvailable && singleClickAvailable())
                {
                    if (event.mods.isAnyModifierKeyDown() || event.mouseWasDraggedSinceMouseDown()) return;
                    if (singleDispatched) { singleDispatched = false; return; }
                }
                const auto action = activated;
                if (action && action()) return;
                juce::Label::mouseDoubleClick(event);
            }
            void cancelPress()
            {
                primaryPress = false;
                if (ownsRackGesture()) owner.cabinet.cancelInsertDrag();
            }
            void enablementChanged() override { if (!isEnabled()) cancelPress(); juce::Label::enablementChanged(); }
            void visibilityChanged() override { if (!isVisible()) cancelPress(); juce::Label::visibilityChanged(); }
            static juce::String normalise(const juce::String& text) { return text.replaceCharacters("\r\n\t", "   ").trim(); }
            static bool valid(const juce::String& text) { const auto name = normalise(text); return name.isNotEmpty() && name.length() <= 80; }
            void mouseEnter(const juce::MouseEvent& event) override
            {
                juce::Label::mouseEnter(event);
                if (owner.compactNameOpens()) repaint();
            }
            void mouseExit(const juce::MouseEvent& event) override
            {
                juce::Label::mouseExit(event);
                if (owner.compactNameOpens()) repaint();
            }
            // The full legend opens the panel. Light its entire boundary
            // without changing the hit area, title, layout or drag owner.
            void paint(juce::Graphics& g) override
            {
                if (!isMouseOver() || !isEnabled() || !owner.compactNameOpens() || isBeingEdited()
                    || !singleClickAvailable || !singleClickAvailable() || ownsRackGesture()) return;
                auto glass = getLocalBounds().toFloat().reduced(.5f);
                g.setColour(hifi::copper.withAlpha(.065f)); g.fillRoundedRectangle(glass, 2.f);
                g.setColour(hifi::copper.withAlpha(.62f)); g.drawRoundedRectangle(glass, 2.f, 1.f);
            }
            void textWasEdited() override { if (edited) edited(); }
            void textEditorReturnKeyPressed(juce::TextEditor& editor) override
            {
                if (!valid(editor.getText()))
                {
                    editor.setTooltip(juce::String::fromUTF8("名称需为1至80字；未保存，请修改或按Esc取消。"));
                    if (rejected) rejected();
                    return;
                }
                hideEditor(false);
            }
            using juce::Label::textEditorEscapeKeyPressed;
        } nameplate{*this};
        struct PreviewSettings final : juce::Label
        {
            Card& owner;
            explicit PreviewSettings(Card& card) : owner(card)
            {
                setEditable(false, false, false);
                setInterceptsMouseClicks(true, false);
                setWantsKeyboardFocus(false); setMouseClickGrabsKeyboardFocus(false);
            }
            void paint(juce::Graphics& g) override { owner.paintPreviewSettings(g); }
        } previewSettings{*this};
        // Compose the LEDs immediately over their own cached channel, before
        // any siblings, popups or viewport masks. They never take mouse focus.
        bool drawingStripFace = false, drawingOnBase = false;
        struct CardImage final : CameraAwareCardCache
        {
            Card& card;
            bool separated = false;
            CardImage(Card& c, std::function<Camera()> state, std::function<void()> settled)
                : CameraAwareCardCache(c, std::move(state), std::move(settled)), card(c) {}
            Backing newTransparentBacking(const juce::ImageType& type, juce::Rectangle<int> pixels, float density, bool canSplit) override
            {
                auto backing = card.nodeBase(type, pixels, density, canSplit);
                card.drawingOnBase = backing.image.isValid();
                return backing;
            }
            void paint(juce::Graphics& g) override
            {
                const juce::ScopedValueSetter<bool> unprimed(card.drawingOnBase, false);
                const bool split = card.canSeparateLights();
                if (split != separated) { invalidateAll(); separated = split; }
                {
                    const juce::ScopedValueSetter<bool> plate(card.drawingStripFace, split);
                    CameraAwareCardCache::paint(g);
                }
                if (split)
                {
                    card.paintStripLights(g);
                    if (card.face == Face::strip) card.cabinet.queueBankWarmup();
                }
            }
        };
        bool canSeparateLights() const
        {
            if (!cabinet.mixerView || (face != Face::input && face != Face::output && face != Face::strip)
                || !getParentComponent() || getAlpha() != 1.f || isTransformed()) return false;
            // In the read-only strip the scale and cap follow the divider.
            // Keep their changing geometry out of the full-height metal face,
            // even in the few pixels before the first lamp can fit.
            if (cabinet.machineEditingContext)
                return !gain.isVisible();
            return gain.isVertical() && gain.isVisible() && gain.getAlpha() == 1.f && !gain.isTransformed();
        }
        bool refreshStripLights(juce::Rectangle<int> local)
        {
            if (!canSeparateLights()) return false;
            const auto* cache = dynamic_cast<const CardImage*>(getCachedComponentImage());
            if (!cache || !cache->separated) return false;
            auto* parent = getParentComponent();
            parent->repaint(parent->getLocalArea(this, local.getIntersection(getLocalBounds())));
            return true;
        }
        // The forty fader LEDs have a finite visible state. Keep only the
        // current narrow ribbon per strip, never the dial, cap or faceplate.
        struct FaderRibbon
        {
            juce::Image ink;
            juce::Rectangle<int> layout;
            juce::Point<int> position;
            MeteredSlider::SegmentLights cells;
            int cap = 0;
            float scale = 0.f;
            void draw(juce::Graphics& g, MeteredSlider& slider, juce::Rectangle<int> face)
            {
                const auto body = slider.getLookAndFeel().getSliderLayout(slider).sliderBounds;
                const auto area = juce::Rectangle<int>(body.getCentreX()-5, body.getY(), 10, body.getHeight());
                const auto offset = slider.getPosition();
                const auto strip = area + offset;
                if (area.isEmpty() || !g.clipRegionIntersects(strip)) return;
                const auto paintDirect = [&] { g.setOrigin(offset); slider.paintSignalLights(g); };
                const auto dpi = g.getInternalContext().getPhysicalPixelScaleFactor();
                if (g.getInternalContext().isVectorDevice() || !std::isfinite(dpi) || dpi < 1 || dpi > 4
                    || area.getHeight()*dpi > 4096 || !slider.getLocalBounds().contains(area))
                { paintDirect(); return; }
                // A cropped copy of the strip must land on the same device
                // pixels as the full card. A strip-local origin can be half a
                // pixel off at 125% and blur the lit rail below the thumb.
                const auto crop = strip.toFloat().transformedBy(juce::AffineTransform::scale(dpi)).getSmallestIntegerContainer();
                const auto pixels = face * dpi;
                if (pixels.isEmpty()) { paintDirect(); return; }
                const auto next = slider.segmentLights();
                const int thumb = int(float(slider.getPositionOfValue(slider.getValue())) - 12.f);
                if (ink.isNull() || layout != body || position != offset || scale != dpi || cap != thumb || cells != next)
                {
                    const int w = crop.getWidth(), h = crop.getHeight();
                    if (ink.getWidth()!=w || ink.getHeight()!=h)
                        ink = juce::Image(juce::Image::ARGB, w, h, true, juce::SoftwareImageType());
                    else ink.clear(ink.getBounds());
                    if (ink.isNull()) { paintDirect(); return; }
                    layout = body; position = offset; scale = dpi; cap = thumb; cells = next;
                    juce::Graphics lamps(ink);
                    lamps.addTransform(juce::AffineTransform::scale(dpi).translated(
                        float(offset.x) * dpi - float(crop.getX()), float(offset.y) * dpi - float(crop.getY())));
                    slider.paintSignalLights(lamps);
                }
                g.setOpacity(1.f);
                g.drawImageTransformed(ink, juce::AffineTransform::translation(float(crop.getX()), float(crop.getY()))
                    .scaled(float(face.getWidth()) / pixels.getWidth(), float(face.getHeight()) / pixels.getHeight()));
            }
        } faderRibbon;
        void paintStripLights(juce::Graphics& g)
        {
            const auto box = deskMeterBox();
            if (cabinet.machineEditingContext)
            {
                paintPreviewDeskInstruments(g, box);
                return;
            }
            const auto well = box.reduced(1);
            if (g.clipRegionIntersects(well))
                cabinet.ladderBank.paint(g, well, state.peak, state.confirmed && state.meterAvailable);
            if (!gain.isVisible() || !g.clipRegionIntersects(gain.getBounds())) return;
            juce::Graphics::ScopedSaveState save(g);
            faderRibbon.draw(g, gain, getLocalBounds());
        }
        Card(SignalCabinet& owner, Endpoint value) : cabinet(owner), state(std::move(value))
        {
            // Cache each bounded machine, not the potentially enormous patch
            // canvas. JUCE invalidates damaged child regions for live controls.
            setCachedComponentImage(new CardImage(*this, [this]
            { const bool world = !cabinet.mixerView && getParentComponent() == &cabinet.workspace;
              return CameraAwareCardCache::Camera{world && (cabinet.isTimerRunning() || cabinet.cameraPanning), world ? cabinet.nodeScale : 1.f}; },
                [this] { cabinet.cardFinalDensityPainted(*this); }));
            setComponentID("machine-" + state.id); setWantsKeyboardFocus(true);
            if (state.kind == PatchGraph::Kind::sink)
            {
                connectOutput = std::make_unique<juce::TextButton>(juce::String::fromUTF8("接线…"));
                connectOutput->setTitle(juce::String::fromUTF8("接到 OUTPUT"));
                connectOutput->setTooltip(juce::String::fromUTF8("选择接到 OUTPUT 的机器，再应用草稿。"));
                connectOutput->setWantsKeyboardFocus(true);
                connectOutput->onClick = [this]
                {
                    if (!connectOutput->isShowing() || !connectOutput->isEnabled() || cabinet.machineEditingContext) return;
                    cabinet.select(state.id);
                    cabinet.patchPanel.openVacantStereoJack(state.id, false);
                };
                addChildComponent(*connectOutput);
            }
            handle.setWantsKeyboardFocus(true); handle.setViewportIgnoreDragFlag(true);
            handle.setMouseCursor(juce::MouseCursor::DraggingHandCursor);
            handle.setTooltip(juce::String::fromUTF8("抓住机耳自由移动；方向键移动机位，Enter 打开机器，Esc 取消。机位不会改变接线。"));
            addAndMakeVisible(handle);
            addAndMakeVisible(nameplate);
            addChildComponent(previewSettings);
            nameplate.setEditable(false, state.slot < 0, false);
            nameplate.selected = [this] { selectFace(); };
            nameplate.singleClickAvailable = [this]
            { return ((face == Face::node && state.nodeSingleClickEditor) || (cabinet.mixerView && face == Face::insert)) && state.slot >= 0 && state.confirmed
                && state.editable && !state.repairable && !state.offlineExcluded; };
            nameplate.activatedByPointer = [this](const juce::MouseEvent& event) { activateEdit(MachineOpeningPointer::from(event)); };
            nameplate.activated = [this]
            {
                if (state.slot < 0)
                {
                    beginRename();
                    return true;
                }
                // Nameplate owns click-sequence admission. Reuse the same
                // action as Open; a live editor must never toggle twice.
                if (isEnabled() && isVisible()) activateEdit();
                return true;
            };
            nameplate.popup = [this] { selectFace(); cabinet.showCardMenu(state.id, &nameplate); };
            nameplate.setTitle(juce::String::fromUTF8("通道名称"));
            nameplate.setTooltip(juce::String::fromUTF8("双击编辑通道名称；Enter确认，Esc取消，最多80字。名称不改变接线或声音。"));
            nameplate.setColour(juce::Label::textWhenEditingColourId,hifi::ink);
            nameplate.setColour(juce::Label::backgroundWhenEditingColourId,juce::Colour(0xff080a09));
            nameplate.onEditorShow = [this]
            {
                cabinet.select(state.id);
                cabinet.stopNodeCamera();
                renameId = state.id; renameOriginal = nameplate.getText();
                renameAction = state.confirmed && state.renamable ? cabinet.actions.rename : decltype(renameAction)();
                nameAccepted = true;
            };
            nameplate.edited = [this]
            {
                const auto callback = renameAction;
                nameAccepted = callback && callback(renameId,renameOriginal,nameplate.getText());
                nameplate.setText(state.editName.isEmpty() ? state.name : state.editName,juce::dontSendNotification);
            };
            // Label hides first, then calls textWasEdited for a changed
            // commit. Escape / unchanged Enter therefore clear an old refusal;
            // an invalid changed commit sets it back to false afterwards.
            nameplate.onEditorHide = [this] { nameAccepted = true; };
            nameplate.rejected = [this]
            {
                if (renameAction) if (auto* editor = nameplate.getCurrentTextEditor())
                    renameAction(renameId,renameOriginal,editor->getText());
            };
            for (auto* b : {&edit, &bypass, &mute, &solo, &audition, &sidechain, &up, &down, &erase, &more, &utilities}) { addAndMakeVisible(b); b->setWantsKeyboardFocus(true); }
            more.setButtonText(juce::String::fromUTF8("⋯"));
            more.setTooltip(juce::String::fromUTF8("此机器或通道的操作。聚焦机身后也可按 Shift+F10。"));
            more.onClick = [this] { cabinet.select(state.id); cabinet.showCardMenu(state.id, &more); };
            utilities.onClick = [this] { cabinet.toggleInsertUtilities(*this); };
            addAndMakeVisible(sendTarget); sendTarget.setWantsKeyboardFocus(true);
            sendTarget.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            sendTarget.onClick = [this] { cabinet.visitSendTarget(state.id); };
            sidechain.setButtonText("SC");
            sidechain.setClickingTogglesState(false);
            sidechain.onClick = [this]
            {
                if (!updating && state.confirmed && state.sidechainAvailable && cabinet.actions.sidechain)
                    cabinet.actions.sidechain(state.id, !state.externalSidechain);
            };
            // The published channel state drives the switch lamps.
            mute.stripButtons = audition.stripButtons = &cabinet.stripButtons;
            audition.setClickingTogglesState(false);
            mute.setClickingTogglesState(false); solo.setClickingTogglesState(true);
            bypass.setButtonText(juce::String::fromUTF8("旁通")); mute.setButtonText("M"); solo.setButtonText("S");
            addAndMakeVisible(gain); gain.setWantsKeyboardFocus(true); gain.getProperties().set("auraGainFader", true);
            gain.getProperties().set("auraSignalMeter", true);
            gain.setMeterPainter([this](juce::Graphics& g, MeteredSlider& slider)
            {
                if (!drawingStripFace) hifi::paintSignalMeter(g, slider);
            }, true);
            gain.repaintLights = [this](juce::Rectangle<int> area)
            { return refreshStripLights(getLocalArea(&gain, area)); };
            deliverGainMeter();
            gain.setRange(-60, 18, .1); gain.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 78, 24);
            gain.setTextValueSuffix(" dB"); configureGainText(gain);
            gain.setColour(juce::Slider::textBoxBackgroundColourId,juce::Colour(0xff181918));
            gain.setColour(juce::Slider::textBoxTextColourId,hifi::ink);
            gain.setColour(juce::Slider::textBoxOutlineColourId,hifi::muted.withAlpha(.45f));
            addAndMakeVisible(pan); pan.setWantsKeyboardFocus(true); pan.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            pan.setRange(-1, 1, .01); pan.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 42, 17); configurePanText(pan);
            pan.updateText();
            pan.setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff181918));
            pan.setColour(juce::Slider::textBoxTextColourId, hifi::ink);
            pan.setColour(juce::Slider::textBoxOutlineColourId, hifi::muted.withAlpha(.45f));
            addAndMakeVisible(hostMix); hostMix.setWantsKeyboardFocus(true);
            hostMix.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            hostMix.setRange(0, 100, .1); hostMix.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 64, 18);
            hostMix.setTextValueSuffix(" %"); configureControlInteraction(hostMix, 100);
            hostMix.valueFromTextFunction = [this](const juce::String& text)
            { return parseControlText(text, "%", 0, 100).value_or(hostMix.getValue()); };
            hostMix.setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff181918));
            hostMix.setColour(juce::Slider::textBoxTextColourId, hifi::ink);
            hostMix.setColour(juce::Slider::textBoxOutlineColourId, hifi::muted.withAlpha(.45f));
            hostMix.setTitle("HOST MIX");
            hostMix.setTooltip(juce::String::fromUTF8("宿主干湿比例：0% 为延迟对齐的干声，100% 为插件处理声。拖动实时调整，双击恢复100%。Ctrl+滚轮微调。旁通不改变此值；混入干声可能减弱限幅或校准效果，相位处理可能相消。"));
            gain.onValueChange = [this] { if (!updating && state.confirmed && cabinet.actions.gain) cabinet.actions.gain(state.id, float(gain.getValue())); };
            pan.onValueChange = [this] { if (!updating && state.confirmed && cabinet.actions.pan) cabinet.actions.pan(state.id, float(pan.getValue())); };
            hostMix.onValueChange = [this] { if (!updating && state.confirmed && cabinet.actions.hostMix) cabinet.actions.hostMix(state.id, float(hostMix.getValue() / 100)); };
            edit.captureOpeningPointer = true;
            edit.onClick = [this] { activateEdit(edit.pointerRelease); };
            bypass.onClick = [this]
            {
                if (!updating && state.confirmed && state.bypassAvailable && state.bypassBlockReason.isEmpty() && cabinet.actions.bypass)
                    cabinet.actions.bypass(state.id, !state.bypass);
            };
            mute.onClick = [this] { if (!updating && state.confirmed && state.muteAvailable && cabinet.actions.mute) cabinet.actions.mute(state.id, !state.mute); };
            solo.onClick = [this] { if (!updating && state.confirmed && cabinet.actions.solo) cabinet.actions.solo(state.id, solo.getToggleState()); };
            audition.onClick = [this] { if (!updating && state.confirmed && state.auditionAvailable && cabinet.actions.audition) cabinet.actions.audition(state.id, !state.audition); };
            up.setButtonText(juce::String::fromUTF8("↑")); down.setButtonText(juce::String::fromUTF8("↓")); erase.setButtonText("X");
            up.onClick = [this] { if (state.confirmed && cabinet.actions.moveInsert) cabinet.actions.moveInsert(cabinet.deskChannelId, state.id, -1); };
            down.onClick = [this] { if (state.confirmed && cabinet.actions.moveInsert) cabinet.actions.moveInsert(cabinet.deskChannelId, state.id, 1); };
            erase.onClick = [this]
            {
                if (!state.confirmed) return;
                if (face == Face::send) { if (cabinet.actions.remove) cabinet.actions.remove(state.id); }
                else if (cabinet.actions.removeInsert) cabinet.actions.removeInsert(cabinet.deskChannelId, state.id);
            };
            handle.gesture = [this](int phase, const juce::MouseEvent& e)
            {
                if (cabinet.mixerView)
                {
                    if ((phase==0 && !e.mods.isLeftButtonDown()) || (phase!=2 && e.mods.isAnyModifierKeyDown()))
                    { cabinet.cancelInsertDrag(true); return; }
                    cabinet.insertHandleGesture(state.id,phase,e.getEventRelativeTo(&cabinet.rackViewport).position);
                    return;
                }
                const auto point = e.getEventRelativeTo(&cabinet.workspace).position.toInt();
                if (phase == 0)
                {
                    if (e.mods.withOnlyMouseButtons().getRawFlags() == juce::ModifierKeys::leftButtonModifier)
                        cabinet.beginMove(state.id, point);
                }
                else if (cabinet.moving && cabinet.movingId == state.id)
                {
                    if (phase == 1 && !e.mods.isLeftButtonDown()) cabinet.cancelMove();
                    else if (phase == 1) cabinet.dragNodeChassis(e);
                    else cabinet.endMove(point);
                }
            };
            handle.key = [this](const juce::KeyPress& key)
            {
                if (cabinet.insertDrag.active && key.getKeyCode()==juce::KeyPress::escapeKey)
                { cabinet.cancelInsertDrag(true); return true; }
                return cabinet.cardKey(state.id,key);
            };
            handle.cancelled = [this]
            {
                if (cabinet.mixerView) cabinet.cancelInsertDrag();
                else if (cabinet.moving && cabinet.movingId == state.id) cabinet.cancelMove();
            };
            const auto focus = [this](juce::Component& control, juce::Component::FocusChangeType cause)
            {
                const bool channelControl = &control == &gain || &control == &pan || &control == &mute || &control == &audition;
                const bool channelStrip = face == Face::input || face == Face::strip || face == Face::output;
                // Keep fixed end controls independent of the current rack.
                // In SEND, another real strip still selects that strip's sends.
                if (cabinet.isGuidedDesk() && channelStrip && channelControl
                    && (face != Face::strip || cabinet.isGuidedEffectsRack()))
                    cabinet.viewport.stopWheelMotion();
                else cabinet.select(state.id);
                // Clicking a knob must not move it underneath the pointer.
                if (cause != juce::Component::focusChangedByMouseClick
                    && !juce::ModifierKeys::getCurrentModifiers().isAnyMouseButtonDown())
                    cabinet.revealControl(control, cause == juce::Component::focusChangedByTabKey);
            };
            for (auto* slider : {&gain, &pan, &hostMix})
            {
                slider->reveal = [focus, slider](auto cause) { focus(*slider, cause); };
                slider->navigateWheel = [this](const auto& event, const auto& wheel)
                {
                    // Browsing the cabinet must not change sound merely
                    // because the pointer crosses a fader or a knob.
                    if (cabinet.machineEditingContext || !isEnabled() || !state.confirmed
                        || juce::Component::getCurrentlyModalComponent() || event.mods.isAnyMouseButtonDown()
                        || !std::isfinite(wheel.deltaX) || !std::isfinite(wheel.deltaY)) return true;
                    if (event.mods.isCommandDown())
                    {
                        cabinet.viewport.stopWheelMotion();
                        cabinet.rackViewport.stopWheelMotion();
                        if (!cabinet.mixerView && cabinet.isTimerRunning()) cabinet.stopNodeCamera();
                        return false;
                    }
                    if (!cabinet.mixerView)
                    {
                        auto anchor = event.getEventRelativeTo(&cabinet.viewport).position;
                        // The fixed I/O controls sit outside the zoomed canvas.
                        // Anchor their wheel gesture to the nearest canvas edge.
                        if (face == Face::terminal)
                            anchor = cabinet.viewport.getLocalBounds().reduced(1).toFloat().getConstrainedPoint(anchor);
                        cabinet.wheelCameraAt(anchor, wheel);
                    }
                    else if (face == Face::input || face == Face::strip || face == Face::output)
                        cabinet.wheelCameraAt(event.getEventRelativeTo(&cabinet.viewport).position, wheel);
                    else
                        cabinet.rackViewport.mouseWheelMove(event.getEventRelativeTo(&cabinet.rackViewport), wheel);
                    return true;
                };
                slider->setSharedPaintCache(cabinet.sliderPaintCache);
            }
            for (auto* control : {&edit, &bypass, &mute, &solo, &audition, &sidechain, &more, &utilities}) control->reveal = [focus, control](auto cause) { focus(*control, cause); };
            sendTarget.reveal = [focus,this](auto cause) { focus(sendTarget,cause); };
            update(state);
        }
        juce::Rectangle<int> nodeMeterBox() const
        {
            const auto meter=juce::Rectangle<int>(49,getHeight()-55,getWidth()-118,19);
            return cabinet.mixerView?meter.withY(142).withHeight(juce::jmax(56,getHeight()-214)):meter;
        }
        juce::Rectangle<int> previewDeskExposure() const
        {
            if (!cabinet.machineEditingContext || !cabinet.mixerView
                || (face != Face::input && face != Face::strip && face != Face::output)) return {};
            // Use the owner's stable exposed band, never a transient paint clip.
            const auto exposure = cabinet.nodeVisibleContext.isEmpty() ? getLocalBounds()
                : getLocalArea(&cabinet, cabinet.nodeVisibleContext).getIntersection(getLocalBounds());
            if (face == Face::strip && cabinet.shortMixerPreview())
                return exposure.getIntersection(getLocalArea(&cabinet.viewport, cabinet.viewport.getLocalBounds()));
            return exposure;
        }
        juce::Rectangle<int> previewDeskGainBox() const
        {
            const auto exposed = previewDeskExposure();
            if (exposed.isEmpty()) return {};
            const int top = juce::jmax(100, exposed.getY() + 12, previewSettings.getBottom() + 18);
            const int bottom = juce::jmin(getHeight() - 48, exposed.getBottom() - 24);
            // A cap extends ten pixels past each end of its travel.
            if (bottom - top < 32 || getWidth() <= 22) return {};
            const juce::Rectangle<int> rail(14, top, getWidth() - 22, bottom - top);
            return exposed.contains({rail.getCentreX() - 18, top - 10, 36, rail.getHeight() + 20}) ? rail : juce::Rectangle<int>();
        }
        static constexpr int previewMeterTop = 46;
        static juce::Rectangle<int> previewLampWell(juce::Rectangle<int> meter)
        {
            if (meter.isEmpty()) return {};
            if (meter.getWidth() > meter.getHeight())
                return {0, 0, meter.getHeight() - 2, meter.getWidth() - 8};
            return meter.reduced(1).withTrimmedBottom(6);
        }
        void paintPreviewDeskInstruments(juce::Graphics& g, juce::Rectangle<int> meter)
        {
            if (meter.isEmpty()) return;
            // The read-only gain stays directly below the channel name at
            // every height. Only uncover routing when both lines will fit.
            const juce::Rectangle<int> legend(8, 58, getWidth() - 16, 25);
            if (g.clipRegionIntersects(legend.expanded(2)) && previewDeskExposure().contains(legend.expanded(0, 2)))
                paintStripLegend(g, legend.getY());
            const bool live = state.confirmed && state.meterAvailable;
            const bool horizontal = meter.getWidth() > meter.getHeight();
            if (g.clipRegionIntersects(meter))
            {
                juce::Graphics::ScopedSaveState save(g);
                g.reduceClipRegion(meter);
                g.setColour(juce::Colour(0xff0b0e0e));
                g.fillRect(meter);
                if (live && state.meterSubscale)
                {
                    auto inner = meter.reduced(1);
                    const auto pilot = horizontal ? inner.removeFromLeft(3) : inner.removeFromBottom(3);
                    hifi::screenBar(g, pilot.toFloat(), hifi::subscaleInk());
                }
                if (horizontal)
                    g.addTransform(juce::AffineTransform(0, -1, float(meter.getRight() - 1), 1, 0, float(meter.getY() + 1)));
                cabinet.ladderBank.paint(g, previewLampWell(meter), state.peak, live);
            }
            if (horizontal) return;
            const juce::Rectangle<int> unit(pan.isVisible() ? 40 : 3, meter.getBottom() + 6, 36, 14);
            if (g.clipRegionIntersects(unit.expanded(2))) hifi::label(g, "dBFS", unit, 11, hifi::muted);
            // A live peak usually damages only the narrow ladder. In that
            // case skip the scale, its text and the cap's shadow altogether.
            if (!state.confirmed || !state.gainAvailable) return;
            const auto box = previewDeskGainBox();
            if (box.isEmpty() || !g.clipRegionIntersects(box.expanded(4, 16))) return;
            const auto value = juce::jlimit(gain.getMinimum(), gain.getMaximum(), double(state.gainDb));
            const float position = box.getBottom() - box.getHeight() * float(gain.valueToProportionOfLength(value));
            // Reuse the real face and value law; the widget stays hidden and
            // inherits the locked drawer's disabled state. This paints only.
            gain.getLookAndFeel().drawLinearSlider(g, box.getX(), box.getY(), box.getWidth(), box.getHeight(),
                position, 0, 0, juce::Slider::LinearVertical, gain);
        }
        bool hasPeakScale() const
        {
            return (face == Face::input || face == Face::strip || face == Face::output)
                && !cabinet.machineEditingContext && getWidth() >= 128 && getHeight() >= 306;
        }
        juce::Rectangle<int> compactPeakUnit() const
        {
            if (cabinet.machineEditingContext || hasPeakScale() || getHeight() < 220
                || (face != Face::input && face != Face::strip && face != Face::output)) return {};
            // In line with the peak ladder, clear of the pan and gain readouts.
            return {2, getHeight() - 66, 12, 30};
        }
        juce::Rectangle<int> balanceCaption() const
        {
            if (!pan.isVisible() || cabinet.machineEditingContext) return {};
            const juce::Rectangle<int> area(39, audition.isVisible() ? 56 : 77, 32, 13);
            if ((mute.isVisible() && area.intersects(mute.getBounds().expanded(1)))
                || (audition.isVisible() && area.intersects(audition.getBounds().expanded(1)))
                || (!hasPeakScale() && compactPeakUnit().isEmpty())) return {};
            return area;
        }
        juce::Rectangle<int> deskMeterBox() const
        {
            const bool row=face==Face::insert || face==Face::patch || face==Face::send;
            if (hasPeakScale()) return {6, 107, 10, getHeight() - 170};
            if (!row && cabinet.machineEditingContext)
            {
                const auto exposed = previewDeskExposure();
                if (previewDeskGainBox().isEmpty())
                {
                    const juce::Rectangle<int> strip(8, previewMeterTop, getWidth() - 16, 7);
                    return exposed.contains(strip) ? strip : juce::Rectangle<int>{};
                }
                const int top = juce::jmax(90, exposed.getY() + 8);
                return {5, top, 7, juce::jmin(getHeight() - 41, exposed.getBottom() - 24) - top};
            }
            if (const auto unit = compactPeakUnit(); !unit.isEmpty())
                return {5, 102, 7, unit.getY() - 105};
            // Leave the mounting screw at x = width - 5 clear of the meter glass.
            return compactInsertRow() ? juce::Rectangle<int>(getWidth()-13,8,5,28)
                : row?juce::Rectangle<int>(getWidth()-11,6,5,15):juce::Rectangle<int>(5,102,7,juce::jmax(20,getHeight()-143));
        }
        // Only the ladder's changed lamps and their glow dirty the strip.
        // The isolated full-scale lamp is independent of the body level.
        static juce::Rectangle<int> ladderDamage(juce::Rectangle<int> well,
            hifi::MeterLadderCells before, hifi::MeterLadderCells after)
        {
            if (before == after) return {};
            if (before.available != after.available || before.body != after.body || !after.body)
                return well.expanded(1);
            juce::Rectangle<int> damage;
            if (before.lit != after.lit)
            {
                const float pitch = float(well.getHeight() - 5) / float(after.body);
                const auto top = [&](int i) { return juce::roundToInt(float(well.getBottom() - 3) - float(i) * pitch); };
                const int first = top(juce::jmax(before.lit, after.lit) - 1);
                const int last = top(juce::jmin(before.lit, after.lit));
                damage = {well.getX(), first, well.getWidth(), last - first + 3};
            }
            if (before.fullScale != after.fullScale || before.over != after.over)
                damage = damage.getUnion(well.withHeight(3));
            return damage.expanded(1, 3).getIntersection(well.expanded(1));
        }
        juce::Rectangle<int> signalMeterDamage() const
        {
            if (face == Face::terminal) return terminalMeterBox().expanded(3);
            // A compact insert meter sits beside the selection outline. Its
            // ink has at most a 1.5 px halo, so keep its repaint off that rim.
            const int haloMargin = compactInsertRow() ? 2 : 4;
            auto area=(face==Face::node?nodeMeterBox():deskMeterBox()).expanded(haloMargin);
            if(face==Face::node && cabinet.mixerView)area=area.getUnion({25,getHeight()-43,getWidth()-29,11});
            return area.getIntersection(getLocalBounds());
        }
        struct RowMeterInk
        {
            juce::Rectangle<int> bounds;
            bool over = false;
            bool operator==(const RowMeterInk&) const = default;
        };
        static RowMeterInk rowMeterInk(juce::Rectangle<int> well, float peak, bool available)
        {
            if (!available || !(peak > 0)) return {};
            const auto amount = juce::jlimit(0.f, 1.f, (juce::Decibels::gainToDecibels(peak, -60.f) + 60.f) / 60.f);
            const auto ink = well.withTrimmedTop(int(well.getHeight() * (1 - amount))).reduced(1);
            return ink.isEmpty() ? RowMeterInk{} : RowMeterInk{ink, peak > 1.f};
        }
        RowMeterInk nodeMeterInk(float peak, bool available) const
        {
            if (!available || !(peak > 0)) return {};
            const auto box = nodeMeterBox();
            const auto amount = juce::jlimit(0.f, 1.f, (juce::Decibels::gainToDecibels(peak, -60.f) + 60.f) / 60.f);
            const auto ink = cabinet.mixerView ? box.withTrimmedTop(int(box.getHeight() * (1.f - amount))).reduced(2)
                : box.withWidth(int(box.getWidth() * amount)).reduced(2);
            return ink.isEmpty() ? RowMeterInk{} : RowMeterInk{ink, peak > 1.f};
        }
        RowMeterInk terminalMeterInk(float peak, bool available) const
        {
            if (!available || !(peak > 0.f)) return {};
            const auto well = terminalMeterBox().reduced(2);
            const auto fraction = juce::jlimit(0.f, 1.f, (juce::Decibels::gainToDecibels(peak, -60.f) + 60.f) / 60.f);
            const auto ink = well.withWidth(int(well.getWidth() * fraction));
            return ink.isEmpty() ? RowMeterInk{} : RowMeterInk{ink, peak > 1.f};
        }
        static juce::String nodeMeterText(float peak, bool available)
        {
            return !available ? juce::String::fromUTF8("—") : peak <= 0 ? juce::String::fromUTF8("−∞ dBFS")
                : juce::String(juce::Decibels::gainToDecibels(peak), 1) + " dBFS";
        }
        bool usesRackMeterOverlay() const
        {
            return face == Face::insert && compactInsertRow()
                && getParentComponent() == &cabinet.rackBoard;
        }
        void paintRowMeter(juce::Graphics& g, juce::Rectangle<int> box) const
        {
            if (compactInsertRow())
            {
                hifi::meterLadder(g, box.reduced(1), state.peak, state.confirmed && state.meterAvailable);
                return;
            }
            const auto ink = rowMeterInk(box, state.peak, state.confirmed && state.meterAvailable);
            hifi::screenBar(g, ink.bounds.toFloat(), ink.over ? juce::Colour(0xffd97e62) : hifi::copper);
        }
        // Fast delivery and the subsequent control acknowledgement can refer to
        // the same block. Never restart the slider's clock on that second pass.
        uint64_t gainMeterRevision = 0;
        void deliverGainMeter()
        {
            if (!state.confirmed || !state.meterAvailable) { gain.setSignalPeak(0, false); return; }
            if (state.meterRevision && gainMeterRevision >= state.meterRevision) return;
            gainMeterRevision = state.meterRevision;
            gain.setSignalPeak(state.peak, true, state.meterSubscale);
        }
        bool updateSignalMeter(float peak, bool available, uint64_t revision, bool subscale = false)
        {
            bool changed = state.peak != peak || state.meterAvailable != available;
            juce::Rectangle<int> ladder;
            const bool previewPilotChanged = cabinet.machineEditingContext
                && state.meterSubscale != (state.confirmed && available && subscale);
            if ((changed || previewPilotChanged) && (face == Face::input || face == Face::strip || face == Face::output))
            {
                const auto housing = deskMeterBox();
                const bool horizontal = cabinet.machineEditingContext && housing.getWidth() > housing.getHeight();
                const auto well = cabinet.machineEditingContext ? previewLampWell(housing) : housing.reduced(1);
                const auto before = hifi::meterLadderCells(well, state.peak, state.confirmed && state.meterAvailable);
                const auto after = hifi::meterLadderCells(well, peak, state.confirmed && available);
                if (previewPilotChanged || (horizontal && before != after)) ladder = housing;
                else if (!horizontal) ladder = ladderDamage(well, before, after);
                changed = !ladder.isEmpty();
            }
            else if (changed && (face == Face::insert || face == Face::patch || face == Face::send))
            {
                const auto well = deskMeterBox();
                changed = compactInsertRow()
                    ? hifi::meterLadderCells(well.reduced(1), state.peak, state.confirmed && state.meterAvailable)
                        != hifi::meterLadderCells(well.reduced(1), peak, state.confirmed && available)
                    : rowMeterInk(well, state.peak, state.confirmed && state.meterAvailable)
                        != rowMeterInk(well, peak, state.confirmed && available);
            }
            else if (changed && (face == Face::node || face == Face::terminal))
            {
                const bool previousAvailable = state.confirmed && state.meterAvailable;
                const bool nextAvailable = state.confirmed && available;
                const bool inkChanged = face == Face::terminal
                    ? terminalMeterInk(state.peak, previousAvailable) != terminalMeterInk(peak, nextAvailable)
                    : nodeMeterInk(state.peak, previousAvailable) != nodeMeterInk(peak, nextAvailable);
                changed = inkChanged
                    || nodeMeterText(state.peak, previousAvailable) != nodeMeterText(peak, nextAvailable);
            }
            state.peak=peak;state.meterAvailable=available;state.meterRevision=revision;
            state.meterSubscale = state.confirmed && available && subscale;
            if (face == Face::strip) cabinet.refreshBankSignal(*this);
            deliverGainMeter();
            if (changed)
            {
                const auto damage = ladder.isEmpty() ? signalMeterDamage() : ladder;
                if (!ladder.isEmpty() && refreshStripLights(damage)) return true;
                if (usesRackMeterOverlay())
                    cabinet.rackBoard.repaint(damage.translated(getX(), getY()));
                else
                    repaint(damage);
            }
            return changed;
        }
        bool switchesMatch(const Endpoint& value) const
        {
            return mute.getToggleState()==value.mute && solo.getToggleState()==value.solo && bypass.getToggleState()==value.bypass
                && audition.getToggleState()==value.audition && sidechain.getToggleState()==value.externalSidechain;
        }
        bool controlsMatch(const Endpoint& value) const
        {
            const auto matches=[](const juce::Slider& slider,double target)
            {return slider.getValue()==slider.getNormalisableRange().snapToLegalValue(target);};
            // Reconcile a rejected optimistic edit even when its acknowledged
            // Endpoint is unchanged. Original update owns drag/text guards.
            return matches(gain,value.gainDb) && matches(pan,value.pan)
                && matches(hostMix,double(value.hostMix)*100) && switchesMatch(value);
        }
        void syncSliderValues()
        {
            const juce::ScopedValueSetter<bool> guard(updating, true);
            const auto sync = [](FocusSlider& slider, double value)
            {
                if (slider.getValue() == slider.getNormalisableRange().snapToLegalValue(value)) return false;
                if (slider.hasActivePrimaryDrag() || slider.isMouseButtonDown() || isControlTextBeingEdited(slider)) return true;
                slider.setValue(value, juce::dontSendNotification);
                return false;
            };
            const bool gainDeferred = sync(gain, state.gainDb);
            const bool panDeferred = sync(pan, state.pan);
            const bool mixDeferred = sync(hostMix, double(state.hostMix) * 100);
            sliderSyncDeferred = gainDeferred || panDeferred || mixDeferred;
            cabinet.hasDeferredSliderSync |= sliderSyncDeferred;
        }
        bool updateStripValues(const Endpoint& value)
        {
            // A channel node, like a desk strip, shows gain and pan in the
            // controls themselves. Folded effects and editor previews do not.
            const bool nodeChannel = face == Face::node && !cabinet.mixerView && state.confirmed
                && state.kind == PatchGraph::Kind::mixer && state.lane >= 0 && state.slot < 0
                && gain.isVisible() && !utilities.isVisible() && !state.hostMixAvailable;
            if (cabinet.machineEditingContext
                || (!nodeChannel && face != Face::input && face != Face::strip && face != Face::output))
                return false;

            auto previous = state;
            previous.gainDb = value.gainDb;
            previous.pan = value.pan;
            previous.hostMix = value.hostMix;
            if (!previous.sameControls(value) || !switchesMatch(value))
                return false;

            juce::ScopedValueSetter<bool> guard(updating, true);
            state.gainDb = value.gainDb;
            state.pan = value.pan;
            state.hostMix = value.hostMix;
            syncSliderValues();
            updateSignalMeter(value.peak, value.confirmed && value.meterAvailable, value.meterRevision, value.meterSubscale);
            return true;
        }
        void refreshBypassAvailability()
        {
            bypass.setEnabled(state.confirmed && state.bypassAvailable && state.bypassBlockReason.isEmpty());
            bypass.setTooltip(state.bypassBlockReason.isNotEmpty() ? state.bypassBlockReason
                : juce::String::fromUTF8(state.bypass ? "点击恢复此效果。" : "点击暂时跳过此效果，保持延迟对齐。"));
        }
        bool updateActionState(const Endpoint& value)
        {
            const bool editorChanged = state.editorOpen != value.editorOpen;
            const bool lockChanged = state.bypassBlockReason != value.bypassBlockReason;
            if (!editorChanged && !lockChanged) return false;
            auto previous = state;
            previous.editorOpen = value.editorOpen;
            previous.bypassBlockReason = value.bypassBlockReason;
            if (!previous.sameControls(value) || !controlsMatch(value)) return false;

            if (editorChanged)
            {
                // The preview follows the confirmed owner. Keep the observed
                // flag current too, for the finder and after the drawer closes.
                state.editorOpen = value.editorOpen;
                refreshEditorAction();
                edit.repaint();
            }
            if (lockChanged)
            {
                state.bypassBlockReason = value.bypassBlockReason;
                refreshBypassAvailability();
            }
            updateSignalMeter(value.peak, value.confirmed && value.meterAvailable, value.meterRevision, value.meterSubscale);
            return true;
        }
        void refreshEditorAction()
        {
            const bool browsing = cabinet.machineEditingContext && cabinet.editingMachineId.isNotEmpty();
            const bool current = browsing && cabinet.editingMachineId == state.id;
            const bool opened = browsing ? current : state.editorOpen;
            const bool inlineOpen = inlineEditor();
            edit.previewNavigation = browsing && state.confirmed && state.slot >= 0
                && state.kind == PatchGraph::Kind::processor && state.editable && !state.repairable && !state.offlineExcluded;
            const auto action = juce::String::fromUTF8(state.repairable ? (state.offlineExcluded ? "离线设置…" : "修复 / 停用…")
                : opened ? "收起机器" : "打开机器");
            edit.screenGlyph = inlineOpen || edit.previewNavigation; edit.screenActive = opened;
            const bool tune = face == Face::node && !cabinet.machineEditingContext
                && state.kind == PatchGraph::Kind::processor && !state.repairable;
            edit.selectedInsert = edit.previewNavigation && current && face == Face::insert;
            edit.setButtonText(edit.selectedInsert ? juce::String::fromUTF8("调节中")
                : (tune || inlineOpen || edit.previewNavigation)
                    ? juce::String::fromUTF8(opened ? "收起" : "调节") : action);
            edit.setTitle(action);
            edit.setMouseCursor(inlineOpen ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            const auto latency = state.confirmed && !state.offlineExcluded && state.reportedLatency.isNotEmpty()
                ? juce::String::fromUTF8("准备时报告延迟 ") + state.reportedLatency : juce::String();
            const auto latencyHint = latency.isEmpty() ? juce::String() : "\n" + latency + juce::String::fromUTF8("。");
            if (!state.repairable) edit.setTooltip(inlineOpen ? action+juce::String::fromUTF8("：")+state.name+latencyHint : latency);
            const auto nameHint = browsing && state.slot >= 0 && state.editable && !state.repairable
                ? juce::String::fromUTF8(current ? "单击收起当前机器，返回完整机柜；调音保留。" : "单击切换到这台机器；调音保留。")
                : cabinet.isGuidedEffectsRack() && cabinet.canDragInsert(*this)
                    ? juce::String::fromUTF8("单击名称打开效果。上下拖动名称或左侧手柄可排序，按 Esc 取消。")
                : juce::String::fromUTF8(state.slot >= 0
                    ? state.repairable ? "双击查看修复选项；F2 或右键菜单重命名。"
                        : state.editable ? (nameplate.singleClickAvailable && nameplate.singleClickAvailable()
                            ? "单击打开机器；F2 或右键菜单重命名。" : "双击打开机器；F2 或右键菜单重命名。") : "F2 或右键菜单重命名。"
                    : face == Face::strip ? "单击查看插入效果与发送；左右方向键切换通道，双击重命名。" : "双击重命名；Enter 确认，Esc 取消。");
            mixerRouteCaption.clear();
            mixerRouteSource.clear();
            mixerRouteDestination.clear();
            if (face == Face::strip)
                if (const auto* projected = cabinet.projection.strip(state.id))
                {
                    if (!cabinet.connectionsKnown)
                        mixerRouteCaption = juce::String::fromUTF8("声路未确认");
                    else
                    {
                        mixerRouteSource = cabinet.stripInputCaption(*projected);
                        mixerRouteDestination = cabinet.stripDestinationCaption(*projected);
                        mixerRouteCaption = mixerRouteSource.isEmpty() ? mixerRouteDestination
                            : mixerRouteSource + " " + mixerRouteDestination;
                    }
                }
            const auto routeHint = mixerRouteCaption.isNotEmpty() ? "\n" + mixerRouteCaption : juce::String();
            const bool adjustment = !cabinet.machineEditingContext && compactNameOpens() && state.editable
                && !state.repairable && !state.offlineExcluded && bool(cabinet.actions.edit);
            nameplate.setAdjustmentKey(adjustment);
            const auto title = adjustment ? juce::String::fromUTF8("调节 ") + state.name
                : juce::String::fromUTF8(state.slot >= 0 ? "机器名称" : "通道名称");
            if (nameplate.getTitle() != title) nameplate.setTitle(title);
            nameplate.setTooltip(nameHint + latencyHint + routeHint);
            nameplate.setDescription(mixerRouteCaption.isNotEmpty() ? mixerRouteCaption : latency);
        }
        void update(const Endpoint& value)
        {
            const bool newMeter = state.meterRevision != value.meterRevision || state.peak != value.peak
                || state.meterSubscale != value.meterSubscale
                || state.confirmed != value.confirmed || state.meterAvailable != value.meterAvailable;
            updating = true; state = value;
            if (face == Face::strip) cabinet.refreshBankSignal(*this);
            if (newMeter || !state.confirmed || !state.meterAvailable)
                deliverGainMeter();
            edit.setTooltip(state.repairable ? juce::String::fromUTF8("关联原插件，或明确停用离线机器以继续使用其余机柜。停用保留参数和接线，按零插件延迟直通并保留机器输出增益。") : juce::String());
            const auto prefix = state.controlPrefix.isEmpty() ? "machine-" + state.id : state.controlPrefix;
            nameplate.setComponentID(prefix + "-name");
            refreshEditorAction();
            nameplate.setVisible(state.renamable);
            // Selecting a channel remains available when its name is read-only.
            nameplate.setEnabled(state.confirmed);
            nameplate.setEditable(false, state.slot < 0 && state.renamable && bool(cabinet.actions.rename), false);
            if (!nameplate.isBeingEdited()) nameplate.setText(state.editName.isEmpty() ? state.name : state.editName,juce::dontSendNotification);
            if (lamp.getParentComponent() != this) { addAndMakeVisible(lamp); lamp.addMouseListener(this, false); }
            lamp.setComponentID(prefix + "-route"); lamp.setText(state.status, juce::dontSendNotification);
            lamp.setTooltip(!state.draft && state.muteAvailable && state.slot < 0
                ? state.detail + juce::String::fromUTF8("\n电平显示最近处理块的数字峰值，不代表实际声压。") : state.detail);
            lamp.setColour(juce::Label::textColourId, state.statusTone == 2 ? juce::Colour(0xffd97e62)
                : state.statusTone == 1 ? hifi::copper : state.statusTone == 3 ? hifi::muted : hifi::ink);
            gain.setComponentID(prefix + "-gain"); pan.setComponentID(prefix + "-pan");
            hostMix.setComponentID(prefix + "-host-mix");
            mute.setComponentID(prefix + "-mute"); solo.setComponentID(prefix + "-solo");
            audition.setComponentID(prefix + "-audition");
            audition.setTooltip(juce::String::fromUTF8("单独监听此通道及它原有的上下游接线；主音量、静音和输出保护保留。再次点击返回混音。临时独听不保存；不是独立耳机预听输出。"));
            audition.setToggleState(state.audition, juce::dontSendNotification);
            audition.setTitle(juce::String::fromUTF8(state.audition ? "返回混音" : "通道独听"));
            edit.setComponentID(prefix + "-edit"); bypass.setComponentID(prefix + "-bypass");
            more.setComponentID(prefix + "-more");
            more.setTitle(state.name + juce::String::fromUTF8(" · 操作"));
            utilities.setComponentID(prefix + "-utilities");
            sendTarget.setComponentID(prefix + "-send-target");
            sendTarget.setButtonText(state.name);
            sendTarget.setTitle(juce::String::fromUTF8("查看发送目标"));
            sendTarget.setTooltip(juce::String::fromUTF8("打开目标通道的插入效果；不改变电平或接线。"));
            pan.setVisible(state.panAvailable);
            mute.setVisible(state.muteAvailable); solo.setVisible(state.solo && state.soloAvailable && face == Face::node);
            solo.setButtonText(juce::String::fromUTF8("清除原独听"));
            solo.setTooltip(juce::String::fromUTF8("原会话保留的混音器独听状态；点击清除。自由配线不提供标准独听或 PFL。"));
            mute.setTooltip(juce::String::fromUTF8(state.kind == PatchGraph::Kind::sink
                ? (state.mute ? "恢复最终输出，也恢复原声对照的输出。" : "静音最终输出，原声对照也一起静音。")
                : (state.mute ? "恢复这条通道的输出，电平由推子决定。" : "静音这条通道的输出。")));
            up.setVisible(false); down.setVisible(false); erase.setVisible(false);
            bypass.setVisible(state.bypassAvailable); edit.setVisible(state.editable || state.repairable);
            for (auto* c : std::initializer_list<juce::Component*>{&gain, &pan, &hostMix, &mute, &solo, &edit, &up, &down, &erase, &more, &utilities}) c->setEnabled(state.confirmed);
            refreshBypassAvailability();
            audition.setEnabled(state.confirmed && state.auditionAvailable);
            sidechain.setComponentID(prefix + "-sidechain");
            sidechain.setEnabled(state.confirmed && state.sidechainAvailable && bool(cabinet.actions.sidechain));
            sidechain.setToggleState(state.externalSidechain, juce::dontSendNotification);
            sidechain.setTooltip(juce::String::fromUTF8("SC：外部侧链输入开关。支持带单声道／立体声检测端的 VST3／CLAP；检测信号接底部 SC，主声音接 IN。单声道检测端接收 (L+R)/2，两侧相位相反时会抵消。插件内还需选择外部输入；关闭前先拔除 SC 电线。仅在停止后的声音编辑中修改。"));
            handle.setEnabled(state.confirmed);
            const bool quiet = state.kind == PatchGraph::Kind::sink && state.quietMaster;
            setMasterReset(gain, quiet);
            gain.setTooltip(juce::String::fromUTF8(state.kind == PatchGraph::Kind::source ? "处理声入口增益；原声对照保留未改输入。" : state.kind == PatchGraph::Kind::sink ? "最终输出增益；位于机器和原声对照汇合之后。" : "这台机器输出的真实增益；分出的每根线都使用此输出。")
                + juce::String::fromUTF8(quiet ? " 双击回到 −30 dB，Ctrl+滚轮微调。" : " 双击回到 0 dB，Ctrl+滚轮微调。"));
            pan.setTooltip(juce::String::fromUTF8("左右平衡：C归中，L25/R25表示偏左/右25%；不是角度。拖动实时调整，双击旋钮归中；数值框支持 L25 / R25 / CENTER 或 -1至1，无效输入保留当前值。Ctrl+滚轮微调。"));
            syncSliderValues();
            mute.setToggleState(state.mute, juce::dontSendNotification); solo.setToggleState(state.solo, juce::dontSendNotification);
            bypass.setToggleState(state.bypass, juce::dontSendNotification); updating = false; resized(); repaint();
        }
        juce::MouseCursor getMouseCursor() override
        {
            if (getParentComponent() == &cabinet.rackBoard && cabinet.canDragRackBackground())
                return juce::MouseCursor::DraggingHandCursor;
            return juce::Component::getMouseCursor();
        }
        bool acceptsChassisMove(const juce::MouseEvent& event) const
        {
            return face == Face::node && state.confirmed && isEnabled() && isVisible()
                && !cabinet.mixerView && !cabinet.machineEditingContext && !cabinet.cameraPanning
                && event.originalComponent == this && !event.mods.isAnyModifierKeyDown()
                && event.mods.withOnlyMouseButtons().getRawFlags() == juce::ModifierKeys::leftButtonModifier;
        }
        void cancelChassisMove()
        {
            ++chassisMoveGesture;
            const bool ownsMove = chassisMoveStarted && cabinet.moving && cabinet.movingId == state.id;
            chassisMoveArmed = chassisMoveStarted = false;
            stripClickPending = false;
            overviewClickPending = false;
            setMouseCursor(juce::MouseCursor::NormalCursor);
            if (ownsMove) { cabinet.cancelMove(); cabinet.layoutCards(); }
        }
        bool isPinnedRackInput() const noexcept { return face == Face::input && cabinet.isGuidedDesk(); }
        const DeskProjection::Strip* rackKeyTarget() const
        {
            if (!cabinet.isGuidedEffectsRack() || cabinet.projection.strips.empty() || !cabinet.connectionsKnown
                || !cabinet.isInsertChannel(*this) || state.statusTone != 0 || state.solo
                || (state.status.isNotEmpty() && state.status != juce::String::fromUTF8("正常"))) return nullptr;
            return cabinet.projection.strip(state.id);
        }
        void layoutRackKey()
        {
            const auto* strip = rackKeyTarget();
            if (!strip)
            {
                if (rackKey) rackKey->setVisible(false);
                return;
            }
            if (!rackKey)
            {
                rackKey = std::make_unique<RackKey>(*this);
                rackKey->setComponentID("rack-for-" + state.id);
                rackKey->setMouseCursor(juce::MouseCursor::PointingHandCursor);
                rackKey->setWantsKeyboardFocus(true);
                rackKey->onClick = [this]
                {
                    if (!rackKey->isShowing() || !rackKey->isEnabled() || !rackKeyTarget()
                        || cabinet.insertDrag.active || cabinet.card(state.id) != this) return;
                    const juce::Component::SafePointer<RackKey> key(rackKey.get());
                    if (cabinet.revealChannelInsertRack(state.id) && key && key->isShowing() && key->isEnabled())
                        key->grabKeyboardFocus();
                };
                addChildComponent(*rackKey);
            }
            const auto owner = deskFaceName();
            const auto count = juce::String(int(strip->inserts.size()));
            const auto text = strip->complex ? juce::String::fromUTF8("效果架")
                : strip->inserts.empty() ? juce::String::fromUTF8("空效果架") : juce::String::fromUTF8("效果架 · ") + count;
            rackKey->setButtonText(text);
            rackKey->setTitle(owner + " · " + text);
            rackKey->setTooltip(juce::String::fromUTF8("查看效果架 · ") + owner
                + (state.detail.isNotEmpty() ? "\n" + state.detail : juce::String()));
            rackKey->setToggleState(cabinet.deskChannelId == state.id, juce::dontSendNotification);
            rackKey->setBounds(4, getHeight() - 29, getWidth() - 8, 25);
            rackKey->setVisible(true);
        }
        void selectFace()
        {
            // The fixed input is a level control in the guided rack. Its
            // face must not replace the effect list with an input-only page.
            if (!isPinnedRackInput())
                cabinet.select(state.id);
            grabKeyboardFocus();
        }
        void mouseDown(const juce::MouseEvent& event) override
        {
            cancelChassisMove();
            if (face == Face::strip && event.originalComponent == this && !event.mods.isPopupMenu())
            {
                // The cabinet's recursive listener owns panning on bare strip
                // metal. Keep the current effects visible until a click wins.
                stripClickPending = event.mods.withOnlyMouseButtons().getRawFlags() == juce::ModifierKeys::leftButtonModifier;
                return;
            }
            selectFace();
            if (event.mods.isPopupMenu()) { cabinet.showCardMenu(state.id, this); return; }
            // Child controls and actual patch jacks keep their own gestures.
            // Merely selecting hardware must not start a structural edit.
            if (acceptsChassisMove(event) && !cabinet.moving && event.getNumberOfClicks() == 1
                && getLocalBounds().toFloat().contains(event.position)
                && !nodeMeterBox().expanded(3).toFloat().contains(event.position)
                && !cabinet.patchPanel.hasSocketAt(cabinet.patchPanel.getLocalPoint(this,event.position)))
            {
                if (cabinet.tinyNodeOverview()) { overviewClickPending = true; return; }
                cabinet.stopNodeCamera(false);
                chassisMoveOrigin = event.getEventRelativeTo(&cabinet.workspace).position.toInt();
                chassisMoveArmed = true;
            }
        }
        void mouseDrag(const juce::MouseEvent& event) override
        {
            if (!chassisMoveArmed) return;
            if (!acceptsChassisMove(event) || (chassisMoveStarted && (!cabinet.moving || cabinet.movingId != state.id)))
            { cancelChassisMove(); return; }
            if (!chassisMoveStarted)
            {
                if (!event.mouseWasDraggedSinceMouseDown()) return;
                const auto origin = chassisMoveOrigin;
                cabinet.beginMove(state.id,origin);
                chassisMoveArmed = chassisMoveStarted = cabinet.moving && cabinet.movingId == state.id;
                if (!chassisMoveStarted) return;
                setMouseCursor(juce::MouseCursor::DraggingHandCursor);
            }
            cabinet.dragNodeChassis(event);
        }
        void mouseUp(const juce::MouseEvent& event) override
        {
            if (std::exchange(overviewClickPending, false))
            {
                if (cabinet.tinyNodeOverview() && acceptsChassisMove(event) && !event.mouseWasDraggedSinceMouseDown()
                    && getLocalBounds().toFloat().contains(event.position))
                    cabinet.revealNode(state.id, NodeFraming::centre);
                return;
            }
            if (stripClickPending)
            {
                stripClickPending = false;
                if (face == Face::strip && isEnabled() && isVisible() && event.originalComponent == this
                    && !event.mouseWasDraggedSinceMouseDown() && getLocalBounds().toFloat().contains(event.position))
                { cabinet.select(state.id); grabKeyboardFocus(); }
                return;
            }
            if (!chassisMoveArmed) return;
            if (!chassisMoveStarted)
            {
                const bool click = acceptsChassisMove(event) && !event.mouseWasDraggedSinceMouseDown()
                    && getLocalBounds().toFloat().contains(event.position);
                cancelChassisMove();
                if (click) cabinet.raiseNodeChassis(*this);
                return;
            }
            if (!acceptsChassisMove(event) || !cabinet.moving || cabinet.movingId != state.id)
            { cancelChassisMove(); return; }
            const auto point = event.getEventRelativeTo(&cabinet.workspace).position.toInt();
            chassisMoveArmed = chassisMoveStarted = false;
            setMouseCursor(juce::MouseCursor::NormalCursor);
            cabinet.endMove(point);
        }
        void enablementChanged() override { if (!isEnabled()) cancelChassisMove(); }
        void visibilityChanged() override { if (!isVisible()) cancelChassisMove(); }
        bool canRestoreChassisFocus() const
        {
            auto* focused = juce::Component::getCurrentlyFocusedComponent();
            auto* peer = getPeer();
            return chassisMoveArmed && face == Face::node && state.confirmed && isEnabled() && isShowing()
                && !cabinet.mixerView && !cabinet.machineEditingContext
                && !isCurrentlyBlockedByAnotherModalComponent() && peer && peer->isFocused()
                && focused && focused != this && focused->isParentOf(this) && focused->getPeer() == peer;
        }
        void focusGained(FocusChangeType cause) override
        {
            if (cause == focusChangedByTabKey && cabinet.mixerView)
                cabinet.revealControl(*this);
        }
        void focusLost(FocusChangeType) override
        {
            if (nameplate.ownsRackGesture()) nameplate.cancelPress();
            if (!canRestoreChassisFocus()) { cancelChassisMove(); return; }
            // Windows may deliver the accepted press before restoring the peer's
            // ancestor focus. Finish JUCE's loss (including accessibility) first.
            // The armed stream, not global button state, owns this exact gesture.
            const auto gesture = chassisMoveGesture;
            juce::Component::SafePointer<Card> safe(this);
            juce::MessageManager::callAsync([safe, gesture]
            {
                if (!safe || safe->chassisMoveGesture != gesture || !safe->chassisMoveArmed) return;
                if (safe->hasKeyboardFocus(false)) return;
                if (safe->canRestoreChassisFocus()) safe->grabKeyboardFocus();
                else safe->cancelChassisMove();
            });
        }
        bool activateEdit(std::optional<MachineOpeningPointer> opening = {})
        {
            if (face == Face::terminal || isPinnedRackInput())
            {
                if (!state.confirmed || !isVisible() || !isEnabled()) return false;
                if (!isPinnedRackInput()) cabinet.select(state.id);
                if (gain.isShowing() && gain.isEnabled() && !gain.getBounds().isEmpty())
                    gain.grabKeyboardFocus();
                return true;
            }
            const auto callback = state.repairable ? cabinet.actions.repair : state.editable ? cabinet.actions.edit : std::function<void(const juce::String&)>();
            // A real editor opens above this same cabinet. Preserve its camera
            // before the drawer owner captures scroll state; focusing first
            // would irreversibly replace overview with a near view.
            const bool opensEditor = state.confirmed && !state.repairable && state.editable && bool(callback);
            const bool focused = !opensEditor && cabinet.isNodeOverview();
            if (focused) cabinet.revealControl(*this, false);
            if (!state.confirmed) return false;
            if (!callback) return focused;
            const auto id = state.id; cabinet.select(id);
            if (!opensEditor) cabinet.stopNodeCamera();
            const juce::Component::SafePointer<SignalCabinet> owner(&cabinet);
            const auto previous = cabinet.pointerOpening;
            const juce::ScopeGuard restorePointer {[owner,previous] { if (owner) owner->pointerOpening=previous; }};
            cabinet.pointerOpening = opensEditor ? opening : std::nullopt;
            callback(id); return true;
        }
        void mouseDoubleClick(const juce::MouseEvent& event) override
        {
            if (!event.mods.isLeftButtonDown() || event.mods.isPopupMenu() || event.mods.isMiddleButtonDown()) return;
            activateEdit(MachineOpeningPointer::from(event));
        }
        bool beginRename()
        {
            if (!state.confirmed || !state.renamable || !cabinet.actions.rename || cabinet.moving || cabinet.cameraPanning || !isEnabled() || !isVisible()
                || !nameplate.isVisible() || !nameplate.isEnabled()) return false;
            if (nameplate.isBeingEdited()) return true;
            cabinet.select(state.id);
            cabinet.stopNodeCamera();
            if (face == Face::node && !cabinet.mixerView && !cabinet.machineEditingContext)
            {
                auto& viewport = cabinet.viewport;
                const auto plate = viewport.getLocalArea(&nameplate, nameplate.getLocalBounds());
                if (cabinet.nodeScale < SignalCabinet::overviewNameScale || !viewport.getLocalBounds().contains(plate))
                {
                    const auto anchor = cabinet.workspace.getLocalPoint(&nameplate, nameplate.getLocalBounds().getCentre().toFloat());
                    const auto fit = std::min(float(viewport.getWidth() - 12) / juce::jmax(1, nameplate.getWidth()),
                        float(viewport.getHeight() - 12) / juce::jmax(1, nameplate.getHeight()));
                    const auto scale = juce::jlimit(.01f, juce::jmax(1.f, cabinet.nodeScale), fit);
                    cabinet.nodeOverview = cabinet.firstViewEligible = cabinet.firstViewPending = false;
                    cabinet.requestNodeCamera(scale, anchor, cabinet.cameraCentre(), false);
                }
            }
            nameplate.showEditor();
            return nameplate.isBeingEdited();
        }
        bool keyPressed(const juce::KeyPress& key) override
        {
            // Parameter controls may leave a key unhandled. Only the hardware
            // face itself owns structure shortcuts; the ear delegates explicitly.
            return hasKeyboardFocus(false) && cabinet.cardKey(state.id, key);
        }
        bool shortTerminal() const noexcept { return !contextTerminalCompact && getHeight() < 352; }
        int shortJackY() const noexcept { return getHeight() - juce::jmax(36, getHeight() / 4); }
        juce::Point<float> socket(bool output, int channel, int port) const
        {
            juce::ignoreUnused(channel);
            if (face == Face::terminal)
                return {state.kind == PatchGraph::Kind::source ? float(getWidth() - 16) : 16.f,
                    (contextTerminalCompact ? juce::jmax(14.f, juce::jmin(float(getHeight() - 34), float(getHeight()) * .5f))
                        : shortTerminal() ? float(shortJackY())
                        : float(juce::jmin(getHeight() - 80, juce::jmax(208, getHeight() / 2)))) + float(port) * 29.f};
            if (output) return {float(getWidth() - 34), float(getHeight() - 18)};
            if (state.inputPorts > 1) return {34.f + float(port) * 29.f, float(getHeight() - 18)};
            return {34.f, float(getHeight() - 18)};
        }
        bool adjustedUtilities() const
        { return state.adjustedUtilities(); }
        bool inlineEditor() const
        { return face == Face::insert && state.editable && !state.repairable && !state.offlineExcluded; }
        bool expandedInsert() const
        { return face != Face::insert || utilitiesOpen || state.repairable || state.offlineExcluded; }
        bool nodeUtilitiesEligible() const
        {
            // Channel/listening controls and status-bearing machines retain
            // their original face; only healthy editor-backed effects fold.
            return !cabinet.mixerView && face == Face::node && state.kind == PatchGraph::Kind::processor && state.slot >= 0
                && state.confirmed && state.editable && !state.repairable && !state.offlineExcluded && state.status.isEmpty()
                && !state.panAvailable && !state.muteAvailable && !state.soloAvailable && !state.auditionAvailable
                && (state.gainAvailable || state.hostMixAvailable || state.sidechainAvailable || state.externalSidechain);
        }
        bool nodeUtilitiesCollapsed() const { return nodeUtilitiesEligible() && !utilitiesOpen; }
        bool nodeEffectSwitch() const
        {
            return face == Face::node && state.kind == PatchGraph::Kind::processor && state.bypassAvailable;
        }
        // Leave the name screen and the mounting ears unobstructed. Keep the
        // switch in the action row, including when the sidechain is exposed.
        juce::Rectangle<int> nodeSwitchBox() const
        {
            return {getWidth() - 94, nodeUtilitiesCollapsed() ? 52 : 44, 56, nodeUtilitiesCollapsed() ? 34 : 26};
        }
        juce::Rectangle<int> nodePrimaryEditBox() const
        {
            if (nodeEffectSwitch())
            {
                const auto key = nodeSwitchBox();
                const int right = key.getX() - 6 - (sidechain.isVisible() ? 44 : 0);
                return {32, key.getY(), right - 32, key.getHeight()};
            }
            return nodeUtilitiesCollapsed() ? juce::Rectangle<int>(36,52,getWidth()-76,34)
                : juce::Rectangle<int>(42,44,juce::jmin(142,getWidth()-(sidechain.isVisible()?124:80)),26);
        }
        juce::Rectangle<int> nodeUtilitiesButtonBox() const
        { return nodeUtilitiesCollapsed() ? nodeUtilitySummaryBox()
                                         : juce::Rectangle<int>(36,72,getWidth()-72,22); }
        juce::Rectangle<int> nodeUtilitySummaryBox() const { return {32,104,getWidth()-64,40}; }
        juce::String nodeUtilitySummaryLine(int row) const
        {
            if (row == 0)
            {
                auto text = state.hostMixAvailable ? juce::String::fromUTF8("干湿 ") + juce::String(state.hostMix*100,1) + " %" : juce::String();
                if (state.sidechainAvailable || state.externalSidechain)
                    text += (text.isNotEmpty() ? juce::String::fromUTF8(" · ") : juce::String())
                        + juce::String::fromUTF8(state.externalSidechain ? "侧链 开" : "侧链 关");
                return text;
            }
            return row == 1 && state.gainAvailable ? juce::String::fromUTF8("输出 ") + juce::String(state.gainDb,1) + " dB" : juce::String();
        }
        bool canToggleUtilities() const
        { return nodeUtilitiesEligible() || (face == Face::insert && !state.repairable && !state.offlineExcluded
            && (state.gainAvailable || state.hostMixAvailable || state.sidechainAvailable || state.externalSidechain)); }
        juce::String utilityMenuName() const
        { return juce::String::fromUTF8(state.sidechainAvailable || state.externalSidechain ? "干湿 / 输出 / 侧链" : "干湿 / 输出电平"); }
        juce::String utilitySummary() const
        {
            juce::String text;
            if(state.hostMixAvailable) text=juce::String::fromUTF8("干湿 ")+juce::String(state.hostMix*100,1)+"%";
            if(state.gainAvailable) text+=(text.isEmpty() ? juce::String() : juce::String::fromUTF8(" · "))+juce::String::fromUTF8("输出 ")+juce::String(state.gainDb,1)+" dB";
            if(state.externalSidechain) text+=(text.isEmpty() ? juce::String() : juce::String::fromUTF8(" · "))+juce::String("SC");
            return text;
        }
        bool compactInsertRow(int width = -1) const
        { return inlineEditor() && !expandedInsert() && (width < 0 ? getWidth() : width) >= (cabinet.mixerWiringVisible ? 600 : 240); }
        bool compactNameOpens() const
        { return compactInsertRow() && state.confirmed && state.slot >= 0; }
        bool guidedReadout() const
        {
            return !cabinet.machineEditingContext && !cabinet.mixerWiringVisible
                && compactNameOpens() && adjustedUtilities();
        }
        bool stackReadout() const
        {
            // Keep room for the slot number, the title and any latency label.
            // A worker acknowledgement must never shift the next effect.
            return guidedReadout() && getWidth() < 360 + 300 + 22;
        }
        juce::String guidedReadoutText() const
        {
            const bool mix = state.mixAdjusted(), gainChanged = state.gainAdjusted();
            const bool abbreviated = stackReadout() && deskNameBox().getWidth() < (state.externalSidechain ? 178 : 140)
                && ((mix && gainChanged) || state.externalSidechain);
            juce::StringArray values;
            if (mix) values.add((abbreviated ? juce::String() : juce::String::fromUTF8("干湿 "))
                + juce::String(state.hostMix*100,1)+"%");
            if (gainChanged) values.add((abbreviated ? juce::String() : juce::String::fromUTF8("输出 "))
                + juce::String(state.gainDb,1) + (abbreviated ? "dB" : " dB"));
            if (state.externalSidechain) values.add(juce::String::fromUTF8(abbreviated ? "SC" : "侧链"));
            return values.joinIntoString(juce::String::fromUTF8(abbreviated ? "  " : " · ")) + juce::String::fromUTF8(" ▾");
        }
        int rackFaceHeightFor(Face presentation, int width) const
        {
            // Project the same row before mounting it in another presentation.
            const bool expanded = presentation != Face::insert || utilitiesOpen || state.repairable || state.offlineExcluded;
            const bool compact = !expanded && state.editable && width >= (cabinet.mixerWiringVisible ? 600 : 240);
            return presentation == Face::send ? 86 : expanded ? 112 : compact ? 44
                : adjustedUtilities() && state.confirmed ? 74 : 58;
        }
        int rackFaceHeight(int width = -1) const
        { return rackFaceHeightFor(face, width < 0 ? getWidth() : width); }
        bool readableDeskName() const
        { return face == Face::insert || face == Face::input || face == Face::strip || face == Face::output; }
        float deskNameSize() const { return readableDeskName() ? 15.f : 12.f; }
        bool stackedInsertLatency() const
        {
            // The compact glass has room for two lines until a mix, trim or
            // sidechain readout needs the lower one. Keep the hit box intact.
            if (face != Face::insert || !state.hasProcessingDelay || !state.confirmed || state.offlineExcluded
                || state.reportedLatency.isEmpty() || cabinet.machineEditingContext || cabinet.mixerWiringVisible
                || !compactNameOpens() || stackReadout()) return false;
            const auto box = deskNameBox();
            return box.getHeight() >= 28 && box.getWidth() >= 112 && box.getWidth() < 300;
        }
        bool showsInsertLatency() const
        {
            return face == Face::insert && !cabinet.machineEditingContext && state.confirmed && !state.offlineExcluded
                && state.reportedLatency.isNotEmpty() && deskNameBox().getWidth() >= 300
                && (!cabinet.usesSingleChannelFace() || state.reportedLatency.getDoubleValue() > 0);
        }
        juce::Rectangle<int> deskNameBox() const
        {
            if (cabinet.machineEditingContext && (face == Face::insert || face == Face::patch || face == Face::send))
                return {14, 4, getWidth() - (edit.isVisible() ? 104 : 28), 19};
            const int ear = cabinet.canDragInsert(*this) ? 22 : 0;
            if (stackReadout()) return {10+ear,2,getWidth()-120-ear,20};
            const int reserve = guidedReadout() ? 360 : !cabinet.mixerWiringVisible ? 120
                : !compactNameOpens() ? 436 : canToggleUtilities() ? 360 : 120;
            return compactInsertRow() ? juce::Rectangle<int>(10+ear,8,getWidth()-reserve-ear,28)
                : juce::Rectangle<int>(8+ear, readableDeskName() ? 1 : 5, getWidth() - (inlineEditor() ? 100 : 16)-ear, readableDeskName() ? 22 : 17);
        }
        juce::Rectangle<int> utilitySummaryBox() const
        { const int ear=cabinet.canDragInsert(*this)?22:0; return {10+ear,26,getWidth()-20-ear,18}; }
        juce::StringArray previewSettingLines(bool compact = false) const
        {
            juce::StringArray lines;
            if (!state.confirmed)
            {
                lines.add(juce::String::fromUTF8("未确认"));
                if (state.status.isNotEmpty()) lines.add(state.status);
                return lines;
            }
            // Only a healthy insert with a known switch can be summarised.
            // Keep the full settings for the label, tooltip and larger faces.
            const bool effect = state.bypassAvailable && !state.repairable && !state.offlineExcluded;
            const bool summary = compact && effect && face == Face::insert;
            if (effect) lines.add(juce::String::fromUTF8(state.draft
                ? (state.bypass ? "草稿 · 已旁通" : "草稿 · 启用")
                : (state.bypass ? "已旁通" : "已开启")));
            else if (state.bypassAvailable) lines.add(juce::String::fromUTF8(state.bypass ? "旁通 开" : "旁通 关"));
            if (state.hostMixAvailable && (!summary || state.mixAdjusted()))
                lines.add(juce::String::fromUTF8("干湿 ") + juce::String(state.hostMix * 100, 1) + "%");
            if (state.gainAvailable && (!summary || state.gainAdjusted()))
                lines.add(juce::String::fromUTF8("增益 ") + juce::String(state.gainDb, 1) + " dB");
            if (state.panAvailable) lines.add(juce::String::fromUTF8("平衡 ") + (std::abs(state.pan) < .005f ? juce::String("C")
                : juce::String(state.pan < 0 ? "L" : "R") + juce::String(int(std::round(std::abs(state.pan) * 100)))));
            juce::StringArray flags;
            if (state.muteAvailable) flags.add(juce::String::fromUTF8(state.mute ? "已静音" : "未静音"));
            if (state.solo) flags.add(juce::String::fromUTF8("独听"));
            if (state.audition) flags.add(juce::String::fromUTF8("通道独听"));
            if (state.externalSidechain) flags.add(juce::String::fromUTF8("外部 SC"));
            if (!flags.isEmpty()) lines.add(flags.joinIntoString(" / "));
            if (state.status.isNotEmpty()) lines.add(state.status);
            return lines;
        }
        void paintPreviewSettings(juce::Graphics& g)
        {
            const auto area = previewSettings.getLocalBounds();
            if (face == Face::input || face == Face::strip || face == Face::output)
            {
                if (cabinet.shortMixerPreview() && !previewDeskExposure().contains(previewSettings.getBounds())) return;
                // The full read-only settings remain in the label and tooltip.
                const bool warning = state.statusTone == 2 && state.status.isNotEmpty();
                const bool muted = state.muteAvailable && state.mute;
                const bool soloed = state.solo || state.audition;
                auto caption = !state.confirmed ? juce::String::fromUTF8("未确认")
                    : warning ? state.status : state.gainAvailable ? juce::String(state.gainDb, 1) + " dB" : state.status;
                juce::String badge;
                if (state.confirmed && !warning)
                {
                    if (muted) badge = juce::String::fromUTF8("静音");
                    else if (soloed) badge = juce::String::fromUTF8("独听");
                    else if (state.panAvailable && std::abs(state.pan) >= .005f)
                        badge = juce::String(state.pan < 0 ? "L" : "R") + juce::String(juce::roundToInt(std::abs(state.pan) * 100));
                }
                // One shallow instrument window below the clickable name.
                // A second bevel here looks like another navigation button.
                g.setColour(juce::Colour(0xff080a0b));
                g.fillRect(area);
                g.setColour(juce::Colours::white.withAlpha(.06f));
                g.fillRect(area.withHeight(1));
                auto display = area.reduced(4, 0);
                if (badge.isNotEmpty())
                {
                    hifi::screenText(g, badge, display.removeFromRight(30), 11.f,
                        muted ? hifi::copper : soloed ? hifi::subscaleInk() : hifi::ink, juce::Justification::centredRight);
                }
                hifi::screenText(g, caption, display, display.getWidth() < 60 ? 10.f : 12.f,
                    warning || muted ? hifi::copper : hifi::ink);
                return;
            }
            hifi::lacquerGlass(g, area.toFloat(), 2);
            const bool row = face == Face::insert || face == Face::patch || face == Face::send;
            const bool compact = row && area.getHeight() < 30;
            const auto lines = previewSettingLines(compact);
            if (compact)
            {
                // Settings are a flat display, never a collapsed control/menu.
                auto text = area.reduced(4, 0);
                if (face == Face::insert && state.confirmed && state.bypassAvailable && !state.repairable && !state.offlineExcluded)
                {
                    const auto lampCentre = text.removeFromLeft(13).toFloat().getCentre();
                    const auto light = state.bypass ? hifi::muted : state.draft ? hifi::copper : juce::Colour(0xff6cd2a0);
                    g.setColour(light.withAlpha(.18f));
                    g.fillEllipse(juce::Rectangle<float>(10.f, 10.f).withCentre(lampCentre));
                    g.setColour(light);
                    g.fillEllipse(juce::Rectangle<float>(5.f, 5.f).withCentre(lampCentre));
                }
                hifi::screenText(g, lines.joinIntoString(juce::String::fromUTF8(" · ")), text,
                    12.f, state.repairable || state.offlineExcluded || state.bypass ? hifi::copper : hifi::ink);
                return;
            }
            const int lineHeight = juce::jmax(1, (area.getHeight() - 4) / juce::jmax(1, lines.size()));
            const float size = juce::jlimit(9.f, 13.f, float(lineHeight - 2));
            for (int i = 0; i < lines.size(); ++i)
                hifi::screenText(g, lines[i], {4, 2 + i * lineHeight, area.getWidth() - 8, lineHeight}, size,
                    i == lines.size() - 1 && state.status.isNotEmpty() ? (state.statusTone == 2 ? juce::Colour(0xffd97e62)
                        : state.statusTone == 1 ? hifi::copper : state.statusTone == 3 ? hifi::muted : hifi::ink) : hifi::ink);
        }
        void layoutPreviewSettings()
        {
            // The owner locks this same cabinet while a machine/Room is open.
            // Keep locked controls hidden; passive strip faces below show real settings.
            // The three preview controls resolve visibility below. Hiding and
            // restoring them on an unchanged layout discards the cached ink.
            for (auto* child : getChildren())
                if (child != &nameplate && child != &edit && child != &previewSettings)
                    child->setVisible(false);
            const bool row = face == Face::insert || face == Face::patch || face == Face::send;
            refreshEditorAction();
            const bool navigation = edit.previewNavigation;
            edit.setVisible(navigation);
            nameplate.setEditable(false, false, false);
            nameplate.setVisible(face != Face::terminal && face != Face::send);
            nameplate.setMouseCursor(navigation ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            nameplate.setBounds(face == Face::node ? juce::Rectangle<int>(36, 23, getWidth() - 72, 18) : deskNameBox());
            if (face == Face::terminal)
            {
                if (contextTerminalCompact)
                {
                    const auto title = terminalTitleBox();
                    previewSettings.setBounds(title.getX(), title.getBottom() + 4, title.getWidth(),
                        juce::jmax(0, terminalMeterBox().getY() - title.getBottom() - 9));
                }
                else previewSettings.setBounds(20, getHeight() < 440 ? 76 : 84, getWidth() - 40, 66);
            }
            else if (face == Face::node)
            {
                edit.setBounds(42, 48, getWidth() - 84, 28);
                previewSettings.setBounds(32, 94, getWidth() - 64, juce::jmax(1, nodeMeterBox().getY() - 102));
            }
            else if (row)
            {
                edit.setBounds(getWidth() - 82, 8, 64, 28);
                previewSettings.setBounds(14, 25, getWidth() - (navigation ? 104 : 28), juce::jmin(76, getHeight() - 27));
            }
            else previewSettings.setBounds(8, 26, getWidth() - 16, 18);
            const auto lines = previewSettingLines();
            previewSettings.setComponentID((state.controlPrefix.isEmpty() ? "machine-" + state.id : state.controlPrefix) + "-settings-readonly");
            previewSettings.setTitle(state.name + juce::String::fromUTF8(" · 当前设置"));
            previewSettings.setText(lines.joinIntoString("; "), juce::dontSendNotification);
            previewSettings.setTooltip(lines.joinIntoString("; ") + (state.detail.isEmpty() ? juce::String() : "\n" + state.detail));
            previewSettings.setVisible(!lines.isEmpty() && !previewSettings.getBounds().isEmpty());
        }
        void paintPreviewGainScale(juce::Graphics& g, juce::Rectangle<int> area, bool vertical)
        {
            if (!state.confirmed || !state.gainAvailable || area.isEmpty()) return;
            // Etched setting marker, with no slot, handle or adjustable cap.
            // The separate original coloured ladder continues to show dBFS.
            const auto colour = face == Face::terminal ? juce::Colour(0xff41423c) : hifi::muted;
            g.setColour(colour.withAlpha(.65f));
            const auto at = [&](float db) { const float amount = (db + 60.f) / 78.f;
                return vertical ? area.getBottom() - amount * area.getHeight() : area.getX() + amount * area.getWidth(); };
            for (float db : {-60.f, -36.f, -12.f, 0.f, 18.f})
            {
                const float position = at(db);
                if (vertical) g.drawLine(float(area.getX()), position, float(area.getX() + 5), position);
                else g.drawLine(position, float(area.getY()), position, float(area.getY() + 5));
                hifi::label(g, juce::String(int(db)), vertical ? juce::Rectangle<int>(area.getX() + 9, int(position) - 6, 28, 12)
                    : juce::Rectangle<int>(int(position) - 13, area.getY() + 8, 28, 12), 9, colour);
            }
            const float position = at(juce::jlimit(-60.f, 18.f, state.gainDb));
            juce::Path marker;
            if (vertical) marker.addTriangle(float(area.getX() - 6), position - 3, float(area.getX() - 6), position + 3, float(area.getX() - 1), position);
            else marker.addTriangle(position - 3, float(area.getY() - 6), position + 3, float(area.getY() - 6), position, float(area.getY() - 1));
            g.setColour(colour); g.fillPath(marker);
        }
        void layoutOutputConnection()
        {
            if (!connectOutput) return;
            const bool unwired = face == Face::terminal && !contextTerminalCompact && !cabinet.machineEditingContext
                && state.confirmed && cabinet.patchPanel.isEnabled() && bool(cabinet.patchPanel.onChange)
                && std::none_of(cabinet.leads.begin(), cabinet.leads.end(),
                    [&](const auto& cable) { return cable.destination == state.id; });
            connectOutput->setVisible(unwired);
            if (unwired) connectOutput->setBounds(lamp.getBounds());
            if (face == Face::terminal && !contextTerminalCompact && !cabinet.machineEditingContext)
                lamp.setVisible(!unwired && state.status.isNotEmpty());
        }
        void resized() override
        {
            if (getWidth() <= 0 || getHeight() <= 0) return;
            // A desk strip's signal meter lives on the left, including the
            // compact version. Keep the gain legend on the opposite shoulder.
            gain.getProperties().set("auraGainScaleRight", !cabinet.machineEditingContext
                && (face == Face::input || face == Face::strip || face == Face::output));
            if (rackKey || face == Face::strip || face == Face::output) layoutRackKey();
            if (cabinet.machineEditingContext || face != Face::terminal || contextTerminalCompact)
                if (connectOutput) connectOutput->setVisible(false);
            if (cabinet.machineEditingContext) { layoutPreviewSettings(); return; }
            const bool effectPower = (face == Face::insert && !cabinet.mixerWiringVisible) || nodeEffectSwitch();
            bypass.screenGlyph = bypass.effectSwitch = effectPower;
            bypass.draftSwitch = state.draft;
            bypass.setButtonText(juce::String::fromUTF8(effectPower ? (state.bypass ? "已关闭" : "已开启") : "旁通"));
            previewSettings.setVisible(false);
            nameplate.setEditable(false, state.slot < 0 && state.renamable && bool(cabinet.actions.rename), false);
            if (face == Face::terminal)
            {
                if (contextTerminalCompact)
                { for (auto* child : getChildren()) child->setVisible(false); return; }
                for (auto* child : getChildren()) child->setVisible((child == &gain && state.gainAvailable)
                    || (child == &mute && state.muteAvailable)
                    || ((child == connectOutput.get() || child == &lamp) && child->isVisible()));
                gain.getProperties().set("auraGainScaleOnMetal", true);
                gain.getProperties().set("auraNodeTrimDial", true);
                gain.setMouseDragSensitivity(390);
                const bool sideReadout = getHeight() < 186;
                gain.setFaceStyle(juce::Slider::RotaryHorizontalVerticalDrag,
                    sideReadout ? juce::Slider::TextBoxRight : juce::Slider::TextBoxBelow, sideReadout ? 66 : 76, 20);
                const bool compact = getHeight() < 440;
                const bool low = shortTerminal();
                const int dialTop = low ? (getHeight() < 250 ? 28 : 56) : compact ? 70 : 78;
                const int dialHeight = low ? juce::jmin(88, shortJackY() - dialTop - 44) : 88;
                const int dialWidth = sideReadout ? 106 : 100;
                gain.setBounds((getWidth() - dialWidth) / 2, dialTop, dialWidth, dialHeight);
                constexpr int muteWidth = 88;
                mute.setBounds((getWidth() - muteWidth) / 2, low ? gain.getBottom() + 3 : compact ? 164 : 176, muteWidth, low ? 22 : 24);
                mute.setButtonText(juce::String::fromUTF8(state.confirmed && state.mute ? "取消静音" : "静音"));
                lamp.setFont(juce::Font(juce::FontOptions(10)));
                if (low)
                {
                    const auto meter = terminalMeterBox();
                    lamp.setBounds(meter.getX(), meter.getBottom() + 3, meter.getWidth(), 21);
                }
                else lamp.setBounds(12, int(socket(false, 0, 0).y) + 37, getWidth() - 24, 28);
                if (connectOutput) layoutOutputConnection();
                else lamp.setVisible(state.status.isNotEmpty());
                return;
            }
            const bool listenKeys = face == Face::strip && state.auditionAvailable;
            const bool namedMute = listenKeys || (cabinet.usesRackLabels() && (face == Face::strip || face == Face::output));
            mute.setButtonText(namedMute ? juce::String::fromUTF8(state.mute ? "取消静音" : "静音") : juce::String("M"));
            rackFaceHeight();
            const bool collapsedNode = nodeUtilitiesCollapsed();
            const bool showUtilities = !collapsedNode && expandedInsert();
            gain.setVisible(state.gainAvailable && showUtilities);
            sidechain.setVisible((state.sidechainAvailable || state.externalSidechain) && showUtilities);
            gain.getProperties().set("auraGainScaleOnMetal", face == Face::node);
            gain.getProperties().set("auraNodeTrimDial", face == Face::node);
            gain.setMouseDragSensitivity(face == Face::node ? 390 : 250);
            const bool row = face == Face::insert || face == Face::patch || face == Face::send;
            const bool inlineOpen = inlineEditor();
            sendTarget.setVisible(face == Face::send && state.sendLevel);
            const bool compact = compactInsertRow();
            utilities.screenGlyph = compact || collapsedNode; utilities.screenSize = collapsedNode ? 13.f : 12.f;
            utilities.screenMultiline = collapsedNode;
            utilities.screenRows = {nodeUtilitySummaryLine(0), nodeUtilitySummaryLine(1)};
            const bool showReadout = guidedReadout();
            utilities.setVisible(showReadout || ((!compact || cabinet.mixerWiringVisible) && canToggleUtilities()));
            utilities.screenActive = showReadout;
            utilities.setMouseCursor(collapsedNode || showReadout ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            utilities.setButtonText(showReadout ? guidedReadoutText() : compact || collapsedNode ? utilitySummary() + juce::String::fromUTF8(" ▾")
                : juce::String::fromUTF8(utilitiesOpen ? "干湿 / 输出 ▴" : "干湿 / 输出 ▾"));
            utilities.setTitle((utilitiesOpen ? juce::String::fromUTF8("收起：") : juce::String::fromUTF8("展开：")) + utilityMenuName());
            utilities.setTooltip(utilitySummary() + juce::String::fromUTF8("。展开同一台机器的宿主干湿、输出电平及可用侧链；不改变当前数值。"));
            utilities.setToggleState(utilitiesOpen, juce::dontSendNotification);
            nameplate.setVisible((state.renamable || compact) && face != Face::send);
            hostMix.setVisible(state.hostMixAvailable && ((face == Face::node && !collapsedNode) || (row && face != Face::send && expandedInsert())));
            const bool insertEar = cabinet.canDragInsert(*this);
            handle.rackGrip = insertEar && cabinet.isGuidedEffectsRack();
            handle.setVisible(face == Face::node || insertEar);
            handle.setTitle(juce::String::fromUTF8(insertEar ? "拖动排序" : "移动机器"));
            handle.setTooltip(juce::String::fromUTF8(insertEar ? "上下拖动调整效果顺序，松手生效；Esc取消。"
                : "抓住机耳自由移动；方向键移动机位，Enter 打开机器，Esc 取消。机位不会改变接线。"));
            if (insertEar) handle.setBounds(8,compact ? 8 : 6,20,compact ? 28 : juce::jmin(44,getHeight()-12));
            const int ear = insertEar ? 22 : 0;
            refreshEditorAction();
            nameplate.setMouseCursor(state.slot >= 0 && (state.editable || state.repairable)
                ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            nameplate.setFont(juce::Font(juce::FontOptions(face == Face::node ? 14.f : deskNameSize())));
            nameplate.setBounds(face == Face::node ? juce::Rectangle<int>(36,23,getWidth()-72,18)
                                                 : deskNameBox());
            lamp.setVisible((!row || state.offlineExcluded) && state.status.isNotEmpty()
                && !(rackKey && rackKey->isVisible()));
            lamp.setFont(juce::Font(juce::FontOptions(face == Face::node || (row && state.offlineExcluded) ? 11.f : 9.5f)));
            // Structural actions belong to this card's context menu, not to
            // a global toolbar whose selected object is easy to misread.
            up.setVisible(false); down.setVisible(false); erase.setVisible(false);
            more.setVisible(cabinet.hasCardMenu(*this));
            more.setButtonText(juce::String::fromUTF8("⋯"));
            more.setTitle(juce::String::fromUTF8("效果与通道操作"));
            more.setTooltip(canToggleUtilities()
                ? ((!expandedInsert() && adjustedUtilities() && state.confirmed) ? utilitySummary()+juce::String::fromUTF8("；") : juce::String())
                    +utilityMenuName()+juce::String::fromUTF8("与此机器的操作；也可右键点击。")
                : juce::String::fromUTF8("此机器或通道的操作；也可右键点击。"));
            if (face != Face::node)
            {
                audition.setVisible(listenKeys);
                solo.setVisible(false); bypass.setVisible(row && face != Face::send && state.bypassAvailable); edit.setVisible(row && face != Face::send && (state.editable || state.repairable));
                pan.setVisible(face == Face::strip && state.panAvailable); mute.setVisible(!row && state.muteAvailable);
                // A textbox style change rebuilds JUCE's Label and destroys its
                // active editor. SEND must go straight to its final style,
                // including on otherwise unchanged telemetry/layout refreshes.
                if (face == Face::send)
                {
                    sendTarget.setBounds(6,4,getWidth()-104,19);
                    gain.setFaceStyle(juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow, 75, 21);
                    gain.setBounds(getWidth() - 92, 7, 77, 75);
                    more.setBounds(10, 55, 25, 23);
                }
                else if (row)
                {
                    if(!expandedInsert())
                    {
                        if (compact)
                        {
                            if (!cabinet.mixerWiringVisible || compactNameOpens())
                            {
                                edit.setVisible(false);
                                utilities.setBounds(stackReadout() ? deskNameBox().expanded(4,0).withY(22)
                                                                  : juce::Rectangle<int>(getWidth()-342,8,234,28));
                                more.setBounds(getWidth()-40,8,26,28);
                                bypass.setBounds(getWidth()-102,8,56,28);
                                return;
                            }
                            more.setBounds(getWidth()-38,8,24,28);
                            edit.setBounds(getWidth()-110,8,64,28);
                            utilities.setBounds(getWidth()-352,8,234,28);
                            bypass.setBounds(getWidth()-414,8,54,28);
                            return;
                        }
                        const int y=adjustedUtilities() && state.confirmed ? 44 : 27;
                        edit.setBounds(inlineOpen ? juce::Rectangle<int>(getWidth()-84,1,60,24) : juce::Rectangle<int>(10+ear,y,73,24));
                        bypass.setBounds((inlineOpen || utilities.isVisible() ? 10 : 86)+ear,y,54,24); more.setBounds(getWidth()-34,y,24,24);
                        utilities.setBounds(74+ear,y,juce::jmax(1,getWidth()-118-ear),24);
                        return;
                    }
                    gain.setFaceStyle(juce::Slider::LinearHorizontal, juce::Slider::TextBoxRight, 66, 24);
                    gain.setBounds(10, 54, getWidth() - (sidechain.isVisible() ? 66 : 20), 25);
                    sidechain.setBounds(getWidth() - 48, 54, 38, 24);
                    edit.setBounds(inlineOpen ? juce::Rectangle<int>(getWidth()-84,1,60,24) : juce::Rectangle<int>(10+ear,25,73,24));
                    bypass.setBounds((inlineOpen || utilities.isVisible() ? 10 : 86)+ear,25,54,24);
                    more.setBounds(getWidth() - 34, 25, 24, 24);
                    utilities.setBounds(74+ear,25,juce::jmax(1,getWidth()-118-ear),24);
                    if (state.offlineExcluded)
                    {
                        int left = 10 + ear;
                        for (const auto* action : {&edit, &bypass, &utilities})
                            if (action->isVisible()) left = juce::jmax(left, action->getRight() + 6);
                        lamp.setBounds(left, 28, juce::jmax(0, more.getX() - 6 - left), 18);
                    }
                    if (hostMix.isVisible())
                    {
                        hostMix.setBounds(10, 65, 66, 45);
                        gain.setBounds(88, 79, getWidth() - 98, 25);
                    }
                }
                else
                {
                    gain.setFaceStyle(juce::Slider::LinearVertical, juce::Slider::TextBoxBelow, 74, 20);
                    // Reserve the status strip even when it is dark. A status
                    // update must not move the cap, the scale or the readout.
                    const int gainLeft = hasPeakScale() ? 38 : 14;
                    gain.setBounds(gainLeft, 96, getWidth() - gainLeft - 8, juce::jmax(1, getHeight() - 128));
                    lamp.setBounds(4, getHeight() - 28, getWidth() - 8, 18);
                    if (pan.isVisible()) pan.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 31, 16);
                    pan.setBounds(5, 45, 31, 50);
                    const int muteWidth = namedMute ? juce::jmin(listenKeys ? 68 : 77, getWidth() - (pan.isVisible() ? 46 : 14)) : 27;
                    const int keyX = getWidth() - 7 - muteWidth;
                    const bool shortKeys = listenKeys && keyX < 78;
                    const int keyHeight = shortKeys ? 20 : 25;
                    mute.setBounds(keyX, listenKeys ? 45 : 46, muteWidth, listenKeys ? keyHeight : 27);
                    if (listenKeys)
                    {
                        const int space = muteWidth - (more.isVisible() ? 23 : 0);
                        audition.setBounds(keyX, 45 + keyHeight, space, keyHeight);
                        audition.setButtonText(juce::String::fromUTF8(!state.audition ? "独听" : space >= 56 ? "返回混音" : "返回"));
                    }
                    more.setBounds(getWidth() - 28, 75, 22, 18);
                }
                return;
            }
            handle.setBounds(4, 14, 21, 52);
            more.setBounds(getWidth() - 33, 44, 24, 22);
            lamp.setBounds(42, state.editable || state.repairable ? 72 : 44, getWidth() - 84, state.editable || state.repairable ? 18 : 24);
            {
                bypass.setVisible(state.bypassAvailable); edit.setVisible(state.editable || state.repairable); pan.setVisible(state.panAvailable); mute.setVisible(state.muteAvailable);
                solo.setVisible(state.solo && state.soloAvailable);
                audition.setVisible(state.auditionAvailable && !state.solo);
                audition.setButtonText(juce::String::fromUTF8(state.audition ? "返回混音" : "独听"));
                audition.setBounds(42, 72, 110, 18);
                // Rotary trim fills y92..178 between the status lamp (ends y90) and the
                // peak glass (y179): 66px etched dial over a 72x20 readout, mute and pan flank it.
                if (!collapsedNode)
                    gain.setFaceStyle(juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow, 72, 20);
                edit.setBounds(nodePrimaryEditBox());
                if (nodeUtilitiesEligible()) utilities.setBounds(nodeUtilitiesButtonBox());
                sidechain.setBounds(edit.getRight() + 6, 44, 38, 26);
                bypass.setBounds(nodeSwitchBox());
                if (bypass.isVisible() && !edit.isVisible() && lamp.isVisible())
                    lamp.setBounds(32, 44, juce::jmax(1, (sidechain.isVisible() ? sidechain.getX() : bypass.getX()) - 38), 26);
                if (hostMix.isVisible())
                {
                    hostMix.setBounds(getWidth() / 2 - 86, 108, 74, 70);
                    gain.setBounds(getWidth() / 2 + 12, 108, 74, 70);
                }
                else gain.setBounds(getWidth() / 2 - 52, 92, 104, 86);
                if (pan.isVisible()) pan.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 42, 17);
                pan.setBounds(gain.getRight() + 1, 126, 42, 51);
                mute.setBounds(gain.getX() - 31, 152, 30, 24); solo.setBounds(42, 72, 110, 18);
                if (solo.isVisible() && lamp.isVisible() && solo.getBounds().intersects(lamp.getBounds()))
                {
                    lamp.setBounds(42, 72, getWidth() - 166, 18);
                    solo.setButtonText(juce::String::fromUTF8("清除独听"));
                    solo.setBounds(getWidth() - 120, 72, 78, 18);
                }
            }
        }
        void paintNodeShell(juce::Graphics& g) const
        {
            hifi::machineShell(g, getLocalBounds().reduced(1), state.finish, float(getHeight() - 3));
            const auto dark = juce::Colour(0xff30332f);
            hifi::label(g, state.kind == PatchGraph::Kind::source ? "INPUT" : state.kind == PatchGraph::Kind::sink ? "OUTPUT" : state.kind == PatchGraph::Kind::mixer ? "MIX / SUM" : "PROCESSOR",
                {32, 8, getWidth() - 67, 13}, 8, dark);
            hifi::lacquerGlass(g, juce::Rectangle<float>(32, 22, float(getWidth() - 64), 21));
        }
        // A camera request changes sampling, not the controls. Repainting
        // this component would invalidate its entire warm cached image.
        void requestDensityPaint()
        {
            if (auto* parent = getParentComponent())
                parent->repaint(getBoundsInParent());
        }
        CameraAwareCardCache::Backing nodeBase(const juce::ImageType& type, juce::Rectangle<int> pixels, float density, bool canSplit)
        {
           #if JUCE_WINDOWS
            const bool sum = state.kind == PatchGraph::Kind::mixer;
            if (face != Face::node || (!sum && state.kind != PatchGraph::Kind::processor)
                || type.getTypeID() != juce::NativeImageType{}.getTypeID()
                || int64_t(pixels.getWidth()) * pixels.getHeight() > 786432) return {};
            const auto index = size_t(state.finish) + (sum ? 3 : 0);
            if (index >= cabinet.nodeBases.size()) return {};
            const auto ready = [](const juce::Image& img)
            {
                if (const auto data = img.getPixelData())
                    if (auto* backup = data->getBackupExtensions())
                        return backup->canBackup();
                return false;
            };
            auto& base = cabinet.nodeBases[index];
            const auto bounds = getLocalBounds();
            const auto skin = hifi::currentSkin();
            if (base.scale != density || base.bounds != bounds || base.image.getBounds() != pixels
                || base.skin != skin || !ready(base.image))
            {
                juce::Image plate(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, type);
                if (!plate.isValid()) return {};
                plate.setBackupEnabled(false);
                {
                    juce::Graphics surface(plate);
                    auto& context = surface.getInternalContext();
                    context.setFill(juce::Colours::transparentBlack);
                    context.fillRect(pixels, true);
                    context.addTransform(juce::AffineTransform::scale(density));
                    context.setFill(juce::Colours::black);
                    paintNodeShell(surface);
                }
                if (!ready(plate)) return {};
                base = {std::move(plate), bounds, density, skin};
                // Only the density changes. Present the valid warm image once
                // and let an input event run before painting the live controls.
                if (canSplit && juce::MessageManager::callAsync([safe = juce::Component::SafePointer<Card>(this)]
                    {
                        if (auto* c = safe.getComponent(); c && c->cabinet.refiningCard.getComponent() == c)
                            c->requestDensityPaint();
                    }))
                    return {{}, true};
            }
            // Copy in physical pixels. Do not resample edges at fractional DPI
            // or let subsequent labels and meter updates touch another card.
            auto image = base.image.createCopy();
            if (ready(image)) return {std::move(image), false};
           #else
            juce::ignoreUnused(type, pixels, density, canSplit);
           #endif
            return {};
        }
        void paint(juce::Graphics& g) override
        {
            if (face == Face::terminal) { paintTerminal(g); return; }
            if (face != Face::node) { paintDesk(g, true, !usesRackMeterOverlay()); return; }
            if (!drawingOnBase) paintNodeShell(g);
            const auto dark = juce::Colour(0xff30332f);
            if (state.kind == PatchGraph::Kind::mixer && nodeUnusedInputs > 0)
                hifi::label(g, juce::String::fromUTF8("空闲输入 ") + juce::String(nodeUnusedInputs) + " / " + juce::String(state.inputPorts),
                    {getWidth()-151,8,116,13}, 8, dark);
            hifi::screenText(g, deskFaceName(), {36, 23, getWidth() - 72, 18}, 14.f, hifi::ink);
            if (lamp.isVisible()) hifi::lacquerGlass(g, lamp.getBounds().toFloat(), 2);
            if (gain.isVisible())
            {
                if (hostMix.isVisible()) hifi::label(g, "OUT TRIM", {gain.getX(), 96, gain.getWidth(), 10}, 7, dark);
                else
                {
                    const int x = juce::jmax(32, gain.getX() - 30);
                    hifi::label(g, state.kind == PatchGraph::Kind::source ? "IN" : "OUT", {x, 104, 28, 9}, 7, dark);
                    hifi::label(g, "TRIM", {x, 113, 28, 9}, 7, dark);
                }
            }
            if (hostMix.isVisible()) hifi::label(g, "HOST MIX", {hostMix.getX(), 96, hostMix.getWidth(), 10}, 7, dark);
            if (pan.isVisible()) hifi::label(g, "BAL", pan.getBounds().withY(114).withHeight(10), 7, dark);
            if (cabinet.selectedId == state.id)
            { g.setColour(hifi::copper.withAlpha(.85f)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(3), 7, 1.5f); }
            g.setColour(juce::Colour(0xff4b4840));
            if (state.inputPorts) g.fillRoundedRectangle(20.f,float(getHeight()-31),float(state.inputPorts > 1 ? (state.inputPorts-1)*29+29 : 29),25.f,3.f);
            if (state.kind != PatchGraph::Kind::sink) g.fillRoundedRectangle(float(getWidth()-48),float(getHeight()-31),29.f,25.f,3.f);
            for (int port = 0; port < state.inputPorts; ++port)
            {
                if (!nodeInputPresented(port)) continue;
                const auto left = socket(false, 0, port), right = socket(false, 1, port);
                if (state.inputPorts > 1) hifi::label(g,
                    state.kind == PatchGraph::Kind::processor ? (port == 0 ? "IN" : "SC") : juce::String(port + 1),
                    {int(left.x) + 6, int(left.y) - 6, 17, 12}, 7, hifi::ink);
                if (state.inputPorts == 1)
                { hifi::label(g, "IN ST", {8, int(left.y) - 33, 41, 11}, 8, dark); }
            }
            if (state.kind != PatchGraph::Kind::sink)
            {
                const auto p = socket(true, 0, 0);
                hifi::label(g, "OUT ST", {int(p.x) - 22, int(p.y) - 33, 49, 10}, 8, dark);
            }
            const auto meterBox = nodeMeterBox();
            hifi::lacquerGlass(g, meterBox.toFloat());
            const bool available = state.confirmed && state.meterAvailable;
            const auto ink = nodeMeterInk(state.peak, available);
            hifi::screenBar(g, ink.bounds.toFloat(), ink.over ? juce::Colour(0xffd97e62) : hifi::copper);
            const auto text = nodeMeterText(state.peak, available);
            if (!cabinet.mixerView) hifi::screenText(g, text, meterBox.reduced(3, 1), 10, hifi::ink);
            else hifi::label(g, text, {25, getHeight() - 43, getWidth() - 29, 11}, 8, dark);
        }
        SignalCabinet& cabinet;
        Endpoint state;
        juce::String patchDisplayName; // Read-only routing caption, cached outside camera projection.
        juce::RectangleList<int> projectedJackRail;
        FocusSlider gain, pan, hostMix;
        FocusButton edit, bypass, mute, solo, audition, sidechain, up, down, erase, more, utilities;
        std::unique_ptr<juce::TextButton> connectOutput;
        bool updating = false;
        bool sliderSyncDeferred = false;
        bool nameAccepted = true;
        bool utilitiesOpen = false;
        bool contextTerminalCompact = false;
        bool chassisMoveArmed = false, chassisMoveStarted = false;
        bool stripClickPending = false, overviewClickPending = false;
        uint64_t chassisMoveGesture = 0;
        juce::Point<int> chassisMoveOrigin;
        juce::String renameId, renameOriginal;
        decltype(Actions::rename) renameAction;
        juce::Rectangle<int> terminalTitleBox() const
        { return contextTerminalCompact ? juce::Rectangle<int>(state.kind == PatchGraph::Kind::source ? 18 : 40, 8, getWidth() - 58, 18)
            : shortTerminal() ? juce::Rectangle<int>(18, 7, getWidth() - 36, 19)
                                        : juce::Rectangle<int>(20, 24, getWidth() - 40, 23); }
        juce::Rectangle<int> terminalMeterBox() const
        { return contextTerminalCompact ? juce::Rectangle<int>(state.kind == PatchGraph::Kind::source ? 18 : 40, getHeight() - 17, getWidth() - 58, 10)
            : shortTerminal() ? juce::Rectangle<int>(state.kind == PatchGraph::Kind::source ? 14 : 36, shortJackY() - 10, getWidth() - 50, 18)
                                        : juce::Rectangle<int>(20, getHeight() - 72, getWidth() - 40, 20); }
        void paintTerminal(juce::Graphics& g)
        {
            // A continuous cabinet upright, with no machine outline, floating
            // shadow or lifting ear. Its jack faces the same central board.
            const auto area = getLocalBounds().toFloat();
            const bool input = state.kind == PatchGraph::Kind::source;
            const auto dark = juce::Colour(0xff41423c);
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xffd0ccc1), 0, 0,
                juce::Colour(0xffaaa89e), float(getWidth()), 0, false));
            g.fillRect(area); hifi::detail::textureFill(g, hifi::detail::brushTile(), area, .85f);
            g.setColour(juce::Colour(0xffeeebe1)); g.drawHorizontalLine(0, 0, float(getWidth()));
            g.setColour(juce::Colour(0xff46483f));
            g.fillRect(input ? getWidth() - 3 : 0, 0, 3, getHeight());
            for (int y : {12, getHeight() - 12}) for (int x : {10, getWidth() - 10})
            {
                if (contextTerminalCompact && x != (input ? 10 : getWidth() - 10)) continue;
                g.setColour(juce::Colour(0xff5e6058)); g.fillEllipse(float(x - 3), float(y - 3), 6, 6);
                g.setColour(juce::Colour(0xffe5e0d3)); g.drawLine(float(x - 2), float(y + 1), float(x + 2), float(y - 1), 1);
            }
            const auto title = terminalTitleBox();
            hifi::lacquerGlass(g, title.toFloat(), 2);
            hifi::screenText(g, input ? "INPUT" : "OUTPUT", title.reduced(3, 0), contextTerminalCompact ? 11.f : 14.f, hifi::ink, juce::Justification::centred);
            if (!contextTerminalCompact && getHeight() >= 250)
                hifi::label(g, juce::String::fromUTF8(input ? "输入电平" : "总输出"), {16, shortTerminal() ? 34 : getHeight() < 440 ? 53 : 59, getWidth() - 32, 13}, 10, dark);
            const auto jack = socket(!input, 0, 0);
            g.setColour(juce::Colour(0xff4a4c44)); g.fillRect(int(jack.x) - 13, int(jack.y) - 15, 26, 32);
            if (!contextTerminalCompact && !shortTerminal()) hifi::label(g, "ST", {int(jack.x) - 10, int(jack.y) - 32, 24, 12}, 9, dark);
            if (cabinet.machineEditingContext && !contextTerminalCompact)
                paintPreviewGainScale(g, {28, previewSettings.getBottom() + 12, getWidth() - 56, 20}, false);
            if (lamp.isVisible()) hifi::lacquerGlass(g, lamp.getBounds().toFloat(), 2);
            const auto meter = terminalMeterBox(); hifi::lacquerGlass(g, meter.toFloat(), 2);
            const bool available = state.confirmed && state.meterAvailable;
            const auto ink = terminalMeterInk(state.peak, available);
            if (!ink.bounds.isEmpty())
                hifi::screenBar(g, ink.bounds.toFloat(), ink.over ? juce::Colour(0xffd97e62) : hifi::copper);
            hifi::screenText(g, nodeMeterText(state.peak, available), meter.reduced(3, 0), 9, hifi::ink);
            if (cabinet.selectedId == state.id)
            { g.setColour(hifi::copper); g.fillRect(input ? getWidth() - 3 : 0, 19, 3, 30); }
        }
        static juce::String faderCaption(const juce::String& original, int lane)
        {
            // Rename, serialization and all routing comparisons retain the
            // real identifier and label. Translate only the factory spelling.
            if (lane >= 0 && original == "CHANNEL " + juce::String(lane + 1))
                return juce::String::fromUTF8("通道 ") + juce::String(lane + 1);
            return original;
        }
        juce::String deskFaceName() const
        {
            // Opening a machine changes which controls are interactive, not
            // the identity of the two fixed ends of a simple rack.
            if (state.kind == PatchGraph::Kind::mixer) return faderCaption(state.name, state.lane);
            if (cabinet.hasSimpleMixerPresentation() || cabinet.usesRackLabels())
            {
                if (face == Face::input) return juce::String::fromUTF8("输入");
                if (face == Face::output) return juce::String::fromUTF8("主输出");
            }
            return state.name;
        }
        void paintStripLegend(juce::Graphics& g, int routeY)
        {
            const auto* projected = cabinet.projection.strip(state.id);

            const juce::Rectangle<int> routeLine(8, routeY, getWidth() - 16, 13);
            const juce::Rectangle<int> detailLine(8, routeLine.getBottom(), getWidth() - 16, 12);
            if (mixerRouteDestination == juce::String::fromUTF8("自定义接线"))
                hifi::screenLabel(g, mixerRouteDestination, routeLine, 11, hifi::accent);
            else if (mixerRouteSource.isNotEmpty() && mixerRouteDestination.isNotEmpty())
            {
                // Fit the source name after reserving the destination.
                auto line = routeLine;
                const int wanted = 11 * mixerRouteDestination.length()
                    + (mixerRouteDestination.startsWithChar(0x2192) ? -7 : 3);
                const auto destination = line.removeFromRight(juce::jmin(wanted, line.getWidth() * 2 / 3));
                hifi::screenText(g, mixerRouteSource, line.withTrimmedRight(3), 11, hifi::muted);
                hifi::screenText(g, mixerRouteDestination, destination, 11, hifi::accent, juce::Justification::centredRight);
            }
            else if (mixerRouteCaption.isNotEmpty())
                hifi::screenLabel(g, mixerRouteCaption, routeLine, 11, hifi::accent);
            else
            {
                const auto source = face == Face::input ? juce::String::fromUTF8("处理前音量")
                    : face == Face::output ? juce::String::fromUTF8("总音量")
                    : projected && projected->input == "INPUT" ? juce::String::fromUTF8("来自系统输入")
                    : projected ? juce::String::fromUTF8(projected->bus ? "总线 · 来自 " : "来自 ") + cabinet.stripInputCaption(*projected) : juce::String();
                hifi::label(g, source, routeLine, 12, hifi::muted);
            }
            const bool guidedMuted = cabinet.usesRackLabels() && state.muteAvailable && state.mute
                && (face == Face::strip || face == Face::output);
            if (guidedMuted)
                hifi::screenText(g, juce::String::fromUTF8("已静音"), detailLine, 11, hifi::copper);
            else if (projected && !(cabinet.isGuidedDesk() && face == Face::output))
            {
                int sends = 0; for (const auto& send : cabinet.projection.sends) sends += send.source == state.id;
                const bool countOnKey = rackKey && rackKey->isVisible() && !projected->complex;
                const auto effects = countOnKey ? juce::String()
                    : cabinet.isGuidedDesk() ? juce::String(int(projected->inserts.size())) + juce::String::fromUTF8(" 个效果")
                    : juce::String::fromUTF8("插入 ") + juce::String(int(projected->inserts.size()));
                auto caption = effects + (projected->channels == 1 ? " L" : projected->channels == 2 ? " R" : "");
                if (sends) caption += juce::String::fromUTF8(caption.isEmpty() ? "发送 " : " · 发送 ") + juce::String(sends);
                if (caption.isNotEmpty()) hifi::label(g, caption, detailLine, 11, hifi::ink);
            }
            if (const auto caption = balanceCaption(); !caption.isEmpty())
                hifi::label(g, juce::String::fromUTF8("平衡"), caption, 11, hifi::ink);
        }
        void paintDesk(juce::Graphics& g, bool cullDecorations = true, bool includeRowMeter = true)
        {
            const auto dark = hifi::ink;
            const bool row = face == Face::insert || face == Face::patch || face == Face::send;
            const bool compact = compactInsertRow();
            if (row)
            {
                // A compact processor faceplate mounted into the mixer rack.
                // Its finish follows the same machine as NODE; mounting metal
                // occupies the existing margins, never a control or a socket.
                const auto outer = getLocalBounds().reduced(1).toFloat();
                const auto faceplate = outer.withTrimmedLeft(8).withTrimmedRight(8);
                const bool warm = state.finish == hifi::MachineFinish::champagne;
                const bool blasted = state.finish == hifi::MachineFinish::pewter;
                const juce::Colour top(warm ? 0xff615b50 : blasted ? 0xff595e56 : 0xff566168);
                const juce::Colour bottom(warm ? 0xff302d28 : blasted ? 0xff2b302a : 0xff282f34);
                g.setColour(juce::Colour(0xff080a0b)); g.fillRoundedRectangle(outer, 3);
                g.setGradientFill(juce::ColourGradient(top, faceplate.getX(), faceplate.getY(),
                    bottom, faceplate.getRight(), faceplate.getBottom(), false));
                g.fillRect(faceplate);
                hifi::detail::textureFill(g, blasted ? hifi::detail::beadTile() : hifi::detail::brushTile(), faceplate, .42f);
                g.setColour(juce::Colour(warm ? 0xffe4d3b4 : 0xffd3e0e6).withAlpha(.48f));
                g.fillRect(faceplate.getX(), faceplate.getY(), faceplate.getWidth(), 1.f);
                g.setColour(juce::Colours::white.withAlpha(.14f));
                g.fillRect(faceplate.getX(), faceplate.getY(), 1.f, faceplate.getHeight());
                g.setColour(juce::Colours::black.withAlpha(.55f));
                g.fillRect(faceplate.getRight() - 1, faceplate.getY(), 1.f, faceplate.getHeight());
                g.fillRect(faceplate.getX(), faceplate.getBottom() - 2, faceplate.getWidth(), 2.f);
                for (float x : {5.f, float(getWidth() - 5)})
                    for (float y : {compact ? 11.f : 30.f, float(getHeight() - 12)})
                    {
                        if (cullDecorations && compact && !g.clipRegionIntersects({int(x) - 4, int(y) - 4, 8, 8})) continue;
                        g.setColour(juce::Colour(0xff050607)); g.fillEllipse(x - 3.2f, y - 3.2f, 6.4f, 6.4f);
                        g.setGradientFill(juce::ColourGradient(juce::Colour(0xffa4adaf), x - 2, y - 2,
                            juce::Colour(0xff4d565a), x + 2, y + 2, false));
                        g.fillEllipse(x - 2.5f, y - 2.5f, 5.f, 5.f);
                        g.setColour(juce::Colour(0xff151a1c)); g.drawLine(x - 1.6f, y + .7f, x + 1.6f, y - .7f, 1.f);
                    }
            }
            else cabinet.paintStripSurface(g, getLocalBounds(), face == Face::input ? hifi::StripRole::input
                : face == Face::strip ? hifi::StripRole::channel : hifi::StripRole::master,
                cabinet.deskChannelId == state.id);
            if (row && cabinet.selectedId == state.id)
            {
                const bool lifted=cabinet.insertDrag.active && cabinet.insertDrag.moved && cabinet.insertDrag.id==state.id;
                if (lifted)
                { g.setColour(juce::Colours::black.withAlpha(.12f)); g.fillRoundedRectangle(getLocalBounds().toFloat().reduced(1),3); }
                g.setColour(hifi::copper.withAlpha(lifted ? 1.f : .7f));
                g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1.5f), 3, 1.2f);
            }
            if (!row && g.clipRegionIntersects({0, 0, getWidth(), 5}))
            {
                // The name window and routed owner switch at once. Only
                // the strip's pilot light travels, never its hit target.
                const bool selected = cabinet.deskChannelId == state.id;
                const auto target = selected ? 1.f : 0.f;
                const auto position = cabinet.reduceCameraMotion || !cabinet.hasSimpleMixerPresentation()
                    || cabinet.machineEditingContext ? target
                    : hifi::controlPose(*this, false, false, target, {0, 0, getWidth(), 5}).position;
                if (position > 0.f)
                {
                    const auto full = float(juce::jmax(0, getWidth() - 4));
                    const auto width = full * position;
                    g.setColour(hifi::copper.withAlpha((selected ? .70f : .35f) * position));
                    g.fillRect(2.f + (full - width) * .5f, 1.f, width, 3.f);
                }
            }
            const auto nameBox = deskNameBox();
            // The glass stays within its expanded box, and screenText clips
            // the glyphs and halo. Meter-only cache damage can skip both.
            const bool shortStrip = !row && cabinet.shortMixerPreview();
            const bool paintStripHeader = !row && (!shortStrip || previewDeskExposure().contains(nameBox))
                && (!cullDecorations || g.clipRegionIntersects({0, 0, getWidth(), 88}));
            const bool paintName = (row || paintStripHeader) && (face != Face::send || cabinet.machineEditingContext)
                && (!cullDecorations || !compact || g.clipRegionIntersects(nameBox.expanded(4, 3)));
            if (paintName)
            {
                const auto nameScreen = face == Face::insert || cabinet.machineEditingContext
                    ? nameBox.expanded(4,stackReadout() ? 0 : 3).getIntersection(getLocalBounds().reduced(8,1)).toFloat()
                    : juce::Rectangle<float>(float(6+(cabinet.canDragInsert(*this)?22:0)), 4, float(getWidth()-12-(cabinet.canDragInsert(*this)?22:0)), 19);
                hifi::lacquerGlass(g, nameScreen, 2);
                if (!row && cabinet.deskChannelId == state.id)
                {
                    g.setColour(hifi::copper.withAlpha(.20f)); g.fillRoundedRectangle(nameScreen.reduced(1), 2);
                    g.setColour(hifi::copper.withAlpha(.85f)); g.drawRoundedRectangle(nameScreen, 2, 1.25f);
                }
                auto displayName = deskFaceName();
                juce::String slotNumber;
                if (face == Face::insert) if (const auto* strip = cabinet.projection.strip(cabinet.deskChannelId))
                {
                    const auto found = std::find(strip->inserts.begin(), strip->inserts.end(), state.id);
                    if (found != strip->inserts.end())
                        slotNumber = juce::String(int(found - strip->inserts.begin()) + 1).paddedLeft('0', 2);
                }
                const bool stackedDelay = stackedInsertLatency();
                auto title = nameBox.withTrimmedRight(4);
                if (!row && cabinet.machineEditingContext) title = title.withTrimmedLeft(5);
                if (stackedDelay) title = title.withY(nameBox.getY() - 1).withHeight(17);
                if (cabinet.isPreviewChannel(*this))
                {
                    hifi::screenText(g, juce::String::fromUTF8("›"), title.removeFromRight(12),
                        12.f, hifi::copper, juce::Justification::centredRight);
                    title = title.withTrimmedRight(2);
                }
                const bool guidedSlot = cabinet.isGuidedEffectsRack() && compact && face == Face::insert;
                const bool skipped = guidedSlot && state.confirmed && state.bypassAvailable && state.bypass
                    && !state.repairable && !state.offlineExcluded;
                const auto slotInk = skipped ? juce::Colour(0xffa7b2b9) : hifi::copper;
                if (slotNumber.isNotEmpty())
                {
                    if (guidedSlot)
                        hifi::screenText(g, slotNumber, title.removeFromLeft(25), 12.f, slotInk);
                    else displayName = slotNumber + "  " + displayName;
                }
                const bool canOpen = !cabinet.machineEditingContext && compactNameOpens()
                    && nameplate.isEnabled() && nameplate.singleClickAvailable && nameplate.singleClickAvailable();
                const auto* openText = "调节 ›";
                if (stackedDelay)
                {
                    auto detail = nameBox.reduced(3, 0).withY(nameBox.getY() + 16).withHeight(13);
                    if (canOpen)
                    {
                        const bool full = detail.getWidth() >= 148;
                        hifi::screenText(g, juce::String::fromUTF8(full ? openText : "›"),
                            detail.removeFromRight(full ? 44 : 14), 11.f, slotInk, juce::Justification::centredRight);
                        detail.removeFromRight(4);
                    }
                    hifi::screenText(g, juce::String::fromUTF8("延迟 ") + state.reportedLatency,
                        detail, 11.f, hifi::accent, juce::Justification::centredLeft, 1);
                }
                else if (canOpen)
                {
                    const int available = title.getWidth() - (showsInsertLatency() ? 116 : 0);
                    const bool showLabel = available >= 116;
                    const bool key = guidedSlot && available >= 190;
                    const auto action = title.removeFromRight(key ? 57 : showLabel ? 44 : 14);
                    if (key)
                    {
                        // Keep names and reported latency still when the pointer
                        // crosses rows. The entire nameplate remains a button.
                        const bool highlight = cabinet.rackIds.size() <= 1 || cabinet.selectedId == state.id
                            || nameplate.hasKeyboardFocus(false) || (nameplate.isMouseOver() && !cabinet.insertDrag.active);
                        if (highlight)
                            hifi::screenText(g, juce::String::fromUTF8("调节"), action.withTrimmedRight(12), 14.f,
                                             slotInk, juce::Justification::centred);
                        const auto c = action.getCentre().toFloat();
                        juce::Path arrow; arrow.startNewSubPath(c.x + 15, c.y - 4);
                        arrow.lineTo(c.x + 19, c.y); arrow.lineTo(c.x + 15, c.y + 4);
                        hifi::screenPath(g, arrow, highlight ? slotInk : hifi::muted, 1.55f);
                    }
                    else hifi::screenText(g, juce::String::fromUTF8(showLabel ? openText : "›"), action,
                        12.f, slotInk, juce::Justification::centredRight);
                    title = title.withTrimmedRight(4);
                }
                if (showsInsertLatency())
                {
                    const auto latency = title.removeFromRight(110);
                    hifi::screenText(g, juce::String::fromUTF8("延迟 ") + state.reportedLatency,
                        latency.reduced(4, 0), 11.f, hifi::copper, juce::Justification::centredRight);
                    title = title.withTrimmedRight(6);
                }
                // Keep the name and delay ahead of decoration. These marks
                // share the effect browser's silhouettes and never intercept input.
                if (guidedSlot && !stackedDelay && !stackReadout() && !state.offlineExcluded
                    && title.getWidth() >= 230 && displayName.length() * 10 + 40 <= title.getWidth())
                {
                    const auto emblem = title.removeFromLeft(29);
                    paintMachineSymbol(g, emblem.withTrimmedRight(6), state.symbol, !skipped && state.confirmed, true);
                }
                const bool roomy = guidedSlot && title.getHeight() >= 24 && title.getWidth() >= 190
                    && displayName.length() * 17 <= title.getWidth();
                hifi::screenText(g, displayName, title, roomy ? 17.f : deskNameSize(), skipped ? slotInk : hifi::ink);
            }
            if (face == Face::send && !cabinet.machineEditingContext) hifi::label(g, juce::String::fromUTF8("推子后 · 发送电平"), {10, 32, getWidth()-112, 14}, 10, hifi::muted);
            if(!cabinet.machineEditingContext && face == Face::insert && !expandedInsert() && !compact && adjustedUtilities() && state.confirmed)
            {
                const auto display = utilitySummaryBox();
                hifi::lacquerGlass(g,display.toFloat(),2); hifi::screenText(g,utilitySummary(),display.reduced(3,0),13.f,hifi::ink);
            }
            if (hostMix.isVisible())
                hifi::screenText(g, juce::String::fromUTF8("干湿"), {hostMix.getX(), 50, hostMix.getWidth(), 15},
                    12.f, hifi::ink, juce::Justification::centred);
            if (row && face != Face::send && gain.isVisible())
            {
                const auto right = sidechain.isVisible() ? sidechain.getX()-4 : gain.getRight();
                hifi::screenText(g, juce::String::fromUTF8("机器输出"),
                    {gain.getX(), hostMix.isVisible() ? 59 : 80, right-gain.getX(), 18}, 12.f, hifi::ink);
            }
            if (paintStripHeader && !cabinet.machineEditingContext) paintStripLegend(g, 23);
            if (!row && lamp.isVisible() && (!cullDecorations || g.clipRegionIntersects(lamp.getBounds().expanded(2))))
                hifi::lacquerGlass(g, lamp.getBounds().toFloat(), 2);
            const auto box = deskMeterBox();
            if (box.isEmpty()) return;
            if (!row && cabinet.machineEditingContext)
            {
                if (!drawingStripFace) paintPreviewDeskInstruments(g, box);
                return;
            }
            hifi::lacquerGlass(g, box.toFloat(), 2);
            if (!row)
            {
                const auto well = box.reduced(1);
                if (!drawingStripFace && (!cullDecorations || g.clipRegionIntersects(well)))
                    hifi::meterLadder(g, well, state.peak, state.confirmed && state.meterAvailable);
                if (hasPeakScale())
                {
                    // The peak ladder is linear in dBFS. Do not reuse the
                    // gain slider's independent +18 to -60 dB value law.
                    const juce::Rectangle<int> scale(17, box.getY() - 7, 21, box.getHeight() + 14);
                    if (!cullDecorations || g.clipRegionIntersects(scale))
                    {
                        const int top = well.getY() + 1, bottom = well.getBottom() - 2;
                        for (const int db : {0, -6, -18, -30, -45, -60})
                        {
                            const int y = top + juce::roundToInt(float(-db * (bottom - top)) / 60.f);
                            hifi::label(g, juce::String(db), {18, y - 6, 19, 12}, 10.f,
                                db == 0 ? hifi::accent : hifi::muted);
                        }
                    }
                    const juce::Rectangle<int> unit(4, box.getBottom() + 9, 34, 14);
                    if (!cullDecorations || g.clipRegionIntersects(unit))
                        hifi::label(g, "dBFS", unit, 10.f, hifi::muted);
                }
                else if (const auto legend = compactPeakUnit(); !legend.isEmpty())
                {
                    if (!cullDecorations || g.clipRegionIntersects(legend))
                    {
                        juce::Graphics::ScopedSaveState save(g);
                        g.reduceClipRegion(legend);
                        g.addTransform(juce::AffineTransform::rotation(-juce::MathConstants<float>::halfPi)
                            .translated(float(legend.getX()), float(legend.getBottom())));
                        hifi::label(g, "dBFS", {0, 0, legend.getHeight(), legend.getWidth()}, 11, hifi::muted);
                    }
                }
                else
                {
                    const juce::Rectangle<int> unit(pan.isVisible() ? 40 : 3, audition.isVisible() ? 85 : 84, 36, 14);
                    if (!cullDecorations || g.clipRegionIntersects(unit)) hifi::label(g, "dBFS", unit, 11, hifi::muted);
                }
            }
            else if (includeRowMeter)
                paintRowMeter(g, box);
        }
    };
    explicit SignalCabinet(juce::Component* popupHost = nullptr) : cabinetPopupHost(popupHost)
    {
        // paint() always fills every pixel with opaque base. Let JUCE skip
        // ancestor chassis/text behind this surface during camera/cable damage.
        setOpaque(true);
        setComponentID("signal-cabinet"); viewport.setComponentID("cabinet-workspace");
        patchPanel.setComponentID("node-jacks"); deskPatchPanel.setComponentID("mixer-jacks");
        patchPanel.setStereoBundling(true); deskPatchPanel.setStereoBundling(true);
        patchPanel.canInsertBefore = [this](const juce::String& id, int port)
        { return creationEnabled && actions.addInsertAtSocket && actions.canInsert && actions.canInsert(id, port); };
        nodeCameraLayer.overlay = [this](juce::Graphics& g) { paintOverviewNameplates(g); };
        nodeCameraLayer.addAndMakeVisible(workspace);
        viewport.setViewedComponent(&nodeCameraLayer, false); viewport.setScrollBarsShown(false, false);
        viewport.setInterceptsMouseClicks(true, true);
        viewport.setScrollOnDragMode(juce::Viewport::ScrollOnDragMode::never); viewport.setScrollBarThickness(12);
        viewport.addMouseListener(this, true);
        viewport.wheel = [this](const auto& event, const auto& details) { return cameraWheel(event, details); };
        viewport.cameraKey = [this](const auto& key) { return keyPressed(key); };
        viewport.changed = [this]
        {
            if (applyingNodeCamera) return;
            if (mixerView && !layingOut) updateBankWindow();
            if (!layingOut && shortMixerPreview())
                for (const auto& strip : cards)
                    if (strip->face == Card::Face::strip && strip->getBounds().intersects(viewport.getViewArea()))
                        strip->repaint();
            // Hidden wiring has no moving hit targets. Opening it performs
            // a complete projection at the current scroll positions.
            if (mixerView && mixerWiringVisible && !layingOut) layoutDeskApron();
            else if (!mixerView) { updateCameraCaption(); if (!layingOut) projectNodeSockets(); }
            repaint(viewport.getBounds());
        };
        addAndMakeVisible(viewport); addAndMakeVisible(patchPanel);
        addChildComponent(overviewKeys);
        overviewKeys.setInterceptsMouseClicks(false, true);
        addAndMakeVisible(cameraHint); cameraHint.setInterceptsMouseClicks(false, false);
        cameraHint.setComponentID("cabinet-context-hint");
        addChildComponent(nodeMap);
        nodeMap.setComponentID("cabinet-node-map");
        nodeMap.setTitle(juce::String::fromUTF8("接线导航图"));
        nodeMap.setTooltip(juce::String::fromUTF8("亮框是当前视野。点机器移到该处，拖动亮框平移。"));
        nodeMap.setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        cameraHint.setFont(juce::Font(juce::FontOptions(11)));
        cameraHint.setColour(juce::Label::textColourId, hifi::muted);
        cameraHint.setText(juce::String::fromUTF8("缩放 100% · 滚轮缩放 · 拖动平移"), juce::dontSendNotification);
        describeMainViewport();
        rackViewport.setViewedComponent(&rackBoard, false); rackViewport.setScrollBarsShown(true, false);
        rackBoard.addMouseListener(this, true);
        rackViewport.setTitle(juce::String::fromUTF8("效果架"));
        rackViewport.setDescription(juce::String::fromUTF8("在效果架内滚动可上下浏览。"));
        rackViewport.wheel = [this](const juce::MouseEvent& event, const juce::MouseWheelDetails& details)
        {
            if (!std::isfinite(details.deltaX) || !std::isfinite(details.deltaY)) return true;
            if (isGuidedEffectsRack() && !reduceCameraMotion && !insertDrag.active && rackViewport.isEnabled()
                && !event.mods.isAnyMouseButtonDown() && !event.mods.isAltDown() && !event.mods.isCommandDown()
                && !juce::Component::getCurrentlyModalComponent() && rackViewport.scrollVerticalDetent(details)) return true;
            rackViewport.stopWheelMotion();
            return false;
        };
        patchViewport.setViewedComponent(&patchBoard, false); patchViewport.setScrollBarsShown(false, false);
        viewport.wheelSettled = [this] { bankWarmArea = {}; queueBankWarmup(); };
        rackViewport.wheelSettled = [this] { rackWarmArea = {}; queueRackWarmup(); };
        rackViewport.changed = [this]
        {
            if (layingOut) return;
            if (mixerView && mixerWiringVisible) layoutDeskApron(true);
            if (insertDrag.active) updateInsertDrop();
        };
        rackBoard.overlay = [this](juce::Graphics& g)
        {
            paintCompactRackMeters(g);
            paintInsertDrop(g);
            queueRackWarmup();
        };
        addAndMakeVisible(rackViewport); addAndMakeVisible(patchViewport); patchBoard.addAndMakeVisible(deskPatchPanel);
        deskPatchPanel.setCableDropLimit(16);
        deskPatchPanel.setCompactLegends(true);
        deskPatchPanel.onRevealSocket = [this](int index)
        {
            if (index < 0 || size_t(index) >= deskPatchPanel.ports().size()) return;
            // Scrolling can synchronously replace the socket vector. Own the
            // identity before entering callbacks that lay out the apron.
            const auto id = deskPatchPanel.ports()[size_t(index)].machine;
            revealDeskEndpoint(id);
        };
        addAndMakeVisible(hiddenRoutes);
        hiddenRoutes.setComponentID("cabinet-hidden-routes"); hiddenRoutes.setButtonText(juce::String::fromUTF8("接线"));
        hiddenRoutes.setWantsKeyboardFocus(true);
        hiddenRoutes.onClick = [this] { showHiddenRoutes(); };
        for (auto* b : std::initializer_list<juce::TextButton*>{&fxTab, &patchTab, &sendTab, &insertAdd, &chooseOutput, &sendAdd, &legacyClear, &sendReturn}) { addAndMakeVisible(b); b->setWantsKeyboardFocus(true); }
        addChildComponent(rackChainLCD);
        addChildComponent(bankRail);
        addChildComponent(parallelEffect);
        parallelEffect.setComponentID("cabinet-add-parallel-effect");
        // Meter damage can include the rack header on native peers. Keep
        // these fixed-size keys independent of the moving faders below.
        parallelEffect.setBufferedToImage(true);
        parallelEffect.setWantsKeyboardFocus(true);
        parallelEffect.setButtonText(juce::String::fromUTF8("+ 并联效果"));
        parallelEffect.setTitle(juce::String::fromUTF8("添加并联效果"));
        parallelEffect.onClick = [this]
        {
            const auto open = actions.addParallelEffect;
            if (parallelEffect.isShowing() && parallelEffect.isEnabled() && isGuidedEffectsRack() && open) open();
        };
        sendReturn.setComponentID("cabinet-send-return");
        sendReturn.setButtonText(juce::String::fromUTF8("‹ 返回发送"));
        sendReturn.onClick = [this]
        {
            const auto id = sendNavigationId, source = sendNavigationSource;
            const auto offsets = sendReturnOffsets;
            const bool valid = validSendReturn();
            clearSendReturn();
            if (!valid) { if (mixerView) layoutMixer(); return; }
            if (!revealDeskEndpoint(id)) return;
            viewport.setViewPosition(offsets.x, 0);
            rackViewport.setViewPosition(0, offsets.y);
            if (const auto* strip = card(source); strip && strip->getParentComponent() == &workspace)
                revealMixerItem(viewport, strip->getBounds(), false);
            if (const auto* send = card(id); send && send->getParentComponent() == &rackBoard)
                revealMixerItem(rackViewport, send->getBounds(), true);
            layoutDeskApron();
            // The return button has disappeared. Resume keyboard navigation
            // at the destination link that opened this channel.
            if (auto* send = card(id); send && send->sendTarget.isShowing() && send->sendTarget.isEnabled())
                send->sendTarget.grabKeyboardFocus();
        };
        addAndMakeVisible(channelSelect);
        channelSelect.setComponentID("cabinet-channel-select");
        channelSelect.setWantsKeyboardFocus(true);
        channelSelect.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        channelSelect.setTitle(juce::String::fromUTF8("选择混音通道"));
        channelSelect.setTooltip(juce::String::fromUTF8("选择输入、输出或通道，查看其插入效果与发送。"));
        channelSelect.onClick = [this] { showChannelMenu(); };
        addChildComponent(findEffect);
        findEffect.setComponentID("cabinet-find-effect");
        findEffect.setBufferedToImage(true);
        findEffect.setButtonText(juce::String::fromUTF8("架内查找"));
        findEffect.setTitle(juce::String::fromUTF8("查找已有的效果"));
        findEffect.setTooltip(juce::String::fromUTF8("按名称、通道或位置查找已装入的效果  Ctrl+F"));
        findEffect.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        findEffect.setWantsKeyboardFocus(true);
        findEffect.onClick = [this] { if (mixerView && findEffect.isShowing()) showMachineSearch(); };
        legacyClear.setButtonText(juce::String::fromUTF8("清除原独听")); legacyClear.setComponentID("legacy-solo-clear");
        legacyClear.onClick = [this] { const auto* c = card(deskChannelId); if (c && c->state.confirmed && c->state.solo && actions.solo) actions.solo(deskChannelId, false); };
        fxTab.setComponentID("cabinet-fx-bank"); patchTab.setComponentID("cabinet-patch-bank");
        fxTab.setButtonText(juce::String::fromUTF8("插入效果"));
        patchTab.setTooltip(juce::String::fromUTF8("查看不能归入通道插入链的复杂接线机器，以及尚未连接的机器。保留实际接线。"));
        sendTab.setButtonText(juce::String::fromUTF8("发送")); sendTab.setComponentID("cabinet-send-bank");
        sendTab.onClick = [this] { rackMode = 3; layoutMixer(); repaint(); };
        insertAdd.setButtonText(juce::String::fromUTF8("+ 添加效果")); sendAdd.setButtonText(juce::String::fromUTF8("+ 添加发送"));
        insertAdd.setTitle(juce::String::fromUTF8("添加插入效果")); sendAdd.setTitle(juce::String::fromUTF8("添加发送"));
        insertAdd.setComponentID("cabinet-add-insert"); sendAdd.setComponentID("cabinet-add-send");
        fxTab.onClick = [this] { rackMode = 0; layoutMixer(); repaint(); };
        patchTab.onClick = [this] { showOtherMachinesMenu(); };
        chooseOutput.setComponentID("cabinet-choose-output");
        chooseOutput.setButtonText(juce::String::fromUTF8("选择输出去向…"));
        chooseOutput.setTitle(chooseOutput.getButtonText());
        chooseOutput.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        chooseOutput.setTooltip(juce::String::fromUTF8("选择此通道的立体声输出去向。标有「替换原线」的输入已有接线。取消会保留原状。"));
        chooseOutput.setDescription(chooseOutput.getTooltip());
        chooseOutput.firstEffect = true;
        chooseOutput.onClick = [this]
        {
            if (chooseOutput.isEnabled() && chooseOutput.isVisible()) chooseChannelJack(true);
        };
        insertAdd.onClick = [this]
        {
            if (!insertAdd.isEnabled() || !insertAdd.isVisible()) return;
            if (vacantChannelJack(false).isNotEmpty()) chooseChannelJack(false);
            else if (guidedInputSelected()) select("OUTPUT");
            else if (guidedRouteNeedsReview())
            {
                const auto* strip = projection.strip(deskChannelId);
                const auto sidechainOnly = strip ? strip->sidechainOnlyInsert : juce::String();
                if (sidechainOnly.isNotEmpty() && revealNode(sidechainOnly, NodeFraming::nearest)) return;
                juce::Component::SafePointer<SignalCabinet> safe(this);
                setMixerView(false);
                if (safe && !safe->isMixerView()) safe->setNodeOverview(true);
            }
            else if (showsRackDraftSlot())
            {
                if (actions.rackDraftReady()) actions.openRackDraft();
            }
            else if (actions.addInsert) actions.addInsert(deskChannelId);
        };
        for (size_t i = 0; i < starterEffects.size(); ++i)
        {
            const auto& effect = starterEffects[i];
            auto& key = starterKeys[i];
            setupStarter(key, effect);
            key.onClick = [this, i]
            {
                if (!starterKeys[i].isShowing() || !starterKeys[i].isEnabled() || !isEnabled()) return;
                chooseStarter(starterEffects[i].id, starterKeys[i].pointerRelease);
            };
            addChildComponent(key);
        }
        sendAdd.onClick = [this] { showSendMenu(); };
        deskPatchPanel.validate = [this](const auto& values) { return patchPanel.validate ? patchPanel.validate(values) : juce::String::fromUTF8("当前不可改接。"); };
        deskPatchPanel.onChange = [this](const auto& values) { const auto callback = patchPanel.onChange; if (callback) callback(values); };
        deskPatchPanel.onNotice = [this](const auto& text) { if (patchPanel.onNotice) patchPanel.onNotice(text); };
        patchBoard.draw = [this](juce::Graphics& g)
        {
            for (const auto& plate : apron.plates)
            {
                const auto block = plate.bounds.getIntersection(plate.clip).toNearestInt();
                g.setColour(hifi::muted.withAlpha(.4f)); g.drawVerticalLine(block.getX(),2.f,float(block.getBottom()));
                g.setColour(hifi::copper.withAlpha(.10f)); g.fillRect(block.withHeight(8));
            }
            patchBoard.drawLegends(g, apron.legends);
        };
        for (auto* b : {&nodes, &mixer, &addMachine, &addMachineOptions, &addChannel, &remove, &duplicate, &replace, &originalSize, &overviewButton, &arrange, &viewTools}) { addAndMakeVisible(b); b->setWantsKeyboardFocus(true); }
        viewTools.setComponentID("cabinet-view-tools");
        viewTools.setTooltip(juce::String::fromUTF8("按名称定位机器；视图子菜单保留原尺寸、机器信息（I）和整理机位。不改变接线与声音。"));
        viewTools.onClick = [this]
        {
            if (!mixerView) { showViewTools(); return; }
            // The two faces use different slot heights. Keep the machine at
            // the top of the viewport instead of reusing its old pixel index.
            juce::Component::SafePointer<Card> topMachine;
            const auto view = rackViewport.getViewArea();
            int offset = 0;
            for (const auto& id : rackIds)
                if (auto* row = card(id); row && row->isVisible() && row->getBounds().intersects(view))
                {
                    topMachine = row;
                    offset = juce::jmax(0, view.getY() - row->getY());
                    break;
                }
            if (mixerWiringVisible)
            {
                deskPatchPanel.cancel();
                if (rackMode != 3) rackMode = 0;
            }
            juce::Component::SafePointer<juce::Viewport> outer(findParentComponentOfClass<juce::Viewport>());
            const auto positionBeforeLayout = outer ? outer->getViewPositionY() : 0;
            const bool returningFromReveal = outer && outer.getComponent() == wiringScroll.viewport.getComponent()
                && positionBeforeLayout == wiringScroll.revealedY;
            mixerWiringVisible = !mixerWiringVisible;
            // The host may change the outer scroll range for the revealed
            // apron. Settle those bounds before restoring the insert anchor.
            const auto previousBounds = getLocalBounds();
            juce::Component::SafePointer<SignalCabinet> safe(this);
            if (const auto layout = onMixerWiringLayoutChanged) layout();
            if (!safe) return;
            if (getLocalBounds() == previousBounds) resized();
            if (topMachine && topMachine->isVisible() && topMachine->getParentComponent() == &rackBoard)
                rackViewport.setViewPosition(0, topMachine->getY() + juce::jmin(offset, topMachine->getHeight() - 1));
            if (!mixerWiringVisible)
            {
                if (outer && returningFromReveal)
                    outer->setViewPosition(outer->getViewPositionX(), wiringScroll.previousY);
                wiringScroll = {};
            }
            else if (outer)
            {
                if (auto* content = outer->getViewedComponent(); content && content->isParentOf(&patchViewport))
                {
                    revealMixerItem(*outer, content->getLocalArea(this, mixerWiringBounds()), true);
                    if (outer->getViewPositionY() != positionBeforeLayout)
                        wiringScroll = {outer, positionBeforeLayout, outer->getViewPositionY()};
                }
            }
        };
        overviewButton.setComponentID("cabinet-overview");
        overviewButton.setButtonText(juce::String::fromUTF8("查看全部"));
        overviewButton.setTooltip(juce::String::fromUTF8("0 切换全图和原视角，Home 查看全部，1 恢复原尺寸。"));
        overviewButton.onClick = [this] { showNodeOverview(true); };
        arrange.setComponentID("cabinet-arrange");
        arrange.setButtonText(juce::String::fromUTF8("整理机位"));
        arrange.setTooltip(juce::String::fromUTF8("按信号从输入到输出整理机器；只改机位，不改接线和声音。再次点击还原；手动移动后保留新布局。"));
        arrange.onClick = [this] { arrangeMachines(); };
        nodes.setButtonText(juce::String::fromUTF8("节点")); mixer.setButtonText(juce::String::fromUTF8("混音台")); addMachine.setButtonText(juce::String::fromUTF8("+ 在末尾添加效果"));
        addMachine.setConnectedEdges(juce::Button::ConnectedOnRight);
        addMachineOptions.setConnectedEdges(juce::Button::ConnectedOnLeft);
        addMachineOptions.setButtonText(juce::String::fromUTF8("▾"));
        addMachineOptions.setComponentID("cabinet-add-machine-options");
        addMachineOptions.setTitle(juce::String::fromUTF8("更多添加选项"));
        addMachineOptions.setTooltip(juce::String::fromUTF8("选择实际接线位置串联加入效果，或新建未接线机器。"));
        addChannel.setButtonText(juce::String::fromUTF8("+ 通道  ▾"));
        addChannel.setTooltip(juce::String::fromUTF8("串联通道直接接到主输出效果前。并联通道从输入分支，初始静音。空通道可自选输入和输出。")); remove.setButtonText(juce::String::fromUTF8("删除"));
        duplicate.setButtonText(juce::String::fromUTF8("复制机器")); duplicate.setComponentID("cabinet-duplicate-machine");
        duplicate.setTooltip(juce::String::fromUTF8("复制所选机器的当前调音，得到独立机器；副本先不接线。Ctrl+D。"));
        replace.setButtonText(juce::String::fromUTF8("更换机器…")); replace.setComponentID("cabinet-replace-machine");
        replace.setTooltip(juce::String::fromUTF8("在原插孔更换机器，保留接线、位置、输出微调和旁通；新机使用自身设置。"));
        nodes.setComponentID("cabinet-node-tab"); mixer.setComponentID("cabinet-mixer-tab");
        addMachine.setComponentID("cabinet-add-machine"); addChannel.setComponentID("cabinet-add-channel"); remove.setComponentID("cabinet-delete-machine");
        nodes.onClick = [this] { setMixerView(false); }; mixer.onClick = [this] { setMixerView(true); };
        addMachine.onClick = [this]
        {
            const auto* target = card("OUTPUT");
            if (!mixerView && creationEnabled && target && target->state.confirmed && actions.addInsert
                && actions.canInsert && actions.canInsert("OUTPUT", -1))
            { const auto callback = actions.addInsert; callback("OUTPUT"); }
        };
        addMachineOptions.onClick = [this] { showAdvancedAdd(); };
        addChannel.onClick = [this] { const auto callback = actions.addChannel; if (callback) callback(); };
        remove.onClick = [this] { removeSelection(); };
        duplicate.onClick = [this] { duplicateSelection(); };
        replace.onClick = [this] { replaceSelection(); };
        originalSize.setComponentID("cabinet-original-size");
        originalSize.setButtonText(juce::String::fromUTF8("恢复 100%"));
        originalSize.setTooltip(juce::String::fromUTF8("恢复画布原尺寸（1），保留当前接线和声音。"));
        originalSize.setVisible(false);
        originalSize.onClick = [this]
        {
            if (!originalSize.isVisible() || machineEditingContext || mixerView) return;
            if (originalSize.hasKeyboardFocus(false)) grabKeyboardFocus();
            setNodeOverview(false, true);
        };
        patchPanel.permitsHit = [this](juce::Point<float> point)
        {
            const auto pixel = point.toInt();
            if (!nodePresentationBody().contains(pixel)) return false;
            bool permitted = true;
            visitPatchOcclusions([&](juce::Rectangle<int> box) { if (box.contains(pixel)) permitted = false; });
            if (nodeChassisMask.containsPoint(pixel)) permitted = false;
            return permitted;
        };
        patchPanel.excludeControls = [this](juce::Graphics& g)
        {
            g.reduceClipRegion(nodePresentationBody());
            visitPatchOcclusions([&](juce::Rectangle<int> box) { g.excludeClipRegion(box); });
        };
        patchPanel.excludeChassis = [this](juce::Graphics& g)
        {
            for (auto face : nodeChassisMask) g.excludeClipRegion(face);
        };
        patchPanel.socketCovers = [this](const MonoPatchPanel::Socket& socket) -> const juce::RectangleList<int>*
        {
            const auto found = nodeSocketCovers.find(socket.machine);
            return found == nodeSocketCovers.end() || found->second.isEmpty() ? nullptr : &found->second;
        };
        patchPanel.clipCableAtRails = [this](juce::Graphics& g, MonoPatchPanel::RailClipState& saved, const MonoPatchPanel::Socket& from,
            juce::Point<float> start, const MonoPatchPanel::Socket* to, juce::Point<float> end,
            juce::Rectangle<float> inkBounds)
        {
            const auto scale = g.getInternalContext().getPhysicalPixelScaleFactor();
            const bool cullRails = std::isfinite(scale) && scale >= .0001f;
            if (cullRails) inkBounds = inkBounds.expanded(2.f / scale);
            const auto exposed = [this](const MonoPatchPanel::Socket& socket, juce::Point<float> point)
            {
                if (!socket.visible || !socket.presented) return false;
                const auto cover = nodeSocketCovers.find(socket.machine);
                return cover == nodeSocketCovers.end() || !cover->second.containsPoint(point.toInt());
            };
            const bool exposedFrom = exposed(from, start), exposedTo = to && exposed(*to, end);
            for (const auto* card : nodeJackRails)
            {
                const auto& owner = card->state.id;
                // The cord can leave its own visible plug. All other rails,
                // and the part of its own rail above the plug, cover it.
                const float exit = exposedFrom && owner == from.machine ? start.y
                    : exposedTo && owner == to->machine ? end.y : std::numeric_limits<float>::infinity();
                for (auto box : card->projectedJackRail)
                {
                    if (exit < float(box.getBottom()))
                        box = box.withHeight(juce::jmax(0, int(std::ceil(exit)) - box.getY()));
                    if (box.isEmpty() || (cullRails && !inkBounds.intersects(box.toFloat()))) continue;
                    if (!saved) saved.emplace(g);
                    g.excludeClipRegion(box);
                }
            }
        };
        patchPanel.onRevealSocket = [this](int i)
        {
            if (i >= 0 && size_t(i) < patchPanel.ports().size()) if (auto* c = card(patchPanel.ports()[size_t(i)].machine))
            {
                const auto socket = patchPanel.ports()[size_t(i)];
                stopNodeCamera(); select(c->state.id);
                if (isTerminal(c->state)) return;
                // Reveal the requested physical jack even when the user's
                // chosen zoom makes the complete chassis larger than the view.
                const auto point = (c->socket(socket.output, socket.channel, socket.port) + c->getPosition().toFloat()) * nodeScale;
                const auto box = juce::Rectangle<float>(point.x - 14, point.y - 14, 28, 46).expanded(8.f);
                auto p = nodeCameraPan;
                if (box.getX() < p.x) p.x = box.getX(); else if (box.getRight() > p.x + viewport.getWidth()) p.x = box.getRight() - viewport.getWidth();
                if (box.getY() < p.y) p.y = box.getY(); else if (box.getBottom() > p.y + viewport.getHeight()) p.y = box.getBottom() - viewport.getHeight();
                if (p != nodeCameraPan) presentNodeCamera(nodeScale, p);
            }
        };
        patchPanel.onPresentationStateChange = [this]
        {
            if (patchPanel.acceptsPointerDrag()) stopNodeCamera(false);
            else if (!isTimerRunning() && !cameraPanning) patchPanel.setNavigationPaintMode(false);
            nodeInputPresentationDirty = true;
            if (!mixerView && !layingOut && !configuringNodePresentation && !nodeSocketProjectionBusy && isShowing()) projectNodeSockets();
        };
        patchPanel.onPointerDragFrame = [this](juce::Point<float> point, float seconds)
        {
            if (mixerView || machineEditingContext || cameraPanning || moving || !isShowing()) return;
            const auto cursor = viewport.getLocalPoint(&patchPanel, point);
            const auto delta = nodeEdgePanVelocity(cursor) * seconds;
            if (delta == juce::Point<float>{}) return;
            const auto machines = nodeCameraContent();
            if (machines.isEmpty()) return;
            const auto content = (machines * nodeScale).expanded(56.f);
            const auto next = boundedEdgePan(delta, content.getPosition(),
                content.getBottomRight() - viewport.getLocalBounds().getBottomRight().toFloat());
            if (next == nodeCameraPan) return;
            nodeOverview = firstViewPending = firstViewEligible = false;
            presentNodeCamera(nodeScale, next, true);
            patchPanel.drag(point); // Resolve a newly revealed destination under the held plug.
        };
        setWantsKeyboardFocus(true);
    }
    ~SignalCabinet() override { chassisPan.stopTimer(); patchPanel.onPresentationStateChange=nullptr; cancelInsertDrag(); for (auto& c:cards) c->handle.cancelled=nullptr; stopTimer(); cameraVBlank.reset(); cancelCardRefinement(false); viewport.removeMouseListener(this); viewport.setViewedComponent(nullptr, false); rackViewport.setViewedComponent(nullptr, false); patchViewport.setViewedComponent(nullptr, false); }
    const std::vector<Endpoint>& endpoints() const noexcept { return model; }
    // Pure creation planning. Historical hidden IDs may still have coordinates
    // in the in-memory map; only the existing projection reserves hardware.
    std::optional<std::map<juce::String, juce::Point<int>>> positionsForNewEndpoints(const std::vector<Endpoint>& added) const
    {
        auto projected = model; auto reserved = positions;
        std::map<juce::String, juce::Point<int>> result;
        for (const auto& endpoint : added)
        {
            if (endpoint.id.isEmpty() || isTerminal(endpoint) || card(endpoint.id)
                || std::count_if(added.begin(), added.end(), [&](const auto& e) { return e.id == endpoint.id; }) != 1) return {};
            reserved.erase(endpoint.id); projected.push_back(endpoint);
        }
        // Reserve every safe historical site before assigning an unplaced
        // companion such as the newly revealed global summing machine.
        for (const auto& endpoint : added)
            if (const auto point = vacantNodePosition(endpoint, projected, reserved, true))
                result[endpoint.id] = reserved[endpoint.id] = *point;
        for (const auto& endpoint : added) if (!result.count(endpoint.id))
        {
            const auto point = vacantNodePosition(endpoint, projected, reserved);
            if (!point) return {};
            result[endpoint.id] = reserved[endpoint.id] = *point;
        }
        return result;
    }
    // Only the successful serial-insert producer calls this. A projected
    // default belongs to the GUI until the ordinary layout save; loading a
    // session or refreshing controls must never infer a new insertion.
    bool placeFreshInsert(const juce::String& id, const juce::String& previous, const juce::String& anchor, int inputPort)
    {
        const auto find = [&](const juce::String& key) -> const Endpoint*
        { for (const auto& e : model) if (e.id == key) return &e; return nullptr; };
        const auto* added = find(id); const auto* from = find(previous); const auto* to = find(anchor);
        if (!added || !from || !to || id == previous || id == anchor || previous == anchor
            || added->kind != PatchGraph::Kind::processor || added->slot < 0 || !added->editable || added->positioned
            || added->repairable || added->offlineExcluded) return false;
        juce::String actual; int port = -1;
        if (DeskProjection::inputChannels(leads, id, actual, port) != 3 || actual != previous || port != 0
            || DeskProjection::inputChannels(leads, anchor, actual, port) != 3 || actual != id || port != inputPort) return false;
        int outgoing = 0;
        for (const auto& edge : leads) if (edge.source == id) ++outgoing;
        if (outgoing != 2) return false;
        const auto width = [](const Endpoint& e) { return e.inputPorts > 1 ? 310 : 228; };
        juce::Point<int> candidates[3]; int count = 0;
        const auto around = [&](int x, int y)
        { candidates[count++] = {x, y}; candidates[count++] = {x, y - 285}; candidates[count++] = {x, y + 285}; };
        const auto p = positions.find(previous), a = positions.find(anchor);
        if (!isTerminal(*from) && !isTerminal(*to) && p != positions.end() && a != positions.end())
        {
            const int left = p->second.x + width(*from), right = a->second.x;
            const int x = (left + right - width(*added)) / 2;
            if (right - left >= width(*added) + 24) candidates[count++] = {x, p->second.y};
            candidates[count++] = {x, juce::jmin(p->second.y, a->second.y) - 285};
            candidates[count++] = {x, juce::jmax(p->second.y, a->second.y) + 285};
        }
        else if (!isTerminal(*from) && p != positions.end()) around(p->second.x + width(*from) + 72, p->second.y);
        else if (!isTerminal(*to) && a != positions.end()) around(a->second.x - width(*added) - 72, a->second.y);
        // Fixed side rails have no world-space chassis. Their legacy saved
        // XY must not displace an otherwise vacant nearby processor site.
        const auto site = positions.find(id); if (site == positions.end()) return false;
        for (int i = 0; i < count; ++i) if (nodePositionVacant(*added, model, positions, candidates[i], true))
        {
            const auto fallback = site->second; site->second = candidates[i];
            try { layoutCards(); }
            catch (...)
            {
                site->second = fallback;
                // A layout can fail after moving the chassis but before
                // rebuilding sockets. Reconcile geometry as well as its XY.
                try { layoutCards(); } catch (...) {}
                return false;
            }
            return true;
        }
        return false; // Keep the existing grid default when the local sites are full.
    }
    Card* card(const juce::String& id) const { for (const auto& c : cards) if (c->state.id == id) return c.get(); return nullptr; }
    void setSendMetadata(const juce::var& value) { sendMetadata = value.isObject() ? value.clone() : juce::var(); }
    void configure(std::vector<Endpoint> endpoints, std::vector<MonoPatchPanel::Cable> cables,
                   bool canWire, bool canCreate, bool routeKnown = true)
    {
        const juce::ScopedValueSetter<bool> configuring(configuringNodePresentation, true);
        const bool sameAdmission=configurationReady && creationEnabled==canCreate && configuredWiring==canWire
            && connectionsKnown == routeKnown;
        connectionsKnown = routeKnown;
        creationEnabled = canCreate;
        patchPanel.onInsertBefore = nullptr;
        if (canCreate && actions.addInsertAtSocket && actions.canInsert)
            patchPanel.onInsertBefore = [this](const juce::String& id, int port)
            {
                const auto callback = actions.addInsertAtSocket;
                if (creationEnabled && callback && actions.canInsert && actions.canInsert(id, port)) callback(id, port);
            };
        const bool wiringChanged = leads != cables;
        bool identical = endpoints.size() == cards.size();
        for (const auto& e : endpoints) if (!card(e.id)) identical = false;
        if (wiringChanged || !identical) cancelInsertDrag();
        // A completed first/explicit framing is a camera choice, not an
        // instruction to shrink the graph after every accepted graph edit.
        if (!cards.empty() && !firstViewEligible && (wiringChanged || !identical)) holdNodeCamera();
        if (wiringChanged || !identical) ++wiringRevision;
        // Send roles never establish routing. The actual mono edges must prove
        // a dedicated complete stereo branch between two mixer endpoints.
        for (auto& e : endpoints) { e.sendLevel = false; e.sendSource.clear(); e.sendDestination.clear(); }
        const auto* sendRecords = sendMetadata.getDynamicObject();
        const bool hasSends = sendRecords && sendRecords->getProperties().size() != 0;
        const bool checkResidentInputs = hasSends && std::any_of(endpoints.begin(), endpoints.end(), [](const auto& e)
            { return e.kind == PatchGraph::Kind::mixer && e.lane >= 0 && e.inputEndpoint.isNotEmpty() && e.inputEndpoint != e.id; });
        // Prove resident inputs against the undecorated graph. A recognized SEND
        // must not change another SEND's proof by changing insert traversal.
        const auto inputProjection = checkResidentInputs
            ? std::optional{DeskProjection::derive(endpoints, cables)} : std::nullopt;
        for (auto& e : endpoints)
        {
            if (e.kind != PatchGraph::Kind::processor || !hasSends) continue;
            const auto role = sendMetadata[juce::Identifier(e.id)];
            if (role["type"].toString() != "trimSend" || !role["source"].isString() || !role["destination"].isString()) continue;
            const auto source = role["source"].toString(), destination = role["destination"].toString();
            bool fromStrip = false, toStrip = false; juce::String destinationName = destination, receiver = destination;
            int incoming = 0, outgoing = 0, maskIn = 0, maskOut = 0, port = -1; bool valid = true;
            for (const auto& other : endpoints)
            {
                if (other.id == source) fromStrip = other.kind == PatchGraph::Kind::mixer && other.lane >= 0;
                if (other.id == destination)
                {
                    toStrip = other.kind == PatchGraph::Kind::mixer && other.lane >= 0; destinationName = other.name;
                    if (other.inputEndpoint.isNotEmpty()) receiver = other.inputEndpoint;
                }
            }
            if (receiver != destination)
            {
                bool realInput = false;
                for (const auto& other : endpoints) realInput |= other.id == receiver && other.kind == PatchGraph::Kind::mixer
                    && other.lane == -2 && other.slot == -1 && other.inputPorts == 8;
                const auto* strip = inputProjection ? inputProjection->strip(destination) : nullptr;
                toStrip &= realInput && strip && strip->inputEndpoint == receiver;
            }
            for (const auto& edge : cables)
            {
                if (edge.destination == e.id) { ++incoming; valid &= edge.source == source && edge.sourceChannel == edge.destinationChannel && edge.inputPort == 0; maskIn |= 1 << edge.sourceChannel; }
                if (edge.source == e.id) { ++outgoing; valid &= edge.destination == receiver && edge.sourceChannel == edge.destinationChannel && (port < 0 || port == edge.inputPort); port = edge.inputPort; maskOut |= 1 << edge.sourceChannel; }
            }
            if (fromStrip && toStrip && valid && incoming == 2 && outgoing == 2 && maskIn == 3 && maskOut == 3)
            { e.sendLevel = true; e.sendSource = source; e.sendDestination = destination; e.name = juce::String::fromUTF8("发送 → ") + destinationName; }
        }
        // Compare the complete derived presentation, including SEND roles.
        // Only control values and meter observations may differ. New fields
        // participate in default equality and therefore block this shortcut.
        bool valuesOnly=sameAdmission && identical && !wiringChanged && !moving && !insertDrag.active && endpoints.size()==model.size();
        for(size_t i=0;valuesOnly && i<endpoints.size();++i)
        {
            const auto& endpoint=endpoints[i];const auto placed=positions.find(endpoint.id);
            // Only insert rows acquire a second utility line. Crossing
            // 0 dB at a channel fader or fixed end cannot move its neighbours.
            const bool variableRow = endpoint.slot >= 0 || endpoint.kind == PatchGraph::Kind::processor;
            valuesOnly=model[i].sameLayout(endpoint)
                && (!variableRow || model[i].adjustedUtilities()==endpoint.adjustedUtilities())
                && (!endpoint.positioned || (placed!=positions.end() && placed->second==endpoint.position));
        }
        if(valuesOnly)
        {
            bool bypassChanged = false;
            model=std::move(endpoints);
            for(const auto& endpoint:model)if(auto* c=card(endpoint.id))
            {
                if(c->state.sameControls(endpoint) && c->controlsMatch(endpoint))
                {
                    const bool newMeter=c->state.meterRevision!=endpoint.meterRevision || c->state.peak!=endpoint.peak
                        || c->state.meterSubscale!=endpoint.meterSubscale
                        || c->state.confirmed!=endpoint.confirmed || c->state.meterAvailable!=endpoint.meterAvailable;
                    if(newMeter || !endpoint.confirmed || !endpoint.meterAvailable)
                        c->updateSignalMeter(endpoint.peak, endpoint.confirmed && endpoint.meterAvailable, endpoint.meterRevision, endpoint.meterSubscale);
                }
                else
                {
                    bypassChanged |= c->state.bypass != endpoint.bypass;
                    if (!c->updateActionState(endpoint) && !c->updateStripValues(endpoint)) c->update(endpoint);
                }
            }
            if(mixerView)refreshDeskControls();
            if (bypassChanged && showsDirectSignalPath()) repaint(inspector.withHeight(32));
            // The map represents the camera, selection and plate geometry.
            // None changed in this value-only branch.
            refreshSelection(false);
            if(!mixerView && nodeInformationOpen)repaint(inspector);
            return;
        }
        cancelCardRefinement(false);configurationReady=true;configuredWiring=canWire;
        model = std::move(endpoints); leads = std::move(cables);
        nodeInputPresentationDirty = true;
        projection = DeskProjection::derive(model, leads);
        if (!identical || wiringChanged) arrangementBefore.clear();
        if (!identical)
        {
            cancelMove();
            if (!mixerView) rememberNodeLayers();
            patchPanel.cancel();
            nodeJackRails.clear();
            nodeSocketCovers.clear();
            cards.clear();
        }
        // Reserve saved and retained positions before placing new machines;
        // inserting into the endpoint list must not cover an existing channel.
        for (const auto& e : model)
        {
            if (e.positioned && (!moving || movingId != e.id)) positions[e.id] = e.position;
            else if (!positions.count(e.id) && e.kind == PatchGraph::Kind::source) positions[e.id] = {36, 48};
            else if (!positions.count(e.id) && e.kind == PatchGraph::Kind::sink) positions[e.id] = {500, 48};
        }
        for (auto& e : model)
        {
            if (!positions.count(e.id)) positions[e.id] = vacantNodePosition(e, model, positions).value_or(juce::Point<int>{16384, 16384});
            if (!identical) { auto c = std::make_unique<Card>(*this, e); workspace.addAndMakeVisible(*c); cards.push_back(std::move(c)); }
        }
        if (identical) for (const auto& e : model) if (auto* c = card(e.id)) c->update(e);
        // Names/ownership change only on this full projection. Equal value or
        // meter ACKs and every camera frame retain the already derived label.
        for (auto& c : cards) c->patchDisplayName = locatorMachineName(c->state);
        if (!card(selectedId))
        {
            const auto output = std::find_if(model.begin(), model.end(), [](const auto& endpoint) { return endpoint.kind == PatchGraph::Kind::sink; });
            selectedId = output != model.end() ? output->id : model.empty() ? juce::String() : model.front().id;
        }
        if (!isDeskChannel(deskChannelId))
        {
            deskChannelId = projection.output.id;
            if (projection.output.inserts.empty())
            {
                const auto occupied = std::find_if(projection.strips.begin(), projection.strips.end(),
                    [](const auto& strip) { return !strip.complex && !strip.inserts.empty(); });
                if (occupied != projection.strips.end()) deskChannelId = occupied->id;
            }
        }
        patchPanel.setEnabled(canWire); addMachineOptions.setEnabled(canCreate && bool(actions.addMachine)); addChannel.setEnabled(canCreate && bool(actions.addChannel));
        deskPatchPanel.setEnabled(canWire); insertAdd.setEnabled(canCreate && bool(actions.addInsert)); sendAdd.setEnabled(canCreate && bool(actions.send));
        duplicate.setVisible(bool(actions.duplicate));
        replace.setVisible(bool(actions.replace));
        layoutToolbar();
        refreshSelection(); layoutCards();
    }
    bool isMixerView() const noexcept { return mixerView; }
    bool hasRackDelay() const
    {
        return mixerView && connectionsKnown && !machineEditingContext && findEffect.isEnabled()
            && std::any_of(cards.begin(), cards.end(), [](const auto& c)
                { return isSearchableEffect(c->state) && hasDelayReport(c->state); });
    }
    bool supportsLiveTiming() const
    {
        return connectionsKnown && !machineEditingContext && bool(actions.readDelays);
    }
    bool showDelaySearch(juce::Component& anchor)
    {
        return isShowing() && anchor.isShowing() && anchor.isEnabled() && (hasRackDelay() || supportsLiveTiming())
            && showMachineSearch(&anchor);
    }
    int wiringFooterHeight() const noexcept
    { return wiringToolsInHeader ? 0 : mixerWiringControlsHeight; }
    int minimumMixerContentHeight() const noexcept
    { return minimumMixerHeight + (mixerWiringVisible ? wiringFooterHeight() : -mixerApronAllowance); }
    juce::Rectangle<int> mixerWiringBounds() const noexcept
    { return patchViewport.getBounds().withHeight(patchViewport.getHeight() + wiringFooterHeight()); }
    bool hasSimpleMixerPresentation() const noexcept { return mixerView && !mixerWiringVisible; }
    bool canToggleRackWiring() const noexcept
    { return mixerView && !machineEditingContext && !usesSingleChannelFace(); }
    void toggleRackWiring() { if (canToggleRackWiring()) viewTools.onClick(); }
    bool isGuidedDesk() const noexcept { return hasSimpleMixerPresentation() && !machineEditingContext; }
    bool usesRackLabels() const noexcept
    { return mixerView && !machineEditingContext && (workspaceNavigationExternal || !mixerWiringVisible); }
    bool isGuidedEffectsRack() const noexcept { return isGuidedDesk() && rackMode == 0; }
    bool usesSingleChannelFace() const noexcept
    {
        return (workspaceNavigationExternal && actions.addParallelChannel && actions.parallelChannelBlockReason
            && showsDirectSignalPath()) || (showsDirectSignalPath() && showsRackDraftSlot());
    }
    bool showsDirectSignalPath() const noexcept
    {
        return isGuidedEffectsRack() && deskChannelId == "OUTPUT" && projection.output.channels == 3 && !projection.output.complex
            && projection.strips.empty() && projection.external.empty() && projection.waiting.empty();
    }
    // A single straight stereo path needs just one heading over its slots.
    // Only a verified stereo through path may use the empty version of this face.
    bool listeningStack() const noexcept
    {
        return listeningStackRequested && workspaceNavigationExternal && usesSingleChannelFace() && !validSendReturn()
            && (!projection.output.inserts.empty() || (actions.addStarterEffect && isStereoPassThrough()));
    }
    // In the daily editor, Actions already owns parallel creation.
    // Keep the separate bar whenever the bank needs off-screen navigation.
    bool joinedFaders() const noexcept
    {
        return listeningStackRequested && workspaceNavigationExternal && !stackTools && bankFits
            && actions.addChannelStarter && isGuidedDesk() && (rackMode == 0 || rackMode == 3);
    }
    bool insideDesk() const noexcept { return listeningStack() || joinedFaders(); }
    void setListeningStack(bool requested, bool tools = false)
    {
        if (listeningStackRequested == requested && stackTools == tools) return;
        const bool was = insideDesk();
        listeningStackRequested = requested;
        stackTools = tools;
        if (was != insideDesk()) { resized(); repaint(); }
        else if (was) { refreshDeskControls(); repaint(inspector.withHeight(34)); }
    }
    juce::String directSignalCaption(int width) const
    {
        if (rackIds.empty()) return juce::String::fromUTF8("直通");
        int off = 0;
        for (const auto& id : rackIds)
            if (const auto* slot = card(id); slot && slot->state.confirmed && slot->state.bypassAvailable
                && slot->state.bypass && !slot->state.repairable && !slot->state.offlineExcluded) ++off;
        const auto count = juce::String(int(rackIds.size()));
        if (off)
        {
            const auto status = juce::String(off) + juce::String::fromUTF8(" 台已关闭");
            if (width < 150) return status;
            return count + juce::String::fromUTF8(" 台 · ") + status;
        }
        return count + juce::String::fromUTF8(listeningStack() ? " 台" : rackIds.size() > 1 ? " 台串联" : " 台效果");
    }
    bool fitsDirectSignalDisplay(int width) const noexcept
    {
        constexpr int displayWidth = 224;
        constexpr int margins = 16;
        constexpr int selectorAndGap = 244;
        return showsDirectSignalPath()
            && width >= displayWidth + margins + (usesSingleChannelFace() ? 0 : selectorAndGap);
    }
    static bool isStereoPassThrough(size_t endpointCount, const auto& edges) noexcept
    {
        if (endpointCount != 2 || edges.size() != 2) return false;
        const auto direct = [&](int channel)
        {
            return std::any_of(edges.begin(), edges.end(), [channel](const auto& edge)
            {
                return edge.source == "INPUT" && edge.destination == "OUTPUT" && edge.sourceChannel == channel
                    && edge.destinationChannel == channel && edge.inputPort == 0;
            });
        };
        return direct(0) && direct(1);
    }
    bool isStereoPassThrough() const noexcept { return isStereoPassThrough(model.size(), leads); }
    bool hasGuidedRackInsertionTarget() const noexcept
    {
        return isGuidedEffectsRack() && hasMixerAppendTarget(deskChannelId);
    }
    bool hasMixerAppendTarget(const juce::String& id) const noexcept
    {
        const auto* strip = projection.strip(id);
        const auto* channel = card(id);
        if (!strip || strip->complex || strip->channels != 3 || !channel || !channel->state.confirmed) return false;
        if (strip->id == "OUTPUT")
        {
            // An upstream fader or SUM still leaves an unambiguous point for
            // a serial insert immediately before the physical output fader.
            juce::String source;
            int port = -1;
            return DeskProjection::inputChannels(leads, strip->id, source, port) == 3 && port == 0;
        }
        return strip->main && !strip->bus;
    }
    bool showsRackDraftSlot() const noexcept
    {
        return workspaceNavigationExternal && actions.openRackDraft && actions.rackDraftReady && hasGuidedRackInsertionTarget();
    }
    void chooseStarter(const char* id, std::optional<MachineOpeningPointer> opening)
    {
        if (showsChannelStarters())
        {
            const auto channel = deskChannelId;
            const auto add = actions.addChannelStarter;
            add(channel, id, opening);
            return;
        }
        if (!showsStarterEffects()) return;
        const auto add = actions.addStarterEffect;
        add(id, opening);
    }
    bool showsStarterEffects() const
    {
        return actions.addStarterEffect && usesSingleChannelFace() && isStereoPassThrough()
            && rackBayBounds.getWidth() >= 340 && rackBayBounds.getHeight() >= 152;
    }
    bool showsChannelStarters() const
    {
        // The live desk owns its draft hand-off. Only an editable, connected
        // stereo fader may offer a local insertion in this empty bay.
        if (!workspaceNavigationExternal || !creationEnabled || !actions.addChannelStarter
            || !actions.addInsert || deskChannelId == "OUTPUT" || !hasGuidedRackInsertionTarget()
            || showsRackDraftSlot() || validSendReturn()
            || rackBayBounds.getWidth() < 340 || rackBayBounds.getHeight() < 152) return false;
        const auto* strip = projection.strip(deskChannelId);
        const auto* lane = card(deskChannelId);
        return strip && strip->inserts.empty() && lane && lane->state.lane >= 0
            && vacantChannelJack(false).isEmpty() && vacantChannelJack(true).isEmpty();
    }
    bool hasInlineEffectChoices() const { return showsStarterEffects() || showsChannelStarters(); }
    void focusChannelStarters(const juce::String& id)
    {
        auto& first = shownStarters().front();
        if (id == deskChannelId && showsChannelStarters() && first.isShowing() && first.isEnabled())
            first.grabKeyboardFocus();
    }
    void setQuickOutputAppend(bool available)
    {
        if (quickOutputAppend == available) return;
        quickOutputAppend = available;
        if (mixerView) refreshDeskControls();
    }
    juce::Rectangle<int> listeningTitleArea() const
    {
        const int end = parallelEffect.isVisible() ? parallelEffect.getX()
                      : findEffect.isVisible() ? findEffect.getX() : inspector.getRight();
        return {inspector.getX() + 12, inspector.getY() + 3, juce::jmax(0, end - inspector.getX() - 20), 26};
    }

    // The desktop owns the actions. Reserve one physical space in the
    // rack above the effects, never over a card, search or parallel key.
    juce::Rectangle<int> firstModeBounds() const
    {
        if (!firstModeShown || !listeningStack() || !showsStarterEffects()) return {};
        auto title = listeningTitleArea();
        if (title.getWidth() < 364) return {};
        return title.removeFromRight(juce::jmin(238, (title.getWidth() - 164) & ~1)).expanded(0, 3);
    }

    void setFirstEffectListening(bool live, const juce::String& blocked = {}, bool shown = false)
    {
        if (listenOnFirstClick == live && blocked == firstEffectBlock && firstModeShown == shown) return;
        firstModeShown = shown;
        listenOnFirstClick = live;
        firstEffectBlock = blocked;
        const auto hint = juce::String::fromUTF8(live ? "添加并试听，可撤销。切换时可能短暂静音。" : "先在草稿中调节，应用后试听。");
        for (size_t i = 0; i < starterKeys.size(); ++i)
        {
            auto& key = starterKeys[i];
            if (showsRackDraftSlot()) key.setEnabled(blocked.isEmpty() && actions.rackDraftReady());
            key.setTooltip(juce::String::fromUTF8(starterEffects[i].purpose) + juce::String::fromUTF8("。")
                + (blocked.isNotEmpty() ? blocked : hint));
            key.setDescription(key.getTooltip());
        }
        repaint(0, 0, getWidth(), 43);
    }
    bool guidedInputSelected() const
    {
        const auto* selected = card(deskChannelId);
        return isGuidedEffectsRack() && selected && selected->state.kind == PatchGraph::Kind::source
            && card("OUTPUT");
    }
    // A vacant insert slot can help wire the channel, but never create
    // a feed without an explicit choice in the normal stereo patch menu.
    juce::String vacantChannelJack(bool output) const
    {
        if (!mixerView || machineEditingContext || rackMode != 0 || !creationEnabled || !connectionsKnown
            || !configuredWiring || !patchPanel.onChange || !patchPanel.validate || !actions.addInsert
            || !deskPatchPanel.isEnabled() || !isEnabled()) return {};
        const auto* owner = card(deskChannelId);
        const auto* strip = projection.strip(deskChannelId);
        if (!owner || owner->state.kind != PatchGraph::Kind::mixer || owner->state.lane < 0
            || !owner->state.confirmed || owner->state.repairable || owner->state.offlineExcluded
            || !strip || strip->complex) return {};
        if (output)
        {
            // Even a single custom lead, a send or a side-chain owns this
            // outlet. Never present a still-connected bus as a vacant jack.
            if (!strip->hasInput || strip->channels != 3 || std::any_of(leads.begin(), leads.end(),
                [&](const auto& edge) { return edge.source == strip->id; })) return {};
            return strip->id;
        }
        if (!strip->inserts.empty() || strip->hasInput) return {};
        return strip->inputEndpoint.isNotEmpty() ? strip->inputEndpoint : strip->id;
    }
    std::vector<MonoPatchPanel::ChannelJack> channelJackChoices(bool output) const
    {
        std::vector<MonoPatchPanel::ChannelJack> result;
        const auto add = [&](const DeskProjection::Strip& strip, juce::String name)
        {
            if (strip.id == deskChannelId) return;
            if (!output) { result.push_back({strip.id, name}); return; }
            // Enter ahead of all inserts. Offering the physical OUTPUT as
            // well would let a first-time user silently bypass the chain.
            // A folded mono chain still has a mono tail. Rewiring its head
            // as a stereo pair would lose the other side after the insert.
            if (strip.complex || (!strip.inserts.empty() && strip.channels != 3)) return;
            if (!strip.inserts.empty()) name += juce::String::fromUTF8(" · 保留效果");
            if (strip.inputEndpoint.isNotEmpty()) result.push_back({strip.inputEndpoint, name, true});
            else result.push_back({strip.inserts.empty() ? strip.id : strip.inserts.front(), name,
                strip.inserts.empty() && strip.id != "OUTPUT"});
        };
        if (output) add(projection.output, juce::String::fromUTF8("主输出"));
        else result.push_back({"INPUT", juce::String::fromUTF8("系统输入")});
        // Use the order of the physical faders, even after a reorder. A
        // channel can have the same name as another or a fixed terminal.
        int number = 0;
        for (const auto& c : cards)
        {
            if (c->state.kind != PatchGraph::Kind::mixer || c->state.lane < 0) continue;
            ++number;
            if (!c->state.confirmed || c->state.offlineExcluded || c->state.repairable) continue;
            if (const auto* strip = projection.strip(c->state.id))
                add(*strip, juce::String(number).paddedLeft('0', 2) + "  " + c->deskFaceName());
        }
        return result;
    }
    void chooseChannelJack(bool output)
    {
        const auto jack = vacantChannelJack(output);
        if (jack.isEmpty()) return;
        const auto owner = deskChannelId;
        const auto revision = wiringRevision;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        if (!mixerWiringVisible) toggleRackWiring();
        const auto current = [&] { return safe && revision == wiringRevision && owner == deskChannelId
            && vacantChannelJack(output) == jack; };
        if (!current()) return;
        if (mixerWiringVisible && revealDeskEndpoint(owner) && current()
            && deskPatchPanel.openVacantStereoJack(jack, output, channelJackChoices(output))) return;
        if (current() && patchPanel.onNotice)
            patchPanel.onNotice(juce::String::fromUTF8(output ? "请在通道下方的输出插孔选择去向。" : "请在通道下方的输入插孔选择来源。"));
    }
    bool guidedRouteNeedsReview() const noexcept
    {
        const auto* strip = projection.strip(deskChannelId);
        return isGuidedEffectsRack() && strip && (strip->complex || strip->channels == 1 || strip->channels == 2);
    }
    void setMachineEditingContext(bool value, const juce::String& machine = {})
    {
        const auto current = value ? machine : juce::String();
        if (machineEditingContext == value && editingMachineId == current) return;
        const bool changedContext = machineEditingContext != value;
        const bool wasShort = shortMixerPreview();
        if (!changedContext && value && current.isNotEmpty() && editingMachineId.isNotEmpty())
        {
            // Switching between two mounted editors only changes their action
            // keys and accessible names. Entering, leaving and Room still set
            // up every face, because those transitions change its controls.
            const auto previous = std::exchange(editingMachineId, current);
            for (const auto& id : {previous, current})
                if (auto* row = card(id))
                {
                    row->refreshEditorAction();
                    row->edit.repaint();
                }
            return;
        }
        if (!changedContext && value && mixerView && !mixerWiringVisible
            && editingMachineId.isEmpty() && current.isNotEmpty() && card(current))
        {
            // A mounted read-only preview just acquired its editor. Only
            // navigable rows gain an action key. The strip name screens
            // acquire an arrow, but their faders and settings stay put.
            editingMachineId = current;
            for (auto& row : cards)
            {
                row->refreshEditorAction();
                if (row->edit.previewNavigation)
                {
                    row->resized();
                    row->repaint();
                }
                else if (isPreviewChannel(*row))
                    row->repaint(row->deskNameBox().expanded(5, 4));
            }
            return;
        }
        if (changedContext)
        {
            rackViewport.stopWheelMotion();
            if (value) contextPreferredScale = nodeOverview ? 1.f : nodeScale;
            contextCameraAdjusted = false;
        }
        const bool wasStack = insideDesk();
        machineEditingContext = value; editingMachineId = current;
        layoutOverviewKeys();
        for (auto& machineCard : cards)
        {
            machineCard->refreshEditorAction();
            // Room may replace the machine editor without changing the bool.
            // Reconcile visibility as well as labels, without touching state.
            machineCard->resized(); machineCard->repaint();
        }
        if (mixerView)
        {
            if (changedContext)
            {
                if (wasShort != shortMixerPreview() || wasStack != insideDesk()) layoutMixer();
                else { layoutToolbar(); layoutMixerRackViewport(); }
            }
            refreshDeskControls();
        }
        refreshSelection();
    }
    // Embedded owners provide the persistent navigation; standalone cabinets
    // retain their local tabs. This changes presentation only.
    void setWorkspaceNavigationExternal(bool value)
    { if (workspaceNavigationExternal != value) { workspaceNavigationExternal = value; resized(); } }
    // The logical board stays intact, but its view must match what the drawer
    // actually exposes. Empty restores normal geometry before camera restore.
    void setNodeVisibleContext(juce::Rectangle<int> visible)
    {
        if (nodeVisibleContext == visible) return;
        const auto previous = nodeVisibleContext;
        const bool wasShort = shortMixerPreview();
        nodeVisibleContext = visible;
        if (mixerView)
        {
            const bool compact = shortMixerPreview();
            const int previousHeight = rackViewport.getHeight();
            if (wasShort != compact) layoutMixer();
            else layoutMixerRackViewport();
            // Follow the accepted slot on a split change. A steady layout
            // must not undo a user's later scroll to another machine.
            if ((compact || wasShort) && (compact != wasShort || previousHeight != rackViewport.getHeight()))
                if (auto* row = card(editingMachineId); row && row->isVisible() && row->getParentComponent() == &rackBoard)
                    revealMixerItem(rackViewport, row->getBounds(), true);
            // The gain strip stays in place while the inserts change from
            // one row to two. Only partial nameplates need to be regenerated.
            for (const auto& c : cards)
            {
                if (c->face != Card::Face::input && c->face != Card::Face::strip && c->face != Card::Face::output) continue;
                if (!machineEditingContext) { c->repaint(); continue; }
                if (compact || wasShort)
                {
                    const auto panes = c->deskNameBox().getUnion(c->previewSettings.getBounds());
                    auto oldExposure = c->getLocalArea(this, previous);
                    if (wasShort && c->face == Card::Face::strip)
                        oldExposure = oldExposure.getIntersection(c->getLocalArea(&viewport, viewport.getLocalBounds()));
                    if ((compact && !c->previewDeskExposure().contains(panes)) || (wasShort && !oldExposure.contains(panes)))
                    { c->repaint(); continue; }
                }
                // Recompose the meter and the fully exposed route legend
                // over the warm plate. Never invalidate the fixed readout.
                const auto region = c->getLocalBounds().withTrimmedTop(Card::previewMeterTop);
                if (!c->refreshStripLights(region)) c->repaint(region);
            }
            return;
        }
        reflowNodeViewport(true); layoutNodeTerminals(); projectNodeSockets();
    }
    bool contextCameraWasAdjusted() const noexcept { return contextCameraAdjusted; }
    void fitAdjustedContextMachineOnResize(const juce::String& id)
    {
        if (!contextCameraAdjusted || nodeOverview) return;
        const auto* target = card(id);
        if (!target) return;
        const auto ink = nodeMachineInkBounds(*target, nodeScale);
        if (ink.getWidth() > viewport.getWidth() - 16.f || ink.getHeight() > viewport.getHeight() - 16.f
            || nodeScale + .001f < contextPreferredScale)
            revealContextMachine(id, true);
    }
    bool revealContextMachine(const juce::String& id, bool restorePreferredScale = false)
    {
        auto* target = card(id);
        if (mixerView || nodeVisibleContext.isEmpty() || moving || !target || isTerminal(target->state)
            || target->getParentComponent() != &workspace || viewport.getWidth() <= 0 || viewport.getHeight() <= 0) return false;
        stopNodeCamera(); endCameraPan(false);
        const auto inkAt = [&](float scale) { return nodeMachineInkBounds(*target, scale); };
        const float width = juce::jmax(1.f, viewport.getWidth() - 16.f), height = juce::jmax(1.f, viewport.getHeight() - 16.f);
        const auto fits = [&](float scale) { const auto ink = inkAt(scale); return ink.getWidth() <= width && ink.getHeight() <= height; };
        if (contextCameraAdjusted && !restorePreferredScale && fits(nodeScale))
        {
            // Browsing from a manually framed view only moves far enough to
            // include the selected chassis and its plugs at the current zoom.
            const auto box = inkAt(nodeScale).expanded(8.f);
            const auto horizontal = juce::jlimit(box.getRight() - float(viewport.getWidth()), box.getX(), nodeCameraPan.x);
            const auto vertical = juce::jlimit(box.getBottom() - float(viewport.getHeight()), box.getY(), nodeCameraPan.y);
            const juce::Point<float> origin(horizontal, vertical);
            if (origin != nodeCameraPan) presentNodeCamera(nodeScale, origin);
            return true;
        }
        nodeOverview = false;
        // A fit for a shallow drawer is temporary. Later layouts and machine
        // changes can use the preferred zoom when the visible area allows it.
        float scale = machineEditingContext ? contextPreferredScale : nodeScale;
        if (!fits(scale))
        {
            float low = .01f, high = scale;
            for (int step = 0; step < 16; ++step)
            { const float middle = (low + high) * .5f; if (fits(middle)) low = middle; else high = middle; }
            scale = low;
        }
        // Centre the physical jack/plug hull too, not just the scaled shell.
        applyNodeCamera(scale, inkAt(scale).getCentre() / scale, cameraCentre());
        repaint(viewport.getBounds()); return true;
    }
    juce::String selectedMixerChannel() const { return deskChannelId; }
    bool isNodeOverview() const noexcept { return nodeOverview; }
    static constexpr float locatorScale = .24f;
    // Below 40% a normal machine is less than 90 px wide. Offer a
    // screen-sized name without changing first framing or jack legends.
    static constexpr float overviewKeyScale = .40f;
    bool tinyNodeOverview() const noexcept { return nodeOverview && nodeScale < locatorScale; }
    float nodeViewScale() const noexcept { return nodeScale; }
    bool nodeCameraAnimating() const noexcept { return isTimerRunning(); }
    // NODE uses a signed screen-pixel camera: screen = world * scale - P.
    // The native viewport clips a fixed-size layer; only MIXER scrolls it.
    juce::Point<float> nodeCameraPosition() const { return nodeCameraPan; }
    void setNodeCameraPosition(juce::Point<float> position)
    {
        if (mixerView || !std::isfinite(position.x) || !std::isfinite(position.y)) return;
        stopNodeCamera(); endCameraPan(false); nodeOverview = false; firstViewPending = firstViewEligible = false;
        presentNodeCamera(nodeScale, position);
    }
    juce::Rectangle<float> nodeVisibleWorldBounds() const
    { return {nodeCameraPan.x / nodeScale, nodeCameraPan.y / nodeScale, viewport.getWidth() / nodeScale, viewport.getHeight() / nodeScale}; }
    struct NodeDetailView
    {
        float scale;
        juce::Point<float> worldCentre;
    };
    static constexpr double nodeCameraEaseMs = 180.0;
    static constexpr double fineWheelEaseMs = 60.0;
    static constexpr int fineWheelQuietMs = 180;
    struct ContextCameraState
    {
        bool mixer=false, overview=false, eligible=false, pending=false, animated=false;
        float scale=1, returnScale=1, start=1, target=1;
        juce::Point<float> view, returnView;
        juce::Point<int> viewportSize;
        juce::Point<float> anchor, from, to;
        double elapsed=0, duration=nodeCameraEaseMs;
        juce::String rackOwner;
        int rackBank = -1, rackScrollY = 0;
        std::optional<NodeDetailView> detailView;
    };
    ContextCameraState contextCameraState() const
    {
        return {mixerView,nodeOverview,firstViewEligible,firstViewPending,isTimerRunning(),nodeScale,nodeReturnScale,
            cameraStartScale,cameraTargetScale,mixerView?viewport.getViewPosition().toFloat():nodeCameraPan,nodeReturnView,{viewport.getWidth(),viewport.getHeight()},
            cameraWorldAnchor,cameraScreenFrom,cameraScreenTo,
            juce::jlimit(0.,cameraDurationMs,juce::jmax(juce::Time::getMillisecondCounterHiRes(),cameraAdvancedAt)-cameraStartedAt),
            cameraDurationMs,
            deskChannelId, rackMode, rackViewport.getViewPositionY(), nodeDetailView};
    }
    ContextCameraState suspendContextCamera()
    { const auto state=contextCameraState(); viewport.stopWheelMotion(); rackViewport.stopWheelMotion(); stopNodeCamera(); endCameraPan(false); return state; }
    void restoreContextCamera(const ContextCameraState& state)
    {
        viewport.stopWheelMotion();
        rackViewport.stopWheelMotion();
        stopNodeCamera(); endCameraPan(false);
        const auto finite = [](juce::Point<float> point) { return std::isfinite(point.x) && std::isfinite(point.y); };
        if(!std::isfinite(state.scale) || state.scale<=0 || !std::isfinite(state.returnScale) || state.returnScale<=0
            || !finite(state.view) || !finite(state.returnView))return;
        nodeOverview=state.overview;firstViewEligible=state.eligible;firstViewPending=state.pending;
        nodeDetailView = state.detailView;
        nodeReturnScale=state.mixer?state.returnScale:state.scale;
        nodeReturnView=state.mixer?state.returnView:state.view;
        if (mixerView)
        {
            nodeCameraPan = nodeReturnView;
            if (state.mixer)
            {
                viewport.setViewPosition(state.view.roundToInt());
                if (state.rackOwner == deskChannelId && state.rackBank == rackMode)
                    rackViewport.setViewPosition(0, state.rackScrollY);
            }
            return;
        }
        const auto scale=state.mixer?state.returnScale:state.scale;
        const auto view=state.mixer?state.returnView:state.view;
        presentNodeCamera(scale,view);
        if (nodeVisibleContext.isEmpty()) nodeCameraViewportSize = {viewport.getWidth(), viewport.getHeight()};
        nodeReturnScale=state.returnScale;nodeReturnView=state.returnView;
        if(state.animated && !state.mixer && !reduceCameraMotion && std::isfinite(state.start) && state.start>0
            && std::isfinite(state.target) && state.target>0 && std::isfinite(state.elapsed)
            && std::isfinite(state.duration) && state.duration>0
            && finite(state.anchor) && finite(state.from) && finite(state.to)
            && state.viewportSize==juce::Point<int>(viewport.getWidth(),viewport.getHeight()))
        {
            cancelCardRefinement(false);
            cameraStartScale=state.start;cameraTargetScale=state.target;cameraWorldAnchor=state.anchor;
            cameraScreenFrom=state.from;cameraScreenTo=state.to;
            cameraDurationMs=state.duration;
            cameraStartedAt=juce::Time::getMillisecondCounterHiRes()-state.elapsed;startNodeCameraDriver();
        }
    }
    // Only the drawer's input shield uses these entry points. They move the
    // camera without dispatching to disabled parameters, cards or patch ports.
    struct ContextTarget { juce::String id; bool channel = false; };
    ContextTarget contextTargetAt(juce::Point<float> point)
    {
        if(!machineEditingContext || moving || !std::isfinite(point.x) || !std::isfinite(point.y))return {};
        // JUCE's geometric hit query respects clipping, transforms and z order
        // even while this cabinet is disabled. It dispatches no control input.
        // A disabled patch layer intentionally rejects normal mouse input, so
        // getComponentAt alone would see the chassis behind its seated plugs.
        for(auto* patch:{&patchPanel,&deskPatchPanel})
        {
            bool visible=true;
            for(auto* part=static_cast<juce::Component*>(patch);part && part!=this;part=part->getParentComponent())
                visible &= part->isVisible() && part->getLocalBounds().toFloat().contains(part->getLocalPoint(this,point));
            if(visible && patch->hasSocketAt(patch->getLocalPoint(this,point)))return {};
        }
        auto* hit=getComponentAt(point);
        auto* target=dynamic_cast<Card*>(hit);
        if(!target && hit)target=hit->findParentComponentOfClass<Card>();
        if (!target || !target->state.confirmed) return {};
        if (mixerView && !mixerWiringVisible && rackMode == 0 && !nodeVisibleContext.isEmpty())
        {
            if (target->getParentComponent() == &rackBoard
                && (!rackViewport.getViewArea().contains(target->getBounds())
                    || !nodeVisibleContext.contains(getLocalArea(target, target->getLocalBounds())))) return {};
            if (isPreviewChannel(*target) && !target->previewDeskExposure().contains(target->deskNameBox())) return {};
        }
        // A disabled Label need not win JUCE's child hit test. Its actual
        // readonly glass still owns this area, never a chassis navigation.
        const auto local = target->getLocalPoint(this, point);
        if (target->previewSettings.isVisible() && target->previewSettings.getBounds().toFloat().contains(local)) return {};
        // Peak glass is painted on the chassis, not an input child. Preserve
        // its observational role even while the cabinet itself is disabled.
        if ((target->face == Card::Face::node ? target->nodeMeterBox() : target->deskMeterBox()).toFloat().contains(local)) return {};
        if (isPreviewChannel(*target) && target->nameplate.isVisible()
            && target->nameplate.getBounds().toFloat().contains(local)
            && (hit == target || hit == &target->nameplate)) return {target->state.id, true};
        if (target->state.kind != PatchGraph::Kind::processor || target->state.slot < 0 || target->state.repairable) return {};
        // Only the chassis, nameplate and existing Open affordance navigate.
        // Settings, handles, menus, meters, ports and cables stay inert.
        if(hit!=target && hit!=&target->nameplate && hit!=&target->edit)return {};
        return {target->state.id};
    }
    bool contextCameraWheel(juce::Point<float> screen,const juce::MouseWheelDetails& wheel,juce::ModifierKeys mods)
    {
        if (!machineEditingContext || mods.isAnyMouseButtonDown()) return false;
        if (mixerView)
        {
            if (mods.isAltDown() || mods.isCommandDown() || moving || cameraPanning
                || !std::isfinite(wheel.deltaX) || !std::isfinite(wheel.deltaY)
                || !std::isfinite(screen.x) || !std::isfinite(screen.y)) return false;
            if (mods.isShiftDown() || std::abs(wheel.deltaX) > std::abs(wheel.deltaY))
                return wheelCameraAt(screen, wheel);

            const auto rackPoint = rackViewport.getLocalPoint(&viewport, screen);
            if (!rackViewport.isVisible() || !rackViewport.getLocalBounds().toFloat().contains(rackPoint)
                || wheel.deltaY == 0.f) return false;
            const auto* rack = rackViewport.getViewedComponent();
            if (!rack) return false;
            const int top = rackViewport.getViewPositionY();
            const int limit = juce::jmax(0, rack->getHeight() - rackViewport.getViewHeight());
            const auto distance = juce::roundToInt(juce::jlimit(-1.f, 1.f, wheel.deltaY) * 320.f);
            // The shield scrolls this disabled rack directly. A detent (or
            // fractional wheel delta) must never stop on half an Open key.
            const int next = shortMixerPreview()
                ? juce::jlimit(0, limit, (top / previewPitch + (wheel.deltaY < 0 ? 1 : -1)) * previewPitch)
                : juce::jlimit(0, limit, top - distance);
            if (next == top) return false;
            rackViewport.stopWheelMotion();
            rackViewport.setViewPosition(0, next);
            return true;
        }
        if (!wheelCameraAt(screen, wheel)) return false;
        contextCameraAdjusted = true;
        contextPreferredScale = cameraTargetScale;
        return true;
    }
    bool contextCameraDrag(int phase,juce::Point<float> screen,juce::ModifierKeys mods)
    {
        if(phase==2) { const bool active=cameraPanning;endCameraPan();return active; }
        if(!machineEditingContext || moving || !std::isfinite(screen.x) || !std::isfinite(screen.y))return false;
        if(phase==0)
        {
            if((!mods.isLeftButtonDown() && !mods.isMiddleButtonDown()) || !viewport.getLocalBounds().toFloat().contains(screen))return false;
            beginCameraPan(screen);return true;
        }
        if (!cameraPanning) return false;
        const auto before = nodeCameraPan;
        updateCameraPan(screen);
        if (!mixerView && nodeCameraPan != before) contextCameraAdjusted = true;
        return true;
    }
    bool contextCameraKey(const juce::KeyPress& key)
    {
        const auto modifiers = key.getModifiers();
        if (!machineEditingContext || mixerView || moving || cameraPanning || modifiers.isCtrlDown() || modifiers.isAltDown()
            || modifiers.isCommandDown()) return false;
        const int code = key.getKeyCode(), step = modifiers.isShiftDown() ? 160 : 40;
        if (code == '0' || code == juce::KeyPress::homeKey)
        {
            contextCameraAdjusted = true;
            showNodeOverview(code == '0');
            return true;
        }
        juce::Point<int> delta;
        if (code == juce::KeyPress::leftKey) delta.x = -step;
        else if (code == juce::KeyPress::rightKey) delta.x = step;
        else if (code == juce::KeyPress::upKey) delta.y = -step;
        else if (code == juce::KeyPress::downKey) delta.y = step;
        else if (code == juce::KeyPress::pageUpKey) delta.y = -juce::jmax(1, viewport.getViewHeight() - 16);
        else if (code == juce::KeyPress::pageDownKey) delta.y = juce::jmax(1, viewport.getViewHeight() - 16);
        else if (code != juce::KeyPress::endKey) return false;
        contextCameraAdjusted = true;
        stopNodeCamera(); endCameraPan(false); nodeOverview = false; firstViewPending = firstViewEligible = false;
        auto position = nodeCameraPan + delta.toFloat();
        if (code == juce::KeyPress::endKey) position.y = nodeCameraContent().getBottom() * nodeScale - viewport.getHeight();
        presentNodeCamera(nodeScale, position);
        return true;
    }
    uint64_t nodeLayoutCount() const noexcept { return nodeLayouts; }
    uint64_t mixerLayoutCount() const noexcept { return mixerLayouts; }
    uint64_t nodeMapPaintCount() const noexcept { return nodeMap.paints; }
    void setReducedCameraMotion(bool enabled)
    {
        reduceCameraMotion = enabled;
        viewport.stopWheelMotion(); rackViewport.stopWheelMotion(); stopNodeCamera();
        updateBankWindow();
    }
    void holdNodeCamera()
    {
        stopNodeCamera(); nodeOverview = false;
        firstViewEligible = firstViewPending = false;
        updateCameraCaption();
    }
    bool nodeInspectorVisible() const noexcept { return nodeInformationOpen; }
    void setNodeInspectorVisible(bool visible)
    {
        if (nodeInformationOpen == visible || moving || cameraPanning) return;
        stopNodeCamera();
        const auto scale = nodeScale;
        const auto centre = (nodeCameraPan + cameraCentre()) / scale;
        nodeInformationOpen = visible;
        if (!mixerView)
        {
            resized();
            // A free camera keeps the same world point at its new centre.
            // Fit mode instead recalculates the whole patch for the new area.
            if (!nodeOverview) applyNodeCamera(scale, centre, cameraCentre());
            repaint();
        }
    }
    // Returning from a panel is not a locate command. Preserve the user's
    // scroll position, zoom and layer order, even for overlapping nodes.
    bool returnFocusToVisibleCard(const juce::String& id)
    {
        auto* target = card(id);
        if (!target || !target->state.confirmed || target->state.offlineExcluded
            || !target->isShowing() || !target->isEnabled() || machineEditingContext
            || juce::Component::getCurrentlyModalComponent()) return false;
        auto* root = getTopLevelComponent();
        auto* hit = root->getComponentAt(root->getLocalPoint(target, target->getLocalBounds().getCentre()));
        if (!hit || (hit != target && !target->isParentOf(hit))) return false;
        target->grabKeyboardFocus();
        return true;
    }
    bool focusCard(const juce::String& id)
    {
        auto* target = card(id);
        if (mixerView || moving || cameraPanning || patchPanel.acceptsPointerDrag() || !target) return false;
        select(id); if (isTerminal(target->state)) { target->grabKeyboardFocus(); return true; }
        // An explicit locate must expose the requested face, even when two
        // machines share a position. Leave unrelated layer order alone.
        for (int i = workspace.getNumChildComponents(); --i >= 0;)
        {
            auto* other = dynamic_cast<Card*>(workspace.getChildComponent(i));
            if (other == target) break;
            if (other && other->isVisible() && other->getBounds().intersects(target->getBounds()))
            {
                raiseNodeChassis(*target);
                break;
            }
        }
        nodeOverview = firstViewEligible = firstViewPending = false;
        requestNodeCamera(1.f, target->getBounds().getCentre().toFloat(), cameraCentre(), false);
        return true;
    }
    void setNodeOverview(bool enabled, bool animate = false)
    {
        if (mixerView || moving || cameraPanning || patchPanel.acceptsPointerDrag()) return;
        firstViewEligible = false; firstViewPending = false;
        if (enabled) frameNodeCamera(animate);
        else
        {
            const auto centre = cameraCentre();
            auto anchor = (nodeCameraPan + centre) / nodeScale;
            // Keep the user's framing unless zooming in would strand the
            // visible selection. A pan away from it is deliberate.
            if (const auto* selected = card(selectedId); selected && nodeScale < 1.f
                && selected->getParentComponent() == &workspace && selected->isVisible()
                && !isTerminal(selected->state)
                && nodeVisibleWorldBounds().intersects(selected->getBounds().toFloat()))
            {
                const auto ink = nodeMachineInkBounds(*selected, 1.f);
                const auto workingView = viewport.getLocalBounds().toFloat().withCentre(anchor);
                if (!workingView.contains(ink)) anchor = ink.getCentre();
            }
            nodeOverview = false;
            requestNodeCamera(1.f, anchor, centre, animate);
        }
    }
    // Request only after authored positions have been seeded. Zero-sized or
    // mixer layouts defer this; an explicit/restored camera choice wins.
    void frameFirstView()
    {
        if (!firstViewEligible) return;
        firstViewPending = true; layoutCards();
    }
    std::vector<juce::String> stripOrder() const
    { std::vector<juce::String> result; for (const auto& c : cards) result.push_back(c->state.id); return result; }
    void setStripOrder(const std::vector<juce::String>& order)
    {
        std::vector<std::unique_ptr<Card>> arranged;
        for (const auto& id : order) for (auto& c : cards) if (c && c->state.id == id) { arranged.push_back(std::move(c)); break; }
        for (auto& c : cards) if (c) arranged.push_back(std::move(c));
        cards = std::move(arranged); layoutCards();
    }
    juce::var savedNodeLayers() const
    {
        juce::Array<juce::var> order, natural;
        const auto append = [&](const juce::String& id)
        {
            const auto* machine = card(id);
            if (machine && !isTerminal(machine->state)) order.addIfNotAlreadyThere(id);
        };
        if (mixerView || !nodeReturnLayers.empty())
        {
            for (const auto& id : nodeReturnLayers) append(id);
        }
        else
        {
            for (auto* child : workspace.getChildren())
                if (const auto* machine = dynamic_cast<const Card*>(child)) append(machine->state.id);
        }
        // Machines added while the rack is visible join the front of the map.
        for (const auto& endpoint : model)
            if (!isTerminal(endpoint))
            {
                natural.add(endpoint.id);
                order.addIfNotAlreadyThere(endpoint.id);
            }
        return order == natural ? juce::var() : juce::var(std::move(order));
    }
    void restoreNodeLayers(const juce::var& saved)
    {
        nodeReturnLayers.clear();
        if (const auto* ids = saved.getArray(); ids && ids->size() <= PatchGraph::maxNodes)
            for (const auto& id : *ids)
            {
                if (!id.isString() || id.toString().length() > 96) continue;
                const auto* machine = card(id.toString());
                if (machine && !isTerminal(machine->state)
                    && std::find(nodeReturnLayers.begin(), nodeReturnLayers.end(), machine->state.id) == nodeReturnLayers.end())
                    nodeReturnLayers.push_back(machine->state.id);
            }
        if (nodeReturnLayers.empty())
            for (const auto& endpoint : model)
                if (!isTerminal(endpoint)) nodeReturnLayers.push_back(endpoint.id);
        if (!mixerView) layoutCards();
    }
    void setMixerView(bool value, bool notify = true)
    {
        viewport.stopWheelMotion();
        rackViewport.stopWheelMotion();
        if (mixerView == value) return;
        wiringScroll = {};
        cancelInsertDrag();
        stopNodeCamera(); endCameraPan(false);
        cancelCardRefinement(false);
        if (value) { nodeReturnScale = nodeScale; nodeReturnView = nodeCameraPan; }
        else if (notify) mixerReturnScrollX = viewport.getViewPositionX();
        cancelMove();
        if (value) rememberNodeLayers();
        bankWarmTimer.stopTimer(); bankWarmArea = {};
        patchPanel.cancel(); deskPatchPanel.cancel(); mixerView = value;
        if (mixerView) hideOverviewKeys();
        describeMainViewport();
        clearSendReturn();
        if (!value) nodeCameraViewportSize = {};
        {
            juce::ScopedValueSetter<bool> applying(applyingNodeCamera, true);
            viewport.setViewedComponent(nullptr, false);
            workspace.setTransform(juce::AffineTransform()); workspace.setTopLeftPosition(0, 0);
            nodeScale = value ? 1.f : nodeReturnScale;
            if (value) viewport.setViewedComponent(&workspace, false);
            else
            {
                nodeCameraPan = nodeReturnView;
                nodeCameraLayer.addAndMakeVisible(workspace);
                viewport.setViewedComponent(&nodeCameraLayer, false);
                updateNodeTransform();
            }
        }
        resized(); refreshSelection();
        if (value) viewport.setViewPosition(notify ? mixerReturnScrollX : 0, 0);
        // Return camera is restored before layout. Reapplying it here would
        // overwrite deferred first-view framing performed by resized().
        if (value)
        {
            // Explicit navigation follows the selected machine into its real
            // insert/send rack. Non-notifying presentation restore keeps its
            // saved desk context, including the existing folded input handling.
            if (notify)
            {
                // A fixed input has no effect slots. When returning from its
                // node, keep the rack on the channel the listener was editing.
                const auto* endpoint = card(selectedId);
                const bool input = isGuidedEffectsRack() && endpoint && endpoint->state.kind == PatchGraph::Kind::source;
                const auto channel = input && deskChannelId == selectedId ? projection.output.id : deskChannelId;
                revealDeskEndpoint(input ? channel : selectedId);
            }
            else if (const auto owner = inputOwner(selectedId); owner.isNotEmpty()) revealDeskEndpoint(owner);
        }
        const auto returnSelection = selectedId;
        if (notify && actions.view)
        {
            // The owner may restore a taller protection rail on leaving Mixer.
            juce::Component::SafePointer<SignalCabinet> safe(this);
            const auto viewChanged = actions.view;
            viewChanged(value);
            if (!safe) return;
        }
        if (notify && !value && !mixerView && selectedId == returnSelection && !nodeOverview
            && !machineEditingContext && nodeVisibleContext.isEmpty() && !viewport.getLocalBounds().isEmpty())
        {
            if (const auto* selected = card(selectedId); selected && selected->isVisible() && !isTerminal(selected->state))
            {
                // Plugs have a fixed screen size. Keep the exact zoom and move
                // only the clipped axes, even if the chassis is larger than the view.
                const auto ink = nodeMachineInkBounds(*selected, nodeScale);
                const auto fitAxis = [](float position, float extent, float first, float last)
                {
                    if (first >= position && last <= position + extent) return position;
                    const auto gap = juce::jlimit(0.f, 8.f, (extent - (last - first)) * .5f);
                    const auto a = first - gap, b = last + gap - extent;
                    return juce::jlimit(juce::jmin(a, b), juce::jmax(a, b), position);
                };
                const juce::Point<float> pan{
                    fitAxis(nodeCameraPan.x, float(viewport.getWidth()), ink.getX(), ink.getRight()),
                    fitAxis(nodeCameraPan.y, float(viewport.getHeight()), ink.getY(), ink.getBottom())};
                if (pan != nodeCameraPan) presentNodeCamera(nodeScale, pan);
            }
        }
        repaint();
    }
    void select(const juce::String& id)
    {
        viewport.stopWheelMotion();
        rackViewport.stopWheelMotion();
        const auto* selectionCard = mixerView ? card(id) : nullptr;
        if (mixerView && !layingOut && !moving && !insertDrag.active && deskBounds.getHeight() > 0
            && selectedId == id && laidOutRackMode == rackMode && laidOutRackOwner == deskChannelId
            && ((deskChannelId == id && isDeskChannel(id)
                && (rackMode == 0 || (rackMode == 3 && selectionCard && selectionCard->state.kind == PatchGraph::Kind::mixer && selectionCard->state.lane >= 0)))
                || (rackMode == 0 && selectionCard && selectionCard->isVisible()
                    && selectionCard->face == Card::Face::insert && selectionCard->getParentComponent() == &rackBoard))
            && sendNavigationId.isEmpty() && sendNavigationSource.isEmpty() && sendNavigationDestination.isEmpty() && !sendReturn.isVisible())
        {
            // Existing model changes already lay out the desk. Keep provider
            // and enablement refresh, without rebuilding this same geometry.
            // An already selected insert also changes no owner or apron.
            const auto reason = insertBlockReason;
            const bool insertVisible = insertAdd.isVisible(), insertEnabled = insertAdd.isEnabled();
            const bool fxVisible = fxTab.isVisible(), choiceVisible = channelSelect.isVisible();
            const juce::ScopedValueSetter<bool> refreshing(layingOut, true);
            refreshDeskControls(); refreshSelection();
            if (reason != insertBlockReason || insertVisible != insertAdd.isVisible() || insertEnabled != insertAdd.isEnabled()
                || fxVisible != fxTab.isVisible() || choiceVisible != channelSelect.isVisible()) repaint();
            return;
        }
        const auto previous = selectedId, previousOwner = deskChannelId;
        selectedId = id;
        // Selecting the fixed input on the patch canvas should not replace
        // the effect channel remembered by the folded rack.
        const auto* chosen = card(id);
        const bool patchInput = !mixerView && !mixerWiringVisible && chosen && chosen->state.kind == PatchGraph::Kind::source;
        bool laidOutDesk = false;
        if (isDeskChannel(id) && !patchInput)
        {
            if (id != sendNavigationDestination) clearSendReturn();
            // Ordinary channel selection and fader focus share the same bank.
            // Fixed INPUT/OUTPUT always return to their applicable FX controls.
            const bool keepSends = mixerView && rackMode == 3 && chosen
                && chosen->state.kind == PatchGraph::Kind::mixer && chosen->state.lane >= 0;
            if (!keepSends) rackMode = 0;
            deskChannelId = id;
            if (mixerView) laidOutDesk = layoutMixer();
        }
        if (!laidOutDesk) refreshSelection();
        if (mixerView)
        {
            if (!laidOutDesk) { layoutDeskApron(); repaint(); }
            // Selection changes only the old/new row outlines and owner strip
            // finish. Bounds, visibility and child changes invalidate themselves.
            // An insert can take focus without changing the selected fader.
            // Its owner strip only uses deskChannelId, never selectedId.
            if (previous != selectedId)
                for (const auto& changed : {previous, selectedId})
                    if (auto* c = card(changed); c && (c->face == Card::Face::insert || c->face == Card::Face::patch
                        || c->face == Card::Face::send)) c->repaint();
            if (previousOwner != deskChannelId)
                for (const auto& changed : {previousOwner, deskChannelId})
                    if (auto* c = card(changed)) c->repaint();
        }
        else if (previous != selectedId)
        {
            // Node selection changes only two outlines and the optional info
            // screen. Keep every other material card's warm raster intact.
            for (const auto& key : {previous, selectedId})
                if (auto* machine = card(key))
                {
                    machine->repaint();
                    if (machine->overviewKey) machine->overviewKey->repaint();
                }
            if (nodeInformationOpen) repaint(inspector);
        }
    }
    juce::String selection() const { return selectedId; }
    bool revealEndpoint(const juce::String& id) { return revealDeskEndpoint(id); }
    bool revealChannelInsertRack(const juce::String& id)
    {
        const auto* channel = card(id);
        if (!mixerView || machineEditingContext || !channel || !isInsertChannel(*channel)) return false;
        rackMode = 0;
        return revealDeskEndpoint(id);
    }
    bool revealNewEndpoint(const juce::String& id) { return revealDeskEndpoint(id, true); }
    void showFirstEffectChoices()
    {
        if (!mixerView || !isStereoPassThrough() || !revealEndpoint("OUTPUT")) return;
        const bool showStarters = showsStarterEffects();
        auto& choice = showStarters ? static_cast<juce::Button&>(shownStarters().front()) : insertAdd;
        if (!choice.isShowing() || !choice.isEnabled()) return;
        if (!showStarters && showsRackDraftSlot() && insertAdd.onClick)
        {
            const auto open = insertAdd.onClick;
            open();
        }
        else choice.grabKeyboardFocus();
    }
    void showSendRack() { rackMode = 3; if (mixerView) layoutMixer(); repaint(); }
    // Restore the bank before applying its scroll offset. Selecting an insert
    // alone only highlights it and cannot reopen its owning channel.
    void restoreDeskSelection(const ContextCameraState& saved, const juce::String& selection)
    {
        if (!mixerView || !isDeskChannel(saved.rackOwner)) return;
        const auto* owner = card(saved.rackOwner);
        const bool sends = saved.rackBank == 3 && owner->state.kind == PatchGraph::Kind::mixer && owner->state.lane >= 0;
        rackMode = sends ? 3 : 0;
        select(saved.rackOwner);
        if (saved.rackBank == 1 || saved.rackBank == 2)
        {
            const auto& rows = saved.rackBank == 1 ? projection.external : projection.waiting;
            if (!rows.empty()) { rackMode = saved.rackBank; layoutMixer(); }
        }
        if (selection != saved.rackOwner && std::find(rackIds.begin(), rackIds.end(), selection) != rackIds.end())
            select(selection);
    }
    void revealSendLevel(const juce::String& id)
    {
        if (!revealDeskEndpoint(id) || !mixerView) return;
        if (auto* send = card(id); send && send->face == Card::Face::send
            && send->gain.isShowing() && send->gain.isEnabled())
            send->gain.grabKeyboardFocus();
    }
    void revealControl(juce::Component& control, bool nearView = true)
    {
        viewport.stopWheelMotion();
        juce::ignoreUnused(nearView);
        if (mixerView)
        {
            if (rackBoard.isParentOf(&control))
            {
                rackViewport.stopWheelMotion();
                revealMixerItem(rackViewport, rackBoard.getLocalArea(&control, control.getLocalBounds()), true);
            }
            else if (workspace.isParentOf(&control))
                revealMixerItem(viewport, workspace.getLocalArea(&control, control.getLocalBounds()), false);
            return;
        }
        for (const auto& c : cards) if ((c.get() == &control || c->isParentOf(&control)) && isTerminal(c->state)) return;
        const auto box = workspace.getLocalArea(&control, control.getLocalBounds()).expanded(4).toFloat()
            .transformedBy(juce::AffineTransform::scale(nodeScale));
        auto p = nodeCameraPan;
        if (box.getX() < p.x) p.x = box.getX(); else if (box.getRight() > p.x + viewport.getViewWidth()) p.x = box.getRight() - viewport.getViewWidth();
        if (box.getY() < p.y) p.y = box.getY(); else if (box.getBottom() > p.y + viewport.getViewHeight()) p.y = box.getBottom() - viewport.getViewHeight();
        presentNodeCamera(nodeScale, p);
    }
    bool commitEditors(bool commitNames = true)
    {
        juce::Component::SafePointer<SignalCabinet> owner(this);
        std::vector<std::pair<juce::String,juce::Component::SafePointer<Card>>> pending;
        for (const auto& c : cards) pending.emplace_back(c->state.id,c.get());
        if (commitNames) for (const auto& entry : pending)
        {
            auto* c = entry.second.getComponent();
            if (!c || card(entry.first) != c) return false;
            if (!c->nameAccepted) return false;
            if (auto* editor = c->nameplate.getCurrentTextEditor(); editor && !Card::Nameplate::valid(editor->getText())) return false;
        }
        // A committed name may rebuild and reorder cards while preserving the
        // objects. Never retain the container's iterator/reference across it.
        for (const auto& entry : pending)
        {
            auto* c = entry.second.getComponent();
            if (!owner || !c || owner->card(entry.first) != c) return false;
            if (c->nameplate.isBeingEdited())
            {
                c->nameplate.hideEditor(!commitNames);
                c = entry.second.getComponent();
                if (!owner || !c || owner->card(entry.first) != c || (commitNames && !c->nameAccepted)) return false;
            }
            std::vector<juce::Component::SafePointer<juce::Label>> numericEditors;
            for (auto* slider : {&c->gain, &c->pan}) for (auto* child : slider->getChildren())
                if (auto* label = dynamic_cast<juce::Label*>(child); label && label->isBeingEdited()) numericEditors.emplace_back(label);
            for (const auto& label : numericEditors)
            {
                if (!label) return false;
                label->hideEditor(false);
                c = entry.second.getComponent();
                if (!owner || !c || owner->card(entry.first) != c) return false;
            }
        }
        return true;
    }
    juce::Point<int> position(const juce::String& id) const { const auto p = positions.find(id); return p == positions.end() ? juce::Point<int>() : p->second; }
    bool arrangeMachines()
    {
        std::vector<Endpoint> machines;
        for (const auto& endpoint : model) if (!isTerminal(endpoint)) machines.push_back(endpoint);
        if (mixerView || moving || machines.empty() || machines.size() > size_t(PatchGraph::maxNodes)) return false;
        for (const auto& c : cards) if (!c->state.confirmed || c->nameplate.isBeingEdited()) return false;
        std::map<juce::String, juce::Point<int>> next;
        if (!arrangementBefore.empty()) { next = arrangementBefore; arrangementBefore.clear(); }
        else
        {
            const size_t count = machines.size();
            std::vector<std::vector<size_t>> successors(count);
            std::vector<int> indegree(count, 0), rank(count, 0);
            auto index = [&](const juce::String& id)
            { for (size_t i = 0; i < count; ++i) if (machines[i].id == id) return i; return count; };
            for (const auto& edge : leads)
            {
                const auto from = index(edge.source), to = index(edge.destination);
                if (from == count || to == count) continue; // Fixed terminals are not rack positions.
                auto& destinations = successors[from];
                if (std::find(destinations.begin(), destinations.end(), to) == destinations.end())
                { destinations.push_back(to); ++indegree[to]; }
            }
            std::vector<size_t> ready;
            for (size_t i = 0; i < count; ++i) if (!indegree[i]) ready.push_back(i);
            for (size_t visit = 0; visit < ready.size(); ++visit)
                for (const auto to : successors[ready[visit]])
                { rank[to] = juce::jmax(rank[to], rank[ready[visit]] + 1); if (--indegree[to] == 0) ready.push_back(to); }
            if (ready.size() != count) return false;
            const int last = *std::max_element(rank.begin(), rank.end());
            // Only actual movable machines participate in rack arrangement.
            // No synthetic audio edges or machines are introduced.
            for (size_t i = 0; i < count; ++i) if (machines[i].kind == PatchGraph::Kind::sink) rank[i] = last;
            int x = 36;
            for (int column = 0; column <= last; ++column)
            {
                std::vector<size_t> members;
                int width = 228;
                for (size_t i = 0; i < count; ++i) if (rank[i] == column)
                { members.push_back(i); if (machines[i].inputPorts > 1) width = 310; }
                std::stable_sort(members.begin(), members.end(), [&](size_t a, size_t b)
                {
                    if (machines[a].kind == PatchGraph::Kind::source || machines[b].kind == PatchGraph::Kind::source)
                        return machines[a].kind == PatchGraph::Kind::source && machines[b].kind != PatchGraph::Kind::source;
                    const auto pa = position(machines[a].id), pb = position(machines[b].id);
                    return pa.y != pb.y ? pa.y < pb.y : pa.x < pb.x;
                });
                for (size_t row = 0; row < members.size(); ++row)
                    next[machines[members[row]].id] = {x, 48 + int(row) * 285};
                x += width + 40;
            }
            // A second rack shelf can preserve readable faceplates without
            // stretching a short serial chain across a very wide cabinet.
            // Only this explicit, reversible action changes saved positions.
            const int columns = juce::jmin(3, int(count));
            std::vector<int> shelfWidths(size_t(columns), 228);
            auto shelfOrder = ready;
            std::stable_partition(shelfOrder.begin(), shelfOrder.end(), [&](size_t i) { return machines[i].kind != PatchGraph::Kind::sink; });
            const auto sinks = std::count_if(machines.begin(), machines.end(), [](const auto& endpoint) { return endpoint.kind == PatchGraph::Kind::sink; });
            // Keep the terminal interface at the upper right. The other
            // machines retain topological reading order around that bay.
            const auto shelfSlot = [&](size_t i) -> size_t
            {
                if (sinks != 1) return i;
                if (machines[shelfOrder[i]].kind == PatchGraph::Kind::sink) return size_t(columns - 1);
                return i >= size_t(columns - 1) ? i + 1 : i;
            };
            const auto shelfColumn = [&](size_t i) { return int(shelfSlot(i) % size_t(columns)); };
            for (size_t i = 0; i < shelfOrder.size(); ++i)
                if (machines[shelfOrder[i]].inputPorts > 1) shelfWidths[size_t(shelfColumn(i))] = 310;
            std::vector<int> shelfX(size_t(columns), 36);
            for (int column = 1; column < columns; ++column) shelfX[size_t(column)] = shelfX[size_t(column - 1)] + shelfWidths[size_t(column - 1)] + 40;
            std::map<juce::String, juce::Point<int>> shelves;
            for (size_t i = 0; i < shelfOrder.size(); ++i)
                shelves[machines[shelfOrder[i]].id] = {shelfX[size_t(shelfColumn(i))], 48 + int(shelfSlot(i) / size_t(columns)) * 270};
            const auto score = [&](const auto& candidate)
            {
                int width = viewport.getWidth() - 12, height = viewport.getHeight() - 12;
                for (const auto& endpoint : machines)
                {
                    const auto p = candidate.at(endpoint.id);
                    width = juce::jmax(width, p.x + (endpoint.inputPorts > 1 ? 310 : 228) + 40);
                    height = juce::jmax(height, p.y + 234 + 65);
                }
                return overviewScaleFor(width, height);
            };
            if (sinks <= 1 && score(shelves) > score(next)) next = std::move(shelves);
            for (const auto& item : next) if (item.second.x > 16384 || item.second.y > 16384)
            {
                if (patchPanel.onNotice) patchPanel.onNotice(juce::String::fromUTF8("机柜跨度太大，保留原机位；请分段手动整理。"));
                return false;
            }
            for (const auto& item : next) arrangementBefore[item.first] = position(item.first);
        }
        patchPanel.cancel();
        const auto before = positions;
        for (const auto& item : next) positions[item.first] = item.second;
        layoutCards(); refreshSelection(); frameNodeCamera(false);
        // Owner callbacks may refresh or destroy this view. Snapshot IDs and
        // callbacks before notifying; never retain a card or machines iterator.
        const auto notify = actions.position;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        for (const auto& item : next)
        {
            if (!safe) break;
            const auto previous = before.find(item.first);
            if (notify && (previous == before.end() || previous->second != item.second)) notify(item.first, item.second);
        }
        return true;
    }
    void move(const juce::String& id, juce::Point<int> point, bool notify = true)
    {
        if (mixerView || !card(id) || isTerminal(card(id)->state)) return;
        if (position(id) != point) arrangementBefore.clear();
        point.x = juce::jlimit(0, 16384, point.x); point.y = juce::jlimit(0, 16384, point.y);
        positions[id] = point; layoutCards(); refreshSelection();
        if (notify && actions.position) actions.position(id, point);
    }
    void restorePositions(const std::vector<std::pair<juce::String, juce::Point<int>>>& saved)
    {
        if (mixerView) return;
        bool changed = false;
        for (const auto& [id, point] : saved)
        {
            const auto* machine = card(id);
            if (!machine || isTerminal(machine->state)) continue;
            const juce::Point<int> bounded{juce::jlimit(0, 16384, point.x), juce::jlimit(0, 16384, point.y)};
            if (position(id) == bounded) continue;
            positions[id] = bounded;
            changed = true;
        }
        if (changed)
        {
            arrangementBefore.clear();
            layoutCards();
            refreshSelection();
        }
    }
    void beginMove(const juce::String& id, juce::Point<int> point)
    {
        cancelMove();
        if (!card(id) || isTerminal(card(id)->state)) return;
        stopNodeCamera(false); select(id);
        nodeOverview = firstViewPending = firstViewEligible = false;
        movingId = id; moveOrigin = point; originalPosition = position(id); moveStartPan = nodeCameraPan; moving = true;
        hideOverviewKeys();
        if (!mixerView) patchPanel.setMovingChassis(id);
        refreshMoveControls();
    }
    void raiseNodeChassis(Card& machine)
    {
        if (mixerView || moving || machine.getParentComponent() != &workspace
            || workspace.getIndexOfChildComponent(&machine) == workspace.getNumChildComponents() - 1) return;
        machine.toFront(false);
        projectNodeSockets();
    }
    void dragNodeChassis(const juce::MouseEvent& event)
    {
        // The event is relative to the held card, which moves during updateMove().
        chassisPan.cursor = event.getEventRelativeTo(&viewport).position;
        updateMove(event.getEventRelativeTo(&workspace).position.toInt());
        if (!moving || nodeEdgePanVelocity(chassisPan.cursor) == juce::Point<float>{})
        {
            stopChassisPan();
            return;
        }
        if (!chassisPan.isTimerRunning())
        {
            chassisPan.lastFrame = juce::Time::getMillisecondCounterHiRes();
            chassisPan.startTimerHz(60);
        }
    }
    void stopChassisPan()
    {
        if (!chassisPan.isTimerRunning()) return;
        chassisPan.stopTimer();
        patchPanel.setNavigationPaintMode(false);
    }
    void advanceChassisPan(double now)
    {
        if (!moving) { stopChassisPan(); return; }
        if (!isShowing() || !isEnabled() || mixerView || machineEditingContext)
        { cancelMove(); return; }
        const auto elapsed = float(juce::jlimit(0.0, 1.0 / 30.0, (now - chassisPan.lastFrame) / 1000.0));
        chassisPan.lastFrame = now;
        const auto first = (moveOrigin - originalPosition).toFloat() * nodeScale - chassisPan.cursor;
        const auto last = first + juce::Point<float>(16384.f, 16384.f) * nodeScale;
        const auto next = boundedEdgePan(nodeEdgePanVelocity(chassisPan.cursor) * elapsed, first, last);
        if (next == nodeCameraPan) { stopChassisPan(); return; }
        updateMove(((chassisPan.cursor + next) / nodeScale).toInt(), next);
    }
    void updateMove(juce::Point<int> point, std::optional<juce::Point<float>> camera = {})
    {
        if (!moving || mixerView) return;
        auto* machine = card(movingId);
        if (!machine || machine->getParentComponent() != &workspace)
        { move(movingId, originalPosition + point - moveOrigin, false); return; }
        auto next = originalPosition + point - moveOrigin;
        next.x = juce::jlimit(0,16384,next.x); next.y = juce::jlimit(0,16384,next.y);
        if (position(movingId) == next && machine->getPosition() == next)
        {
            if (camera) presentNodeCamera(nodeScale, *camera, true);
            return;
        }
        if (!arrangementBefore.empty()) { arrangementBefore.clear(); refreshMoveControls(); }
        const int layer = workspace.getIndexOfChildComponent(machine);
        const bool raised = layer + 1 < workspace.getNumChildComponents();
        const auto oldChassis = patchPanel.getLocalArea(machine, machine->getLocalBounds());
        if (raised)
        {
            moveFrontSibling = workspace.getChildComponent(layer + 1);
            machine->toFront(false);
            patchPanel.repaint();
        }
        positions[movingId] = next;
        // A drag changes one chassis position, never its controls or size.
        // Grow the world before moving so a jack cannot be clipped by stale
        // extents. The normal release/cancel layout reclaims those extents.
        workspace.setSize(juce::jmax(workspace.getWidth(),next.x+machine->getWidth()+40),
                          juce::jmax(workspace.getHeight(),next.y+machine->getHeight()+65));
        machine->setTopLeftPosition(next);
        const auto chassisDamage = oldChassis.getUnion(patchPanel.getLocalArea(machine, machine->getLocalBounds())).expanded(32);
        if (camera) presentNodeCamera(nodeScale, *camera, true);
        else projectNodeSockets(false, raised ? juce::Rectangle<int>{} : chassisDamage);
    }
    void endMove(juce::Point<int> point)
    {
        stopChassisPan();
        if (!moving) return;
        const auto id = movingId;
        if (!mixerView)
        {
            updateMove(point);
            const auto p = position(id);
            moving = false; movingId.clear(); moveFrontSibling = nullptr;
            patchPanel.setMovingChassis({});
            resizeNodeWorkspace(nodeCameraContent()); refreshSelection();
            if (p != originalPosition && actions.position) actions.position(id, p);
        }
        else
        {
            auto i = std::find_if(cards.begin(), cards.end(), [&](const auto& c) { return c->state.id == id; });
            if (i != cards.end())
            {
                auto item = std::move(*i); cards.erase(i);
                auto target = std::find_if(cards.begin(), cards.end(), [&](const auto& c) { return point.x < c->getBounds().getCentreX(); });
                cards.insert(target, std::move(item));
                std::vector<juce::String> order; for (const auto& c : cards) order.push_back(c->state.id);
                if (actions.order) actions.order(order);
            }
            moving = false; movingId.clear(); layoutCards();
        }
    }
    void cancelMove()
    {
        stopChassisPan();
        if (moving && !mixerView) patchPanel.setMovingChassis({});
        const bool restoreCamera = moving && !mixerView && nodeCameraPan != moveStartPan;
        bool restoreSockets = false;
        if (auto* machine = moving && !mixerView ? card(movingId) : nullptr)
        {
            positions[movingId] = originalPosition;
            if (machine->getParentComponent() == &workspace && machine->getPosition() != originalPosition)
            {
                machine->setTopLeftPosition(originalPosition);
                restoreSockets = true;
            }
            if (moveFrontSibling && moveFrontSibling->getParentComponent() == machine->getParentComponent())
            {
                machine->toBehind(moveFrontSibling);
                restoreSockets = true;
            }
        }
        moveFrontSibling = nullptr;
        moving = false; movingId.clear();
        if (restoreSockets) resizeNodeWorkspace(nodeCameraContent());
        if (restoreCamera) presentNodeCamera(nodeScale, moveStartPan);
        else if (restoreSockets)
        {
            projectNodeSockets(true);
        }
        // Mode changes, graph replacement and Escape also retire an unstarted
        // chassis press; a late drag/release cannot begin another move.
        for (auto& c : cards) if (c->chassisMoveArmed || c->chassisMoveStarted || c->stripClickPending || c->overviewClickPending)
        {
            c->chassisMoveArmed = c->chassisMoveStarted = false;
            c->stripClickPending = false;
            c->overviewClickPending = false;
            c->setMouseCursor(juce::MouseCursor::NormalCursor);
        }
        refreshMoveControls();
    }
    bool cardKey(const juce::String& id, const juce::KeyPress& key)
    {
        if (mixerView && isFindShortcut(key)) return keyPressed(key);
        if (insertDrag.active && key.getKeyCode() == juce::KeyPress::escapeKey) { cancelInsertDrag(true); return true; }
        if (key.getKeyCode() == juce::KeyPress::escapeKey) { cancelMove(); layoutCards(); return true; }
        auto* c = card(id); if (!c) return false;
        const int k = key.getKeyCode(), step = key.getModifiers().isShiftDown() ? 40 : 10;
        if (k == juce::KeyPress::F10Key && key.getModifiers().getRawFlags() == juce::ModifierKeys::shiftModifier)
        {
            if (!c->state.confirmed || !c->isEnabled() || !c->isVisible() || !hasCardMenu(*c)
                || juce::Component::getCurrentlyModalComponent()) return false;
            showCardMenu(id, c->more.isVisible() ? static_cast<juce::Component*>(&c->more) : c);
            return true;
        }
        // Only a focused slot or its grip sends unmodified vertical keys
        // here. Sliders, text entry and the channel bank keep their own keys.
        if (isGuidedEffectsRack() && c->getParentComponent() == &rackBoard && !machineEditingContext
            && !insertDrag.active && !key.getModifiers().getRawFlags() && !c->nameplate.isBeingEdited()
            && !c->isCurrentlyBlockedByAnotherModalComponent() && c->isVisible() && c->isEnabled()
            && (k == juce::KeyPress::upKey || k == juce::KeyPress::downKey
                || k == juce::KeyPress::homeKey || k == juce::KeyPress::endKey))
        {
            const auto found = std::find(rackIds.begin(), rackIds.end(), id);
            if (found == rackIds.end()) return false;
            const int delta = k == juce::KeyPress::upKey || k == juce::KeyPress::endKey ? -1 : 1;
            const int first = k == juce::KeyPress::homeKey ? 0 : k == juce::KeyPress::endKey
                ? int(rackIds.size()) - 1 : int(found - rackIds.begin()) + delta;
            for (int pos = first; pos >= 0 && pos < int(rackIds.size()); pos += delta)
            {
                auto* next = card(rackIds[size_t(pos)]);
                if (!next || next->getParentComponent() != &rackBoard || !next->isVisible() || !next->isEnabled()) continue;
                juce::Component::SafePointer<Card> destination(next);
                next->selectFace();
                if (destination) revealControl(*destination);
                break;
            }
            return true;
        }
        if (mixerView && (k == juce::KeyPress::leftKey || k == juce::KeyPress::rightKey))
        {
            // A channel's face and its dedicated rack selector own bank
            // navigation. Sliders, name editors and plugins keep their arrows.
            const bool fromKey = c->rackKey && c->rackKey->isShowing() && c->rackKey->hasKeyboardFocus(false);
            if (key.getModifiers().getRawFlags() || moving || !isEnabled() || !c->isEnabled()
                || !c->isVisible() || (!fromKey && !c->hasKeyboardFocus(false)) || !isDeskChannel(id)) return false;
            std::vector<Card*> bank; bank.reserve(cards.size());
            for (const auto& item : cards) if (item->isVisible() && item->state.kind == PatchGraph::Kind::source) bank.push_back(item.get());
            for (const auto& item : cards) if (item->isVisible() && item->face == Card::Face::strip) bank.push_back(item.get());
            for (const auto& item : cards) if (item->isVisible() && item->state.kind == PatchGraph::Kind::sink) bank.push_back(item.get());
            const auto current = std::find(bank.begin(), bank.end(), c);
            if (current == bank.end()) return false;
            if ((k == juce::KeyPress::leftKey && current == bank.begin())
                || (k == juce::KeyPress::rightKey && current + 1 == bank.end())) return true;
            auto* target = *(current + (k == juce::KeyPress::leftKey ? -1 : 1));
            if (!target->isPinnedRackInput()) select(target->state.id);
            if (target->getParentComponent() == &workspace) revealControl(*target, false);
            if (fromKey && target->rackKey && target->rackKey->isShowing()) target->rackKey->grabKeyboardFocus();
            else target->grabKeyboardFocus();
            return true;
        }
        if (c->isPinnedRackInput())
            return k == juce::KeyPress::returnKey && key.getModifiers().getRawFlags() == 0 && c->activateEdit();
        if (tinyNodeOverview() && !mixerView && !machineEditingContext && c->face == Card::Face::node)
        {
            if (k == juce::KeyPress::returnKey && !key.getModifiers().getRawFlags())
                return revealNode(id, NodeFraming::centre);
            const int dx = int(k == juce::KeyPress::rightKey) - int(k == juce::KeyPress::leftKey);
            const int dy = int(k == juce::KeyPress::downKey) - int(k == juce::KeyPress::upKey);
            if (dx || dy)
            {
                if (key.getModifiers().getRawFlags()) return true;
                Card* nearest = nullptr;
                float best = 0;
                for (const auto& candidate : cards)
                {
                    if (candidate->face != Card::Face::node || !candidate->state.confirmed
                        || !candidate->isEnabled() || !candidate->isVisible()) continue;
                    const auto delta = (candidate->getBounds().getCentre() - c->getBounds().getCentre()).toFloat();
                    if (delta.x * dx + delta.y * dy <= 0) continue;
                    const float distance = delta.getDistanceFromOrigin();
                    if (!nearest || distance < best) { nearest = candidate.get(); best = distance; }
                }
                if (nearest) nearest->selectFace();
                return true;
            }
        }
        select(id);
        if (k == juce::KeyPress::F2Key && !key.getModifiers().getRawFlags()) return c->beginRename();
        if (key.getModifiers().isCtrlDown() && (k == 'd' || k == 'D')) return duplicateSelection();
        if (!mixerView && (k == juce::KeyPress::leftKey || k == juce::KeyPress::rightKey || k == juce::KeyPress::upKey || k == juce::KeyPress::downKey))
        { if (!isTerminal(c->state)) move(id, position(id).translated(k == juce::KeyPress::leftKey ? -step : k == juce::KeyPress::rightKey ? step : 0, k == juce::KeyPress::upKey ? -step : k == juce::KeyPress::downKey ? step : 0)); return true; }
        if (k == juce::KeyPress::returnKey) return c->activateEdit();
        if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) { removeSelection(); return true; }
        return false;
    }
    static bool isFindShortcut(const juce::KeyPress& key)
    {
        return (key.getKeyCode() == 'f' || key.getKeyCode() == 'F')
            && key.getModifiers().getRawFlags() == juce::ModifierKeys::ctrlModifier;
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (moving || cameraPanning) return false;
        const auto* focused = juce::Component::getCurrentlyFocusedComponent();
        if (mixerView)
        {
            if (!isFindShortcut(key) || machineEditingContext
                || !isShowing() || insertDrag.active || juce::Component::getCurrentlyModalComponent()) return false;
            for (auto* owner = focused; owner && owner != this; owner = owner->getParentComponent())
                if (dynamic_cast<const juce::TextEditor*>(owner) || dynamic_cast<const juce::Slider*>(owner)
                    || dynamic_cast<const juce::ComboBox*>(owner)) return false;
            if (firstSearchReady()) { firstSearch->focusQuery(); return true; }
            return findEffect.isEnabled() && showMachineSearch();
        }
        // Text fields, faders and plugin controls keep every key, including
        // keys they leave unhandled. Card arrows still move the machine.
        if (focused && focused != this && focused != &viewport && focused != &workspace && focused != &nodeCameraLayer
            && dynamic_cast<const Card*>(focused) == nullptr) return false;
        const int code = key.getKeyCode();
        const auto modifiers = key.getModifiers();
        if (isFindShortcut(key)
            && !machineEditingContext && viewTools.isVisible() && viewTools.isEnabled()
            && !juce::Component::getCurrentlyModalComponent())
        {
            showMachineSearch();
            return true;
        }
        if (modifiers.isCtrlDown() || modifiers.isAltDown() || modifiers.isCommandDown()) return false;
        if (code == 'i' || code == 'I') { setNodeInspectorVisible(!nodeInformationOpen); return true; }
        if (code == '0') { showNodeOverview(true); return true; }
        if (code == juce::KeyPress::homeKey) { showNodeOverview(false); return true; }
        if (code == '1') { setNodeOverview(false, true); return true; }
        if (code == '+' || code == '=' || code == '-' || code == '_')
        {
            const auto target = juce::jlimit(.01f, 2.f,
                cameraTargetScale * (code == '-' || code == '_' ? .8f : 1.25f));
            if (target == cameraTargetScale) return true;
            const auto centre = cameraCentre();
            const auto world = (nodeCameraPan + centre) / nodeScale;
            nodeOverview = false; firstViewPending = firstViewEligible = false;
            requestNodeCamera(target, world, centre, true);
            return true;
        }
        if (focused && dynamic_cast<const Card*>(focused)) return false;
        const int step = key.getModifiers().isShiftDown() ? 160 : 40;
        const auto delta = juce::Point<int>(code == juce::KeyPress::leftKey ? -step : code == juce::KeyPress::rightKey ? step : 0,
            code == juce::KeyPress::upKey ? -step : code == juce::KeyPress::downKey ? step : 0);
        if (delta.isOrigin()) return false;
        stopNodeCamera(); nodeOverview = false; firstViewPending = firstViewEligible = false;
        presentNodeCamera(nodeScale, nodeCameraPan + delta.toFloat()); return true;
    }
    bool canDragRackBackground()
    {
        return isGuidedEffectsRack() && rackViewport.getVerticalScrollBar().isVisible()
            && rackViewport.isEnabled() && !insertDrag.active && !juce::Component::getCurrentlyModalComponent();
    }
    void mouseDown(const juce::MouseEvent& event) override
    {
        const auto* origin = event.originalComponent;
        // A second press on an already focused insert does not trigger its
        // focus callback. Stop browsing at the pointer before the gesture
        // continues, even when the press belongs to a knob or a switch.
        if (origin && rackBoard.isParentOf(origin)) rackViewport.stopWheelMotion();
        const auto* faceplate = dynamic_cast<const Card*>(origin);
        if (canDragRackBackground() && event.source.isMouse()
            && event.mods.withOnlyMouseButtons().getRawFlags() == juce::ModifierKeys::leftButtonModifier
            && !event.mods.isAnyModifierKeyDown()
            && (origin == &rackBoard || (faceplate && faceplate->getParentComponent() == &rackBoard)
                || (origin == this && rackViewport.getBounds().contains(event.getPosition()))))
        {
            rackViewport.stopWheelMotion();
            rackBackgroundDrag = RackBackgroundDrag{event.getScreenY(), rackViewport.getViewPositionY()};
            return;
        }
        if (!origin || (origin != &viewport && !viewport.isParentOf(origin) && !(mixerView && origin == this))) return;
        // A pressed parameter must never move under the pointer while an
        // earlier wheel gesture finishes. This does not consume its event.
        viewport.stopWheelMotion();
        const bool middle = event.mods.isMiddleButtonDown();
        if ((!middle && !event.mods.isLeftButtonDown()) || !cameraSurface(event, middle || mixerView))
        { stopNodeCamera(); return; }
        beginCameraPan(event.getEventRelativeTo(&viewport).position);
        if (origin == &workspace || origin == &nodeCameraLayer || origin == &viewport || origin == this) viewport.grabKeyboardFocus();
    }
    void mouseDrag(const juce::MouseEvent& event) override
    {
        if (rackBackgroundDrag)
        {
            if (!canDragRackBackground())
                rackBackgroundDrag.reset();
            else
                rackViewport.setViewPosition(0, rackBackgroundDrag->scrollY + rackBackgroundDrag->screenY - event.getScreenY());
            return;
        }
        updateCameraPan(event.getEventRelativeTo(&viewport).position);
    }
    void mouseUp(const juce::MouseEvent& event) override
    {
        if (rackBackgroundDrag) { rackBackgroundDrag.reset(); return; }
        if (cameraPanning) updateCameraPan(event.getEventRelativeTo(&viewport).position);
        endCameraPan();
    }
    // Recursive listeners receive handled events too. Stock JUCE slider value
    // labels deliberately swallow wheel events, so forward just those owned
    // nonediting labels through the same navigation policy, never the slider body.
    void mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override
    {
        // The fixed empty slot and its surrounding fascia sit outside the
        // viewport. Keep browsing vertical there, including at either limit.
        if (isGuidedEffectsRack() && event.eventComponent == this
            && (event.originalComponent == this || event.originalComponent == &insertAdd)
            && rackBayBounds.toFloat().contains(event.position) && rackViewport.getVerticalScrollBar().isVisible()
            && !insertDrag.active && !event.mods.isAnyMouseButtonDown() && !juce::Component::getCurrentlyModalComponent())
        {
            const auto local = event.getEventRelativeTo(&rackViewport);
            if (!rackViewport.wheel(local, wheel)) rackViewport.useMouseWheelMoveIfNeeded(local, wheel);
            return;
        }
        if (mixerView && event.eventComponent == this && event.originalComponent == this) cameraWheel(event, wheel);
        else if (event.eventComponent == event.originalComponent && dynamic_cast<juce::Label*>(event.originalComponent))
        {
            auto* label = dynamic_cast<juce::Label*>(event.originalComponent);
            auto* slider = label ? dynamic_cast<Card::FocusSlider*>(label->getParentComponent()) : nullptr;
            auto* owner = slider ? dynamic_cast<Card*>(slider->getParentComponent()) : nullptr;
            if (label && !label->isBeingEdited() && owner && &owner->cabinet == this
                && (slider == &owner->gain || slider == &owner->pan || slider == &owner->hostMix))
                slider->mouseWheelMove(event.getEventRelativeTo(slider), wheel);
        }
        else if (!mixerView && event.originalComponent == &patchPanel && !event.mods.isAnyMouseButtonDown())
            wheelCameraAt(event.getEventRelativeTo(&viewport).position, wheel);
    }
    void resized() override
    {
        juce::Component::SafePointer<juce::Component> visibleRackFocus;
        if (mixerView && !insertDrag.active && !rackViewport.wheelMotionActive())
            if (auto* focus = juce::Component::getCurrentlyFocusedComponent(); focus && rackBoard.isParentOf(focus)
                && rackViewport.getViewArea().contains(rackBoard.getLocalArea(focus, focus->getLocalBounds())))
                visibleRackFocus = focus;
        if (mixerView)
        {
            // At the actual 1040x636 authoring size this component is 1004x430:
            // 43 toolbar + 58 bottom patch apron + gaps + 314 desk.
            // The 224px gain control reserves 20px for its numeric text box.
            viewport.setScrollBarsShown(false, false); viewport.setScrollBarThickness(10);
        }
        else
        {
            layoutToolbar();
            nodeBody = {8, 46, juce::jmax(1, getWidth() - 16), juce::jmax(1, getHeight() - 54)};
            const int rail = juce::jlimit(112, 152, getWidth() / 9);
            inputBounds = nodeBody.withWidth(rail); outputBounds = nodeBody.withLeft(nodeBody.getRight() - rail);
            reflowNodeViewport(!nodeVisibleContext.isEmpty());
            patchPanel.setBounds(getLocalBounds());
            viewport.setScrollBarsShown(false, false); viewport.setScrollBarThickness(12);
        }
        rackViewport.setVisible(mixerView);
        patchViewport.setVisible(mixerView && mixerWiringVisible);
        if (!mixerView) for (auto* c : std::initializer_list<juce::Component*>{&fxTab, &sendTab, &insertAdd, &chooseOutput, &sendAdd, &sendReturn, &channelSelect, &findEffect, &rackChainLCD}) c->setVisible(false);
        legacyClear.setVisible(false);
        if (!mixerView)
        {
            hiddenRoutes.setVisible(false);
            showStarters(false);
            hideFirstSearch(true);
        }
        layoutCards();
        // Resizing can clip a control that still receives keyboard input.
        // Preserve its visibility only if the user had it in view already.
        if (auto* focus = visibleRackFocus.getComponent(); focus && focus->isShowing()
            && focus->hasKeyboardFocus(false) && rackBoard.isParentOf(focus))
            revealMixerItem(rackViewport, rackBoard.getLocalArea(focus, focus->getLocalBounds()), true);
    }
    // Keep the chassis out of the meter and scroll repaint paths. Live
    // labels, lamps, slots, controls and the drop mark never enter this layer.
    struct RackBacking
    {
        juce::Image image;
        juce::Rectangle<int> size, desk, plate, glass;
        hifi::Skin skin{};
        float density = 0;
        double changedAt = 0;
        int blits = 0;
    } rackBacking;
    void paintFixedSurfaces(juce::Graphics& g) const
    {
        // Keep a margin for the rounded edge and antialiasing. Inside this
        // rectangle the opaque desk fully covers the cabinet beneath it.
        const auto opaqueDesk = mixerView ? deskBounds.reduced(6) : juce::Rectangle<int>{};
        const bool deskOnly = !opaqueDesk.isEmpty() && opaqueDesk.contains(g.getClipBounds());
        if (!deskOnly) g.fillAll(hifi::base);
        const juce::Rectangle<int> header(0, 0, getWidth(), 43);
        if (!insideDesk() && g.clipRegionIntersects(header)) hifi::rackFace(g, header, hifi::RackRole::header);
        if (mixerView)
        {
            const int top = insideDesk() ? 4 : 46;
            const juce::Rectangle<int> interior(8, top, getWidth() - 16, getHeight() - top - 6);
            // The rack window already owns the glass behind the slots.
            // Avoid painting a second set of tubes through the bottom seam.
            if (!deskOnly && deskBounds != interior && g.clipRegionIntersects(interior))
            {
                juce::Graphics::ScopedSaveState save(g);
                if (!opaqueDesk.isEmpty()) g.excludeClipRegion(opaqueDesk);
                hifi::smokedInterior(g, interior, {768.f, 905.f}, .5f, .78f);
            }
            if (g.clipRegionIntersects(deskBounds))
            {
                g.setGradientFill(juce::ColourGradient(juce::Colour(0xff1a1d1e), float(deskBounds.getX()), float(deskBounds.getY()),
                    juce::Colour(0xff0e1011), float(deskBounds.getX()), float(deskBounds.getBottom()), false));
                g.fillRoundedRectangle(deskBounds.toFloat(), 5);
                hifi::detail::textureFill(g, hifi::detail::beadTile(), deskBounds.toFloat(), .30f);
            }
            if (patchViewport.isVisible() && g.clipRegionIntersects(patchViewport.getBounds()))
                hifi::inset(g, patchViewport.getBounds());
            if (g.clipRegionIntersects(inspector))
                hifi::consoleStripSurface(g, inspector, hifi::StripRole::rack, false);
            if (rackBayBounds.getWidth() > 12 && rackBayBounds.getHeight() > 12 && g.clipRegionIntersects(rackBayBounds))
                hifi::smokedInterior(g, rackBayBounds, {768.f, 905.f}, .48f, .74f);
        }
    }
    void paintRackBacking(juce::Graphics& g)
    {
        auto& layer = rackBacking;
        auto& context = g.getInternalContext();
        const auto scale = context.getPhysicalPixelScaleFactor();
        if (!isGuidedEffectsRack() || patchViewport.isVisible() || getLocalBounds().isEmpty()
            || context.isVectorDevice() || !(scale >= 1.f && scale <= 3.f))
        {
            paintFixedSurfaces(g);
            return;
        }
        // Taking an inspection snapshot at 1x must not discard or rebake the
        // resident 125/150/200% window artwork. A real DPI move changes the peer
        // scale and still follows the normal invalidation path below.
        if (layer.density != scale)
            if (auto* peer = getPeer(); peer && !juce::approximatelyEqual(scale,
                    float(peer->getPlatformScaleFactor()) * getApproximateScaleFactorForComponent(this)))
                return paintFixedSurfaces(g);
        const auto now = juce::Time::getMillisecondCounterHiRes();
        const auto skin = hifi::currentSkin();
        if (layer.size != getLocalBounds() || layer.desk != deskBounds
            || layer.plate != inspector || layer.glass != rackBayBounds || layer.density != scale || layer.skin != skin)
            layer = { {}, getLocalBounds(), deskBounds, inspector, rackBayBounds, skin, scale, now };
        if (auto data = layer.image.getPixelData())
            if (auto* backup = data->getBackupExtensions(); backup && backup->needsBackup() && !backup->canBackup())
                layer.image = {};
        if (layer.image.isNull())
        {
            // Do not allocate for transient sizes or one-off screenshots.
            const int w = int(std::ceil(getWidth() * scale));
            const int h = int(std::ceil(getHeight() * scale));
            if (now - layer.changedAt < 120.0 || int64_t(w) * h > 3 * 1024 * 1024)
                return paintFixedSurfaces(g);
            const auto type = context.getPreferredImageTypeForTemporaryImages();
            if (!type) return paintFixedSurfaces(g);
            layer.image = juce::Image(juce::Image::RGB, w, h, false, *type);
            if (layer.image.isNull()) return paintFixedSurfaces(g);
            layer.image.setBackupEnabled(false);
            layer.blits = 0;
            juce::Graphics target(layer.image);
            target.addTransform(juce::AffineTransform::scale(scale));
            paintFixedSurfaces(target);
        }
        juce::Graphics::ScopedSaveState save(g);
        ++layer.blits;
        g.setOpacity(1.f);
        g.drawImageTransformed(layer.image, juce::AffineTransform::scale(1.f / scale));
    }
    void paint(juce::Graphics& g) override
    {
        paintRackBacking(g);
        const juce::Rectangle<int> header(0, 0, getWidth(), 43);
        nodes.setToggleState(!mixerView, juce::dontSendNotification); mixer.setToggleState(mixerView, juce::dontSendNotification);
        if (mixerView)
        {
            if (!mixerWiringVisible && !machineEditingContext && !insideDesk() && g.clipRegionIntersects(header))
            {
                const bool starterDraft = showsRackDraftSlot() && showsStarterEffects();
                const bool held = starterDraft && firstEffectBlock.isNotEmpty();
                const auto label = held ? firstEffectBlock : juce::String::fromUTF8(
                    starterDraft ? (listenOnFirstClick ? "常用效果" : "添加效果到草稿") : "效果架");
                hifi::screenText(g, label, {16, 8, held ? juce::jmin(352, getWidth() - 185) : starterDraft ? 172 : 88, 29},
                    held ? 14.f : 16.f, held ? hifi::copper : hifi::ink);
            }
            const auto* selected = card(deskChannelId);
            const bool source = selected && selected->state.kind == PatchGraph::Kind::source;
            const auto title = rackMode == 1 ? juce::String::fromUTF8("复杂接线机器") : rackMode == 2 ? juce::String::fromUTF8("未连接机器")
                : source ? juce::String::fromUTF8("输入 · INPUT")
                : selected && selected->state.kind == PatchGraph::Kind::sink ? juce::String::fromUTF8("输出 · OUTPUT")
                : selected ? selected->deskFaceName() : juce::String::fromUTF8("选择通道");
            const bool singleChannel = usesSingleChannelFace();
            const bool directDisplay = fitsDirectSignalDisplay(inspector.getWidth() - (findEffect.isVisible() ? 92 : 0));
            if (listeningStack())
            {
                auto titleArea = listeningTitleArea();
                const auto mode = firstModeBounds();
                if (!mode.isEmpty()) titleArea.setRight(mode.getX() - 6);
                if (g.clipRegionIntersects(titleArea))
                {
                    const bool first = showsStarterEffects();
                    const bool liveRack = first && showsRackDraftSlot();
                    const bool blocked = liveRack && firstEffectBlock.isNotEmpty();
                    if (!blocked || titleArea.getWidth() >= 346)
                        hifi::screenText(g, juce::String::fromUTF8(first ? "添加第一个效果" : "效果架"),
                                         titleArea.removeFromLeft(first ? 140 : 68), 16.f, hifi::ink);
                    if (titleArea.getWidth() >= 86)
                    {
                        const auto detail = blocked ? firstEffectBlock
                            : !mode.isEmpty() ? juce::String::fromUTF8(listenOnFirstClick ? "可撤销" : "保留当前声音")
                            : liveRack ? juce::String::fromUTF8(listenOnFirstClick ? "点选即试听 · 可撤销" : "应用后试听")
                            : first ? juce::String() : directSignalCaption(titleArea.getWidth());
                        if (detail.isNotEmpty()) hifi::screenText(g, detail, titleArea, 13.f, hifi::copper);
                    }
                }
            }
            else if (directDisplay)
            {
                const int start = channelSelect.isVisible() ? channelSelect.getRight() + 8 : inspector.getX() + 8;
                const int end = findEffect.isVisible() ? findEffect.getX() : inspector.getRight();
                const juce::Rectangle<int> path(start, inspector.getY() + 4, juce::jmin(390, end - start - 8), 23);
                if (path.getWidth() >= 224 && g.clipRegionIntersects(path))
                {
                    hifi::lacquerGlass(g, path.toFloat(), 3.f);
                    auto labels = path.reduced(6, 0);
                    hifi::screenText(g, juce::String::fromUTF8("输入  →"), labels.removeFromLeft(59), 12.f, hifi::muted, juce::Justification::centred);
                    const auto end = labels.removeFromRight(59);
                    hifi::screenText(g, juce::String::fromUTF8("→  输出"), end, 12.f, hifi::muted, juce::Justification::centred);
                    const auto chain = directSignalCaption(labels.getWidth());
                    hifi::screenText(g, chain, labels, 13.f, hifi::copper, juce::Justification::centred);
                }
            }
            else if (!channelSelect.isVisible() && !shortMixerPreview())
                hifi::label(g, title, inspector.reduced(10).withHeight(21).withTrimmedRight(
                    (sendReturn.isVisible() ? sendReturn.getWidth()+6 : 0) + (findEffect.isVisible() ? findEffect.getWidth()+6 : 0)), 13, hifi::copper);
            const auto* strip = projection.strip(deskChannelId);
            const auto* channel = strip && strip->id != "OUTPUT" ? card(strip->id) : nullptr;
            const bool mutedStrip = channel && channel->state.confirmed && channel->state.mute && channel->mute.isVisible();
            if (rackMode == 0 && !source && !fxTab.isVisible() && !machineEditingContext && !singleChannel && !directDisplay)
            {
                const auto caption = guidedRouteNeedsReview() ? (strip && strip->sidechainOnlyInsert.isNotEmpty()
                    ? "效果器主输入未接" : rackIds.empty() ? "自定义接线" : "自定义接线 · 这里只显示部分效果")
                    : mixerWiringVisible ? "插入效果"
                    : mutedStrip ? (rackIds.empty() ? "添加效果后再取消静音" : "此通道已静音 · 左侧取消静音")
                    : rackIds.empty() ? "" : "插入效果  ↓";
                if (*caption != '\0')
                    hifi::screenText(g, juce::String::fromUTF8(caption), fxTab.getBounds().withWidth(252), 12, mutedStrip ? hifi::copper : hifi::ink);
            }
            else if (guidedInputSelected())
                hifi::screenText(g, juce::String::fromUTF8("输入推子调整处理前音量"),
                    fxTab.getBounds().withWidth(252), 12, hifi::ink);
            fxTab.setToggleState(rackMode == 0, juce::dontSendNotification); sendTab.setToggleState(rackMode == 3, juce::dontSendNotification);
            if (rackIds.empty() && !guidedRouteNeedsReview() && (!insertAdd.isVisible() || (rackMode == 0 && strip && strip->complex)))
            {
                const auto text = source && rackMode == 0 ? juce::String::fromUTF8("输入推子调整处理前电平。\n此入口没有前置插入槽。\n选择通道或主输出编辑插入效果。")
                    : rackMode == 0 && strip && strip->complex ? juce::String::fromUTF8(mixerWiringVisible
                        ? "此通道有自定义接线。可从“其他机器”或节点视图查看。"
                        : "此通道有自定义接线。打开右上角的“显示接线”查看。")
                    : juce::String::fromUTF8(rackMode == 0 ? "此通道没有插入效果" : rackMode == 1 ? "没有复杂接线机器" : rackMode == 3 ? "此通道没有发送" : "没有未连接机器");
                g.setFont(juce::Font(juce::FontOptions(12)));
                auto textBox = rackBayBounds.reduced(12);
                if (insertAdd.isVisible()) textBox.setTop(juce::jmax(textBox.getY(), insertAdd.getBottom()+8));
                hifi::glowFittedText(g, text, textBox.withHeight(juce::jmin(88, textBox.getHeight())), hifi::muted, juce::Justification::topLeft, 4);
            }
            const auto detail = rackMode == 1 ? juce::String::fromUTF8("保留真实接线；完整路由见节点")
                : rackMode == 2 ? juce::String::fromUTF8("这些机器尚未连接到音频图")
                : rackMode == 0 && strip && strip->complex ? juce::String::fromUTF8("复杂接线 · 此处只列可确认的串联插入")
                : selected ? selected->state.detail : juce::String();
            const bool blocked = insertAdd.isVisible() && !insertAdd.isEnabled() && insertBlockReason.isNotEmpty();
            const bool channelStatus = selected && (!selected->state.confirmed || selected->state.repairable
                || selected->state.offlineExcluded || selected->state.statusTone != 0 || selected->state.solo);
            if (!rackChainLCD.isVisible() && (!hasSimpleMixerPresentation() || blocked || channelStatus))
                hifi::screenLabel(g, blocked ? insertBlockReason : detail,
                    inspector.reduced(8).withY(inspector.getBottom() - 19).withHeight(14)
                        .withTrimmedRight(legacyClear.isVisible() && hasSimpleMixerPresentation() ? 96 : 0),
                    12.5f, blocked ? hifi::copper : hifi::muted);
            return;
        }
        hifi::inset(g, viewport.getBounds());
        // The smoked deck belongs to the fixed cabinet; machines and cables scroll over it.
        // Scrollbars stay on the bare frame metal.
        hifi::smokedInterior(g, viewport.getBounds().withSize(viewport.getMaximumVisibleWidth(), viewport.getMaximumVisibleHeight()),
                             {768.0f, 905.0f}, 1.0f, .82f);
        if (!nodeInformationOpen) return;
        hifi::controlFascia(g, inspector, false);
        juce::Graphics::ScopedSaveState inspectorClip(g); g.reduceClipRegion(inspector.reduced(7));
        const auto legend = [&](const juce::String& value, juce::Rectangle<int> area, float size, juce::Colour colour, juce::Justification alignment = juce::Justification::centredLeft)
        { hifi::glowText(g, value, area, juce::Font(juce::FontOptions(size)), colour, alignment); };
        auto* c = card(selectedId);
        auto box = inspector.reduced(12);
        if (!c) { legend( juce::String::fromUTF8("选择机器"), box.withTrimmedTop(24).withHeight(24), 15, hifi::muted); return; }
        const auto& st = c->state;
        const bool sink = st.kind == PatchGraph::Kind::sink;
        const int outPorts = sink ? 0 : 1;
        const auto role = juce::String(st.kind == PatchGraph::Kind::source ? "INPUT" : sink ? "OUTPUT" : st.kind == PatchGraph::Kind::mixer ? "SUM" : "MACHINE");

        // Nameplate: role, contact count, machine name.
        auto plate = box.removeFromTop(48);
        hifi::lacquerGlass(g, plate.toFloat(), 4.0f);
        auto plateText = plate.reduced(8, 5);
        auto roleRow = plateText.removeFromTop(13);
        hifi::screenText(g, juce::String::fromUTF8("IN ×") + juce::String(st.inputPorts) + juce::String::fromUTF8("  OUT ×") + juce::String(outPorts),
            roleRow, 9, hifi::muted, juce::Justification::centredRight);
        hifi::screenText(g, role, roleRow, 9, hifi::copper, juce::Justification::centredLeft);
        hifi::screenText(g, st.name, plateText, 16, hifi::ink, juce::Justification::centredLeft);

        // Black screen: confirmed status, gain, reported processor delay, bypass.
        box.removeFromTop(6);
        auto screen = box.removeFromTop(8 + (2 + int(st.bypass && !st.offlineExcluded) + int(st.reportedLatency.isNotEmpty())) * 15);
        g.setColour(juce::Colour(0xff060707)); g.fillRoundedRectangle(screen.toFloat(), 3.0f);
        g.setColour(juce::Colours::black.withAlpha(.70f)); g.drawRoundedRectangle(screen.toFloat().reduced(.5f), 3.0f, 1.0f);
        g.setColour(juce::Colours::white.withAlpha(.05f)); g.drawHorizontalLine(screen.getBottom(), float(screen.getX() + 3), float(screen.getRight() - 3));
        auto screenRows = screen.reduced(7, 4);
        const auto screenRow = [&](const juce::String& key, const juce::String& value, juce::Colour valueInk)
        {
            auto r = screenRows.removeFromTop(15);
            hifi::screenText(g, key, r, 9, hifi::muted, juce::Justification::centredLeft);
            hifi::screenText(g, value, r, 11, valueInk, juce::Justification::centredRight);
        };
        const auto statusText = st.status.isNotEmpty() ? st.status : juce::String::fromUTF8(st.confirmed ? "已确认" : "未确认");
        screenRow("STATUS", statusText, !st.confirmed || st.statusTone >= 2 ? hifi::copper : hifi::ink);
        screenRow("GAIN", st.gainAvailable ? juce::String(st.gainDb > 0 ? "+" : "") + juce::String(st.gainDb, 1) + " dB" : juce::String::fromUTF8("—"),
            st.confirmed ? hifi::ink : hifi::muted);
        if (st.reportedLatency.isNotEmpty()) screenRow("LATENCY", st.reportedLatency, st.confirmed ? hifi::ink : hifi::muted);
        if (st.bypass && !st.offlineExcluded) screenRow("BYPASS", juce::String::fromUTF8("增益保留"), hifi::copper);

        // Patch contacts: inputs first, stereo pairs bundled, mono legs kept per channel.
        box.removeFromTop(10);
        legend( "PATCH", box.removeFromTop(16), 9, hifi::copper);
        struct Contact { juce::String port, peer, wire; bool input; };
        std::vector<Contact> contacts; juce::Array<int> usedInputs; bool outputUsed = false;
        const auto side = [](int ch) { return juce::String(ch ? " R" : " L"); };
        for (const auto& cable : leads)
        {
            const bool in = cable.destination == selectedId;
            if (!in && cable.source != selectedId) continue;
            if (in) usedInputs.addIfNotAlreadyThere(cable.inputPort); else outputUsed = true;
            bool stereo = false;
            if (cable.sourceChannel == cable.destinationChannel)
                for (const auto& other : leads) stereo |= other.source == cable.source && other.destination == cable.destination && other.inputPort == cable.inputPort && other.sourceChannel == 1-cable.sourceChannel && other.destinationChannel == 1-cable.destinationChannel;
            if (stereo && cable.sourceChannel == 1) continue;
            const auto peerId = in ? cable.source : cable.destination;
            const auto* peer = card(peerId);
            const auto peerName = peer ? peer->deskFaceName() : peerId;
            Contact k; k.input = in; k.wire = juce::String::fromUTF8(stereo ? "L·R" : "MONO");
            if (in)
            {
                k.port = "IN " + juce::String(cable.inputPort + 1) + (stereo ? juce::String() : side(cable.destinationChannel));
                k.peer = juce::String::fromUTF8("← ") + peerName + (stereo ? juce::String() : side(cable.sourceChannel));
            }
            else
            {
                k.port = "OUT" + (stereo ? juce::String() : side(cable.sourceChannel));
                k.peer = juce::String::fromUTF8("→ ") + peerName + " / IN " + juce::String(cable.inputPort + 1) + (stereo ? juce::String() : side(cable.destinationChannel));
            }
            contacts.push_back(std::move(k));
        }
        std::stable_partition(contacts.begin(), contacts.end(), [](const Contact& k) { return k.input; });
        const int freeIn = juce::jmax(0, int(st.inputPorts) - usedInputs.size());
        const bool freeOut = outPorts > 0 && !outputUsed;
        const auto contactRow = [&](const juce::String& port, const juce::String& peer, const juce::String& wire, juce::Colour peerInk)
        {
            auto r = box.removeFromTop(17);
            g.setColour(juce::Colours::black.withAlpha(.35f)); g.drawHorizontalLine(r.getBottom() - 1, float(r.getX()), float(r.getRight()));
            legend( wire, r, 8, hifi::muted, juce::Justification::centredRight);
            legend( port, r.removeFromLeft(44), 9, hifi::copper, juce::Justification::centredLeft);
            legend( peer, r.withTrimmedRight(30), 10, peerInk, juce::Justification::centredLeft);
        };
        const int contactCapacity = box.getHeight() / 17;
        const int freeRow = (freeIn > 0 || freeOut) ? 1 : 0;
        int shown = juce::jmin(int(contacts.size()), juce::jmax(0, contactCapacity - freeRow));
        if (shown < int(contacts.size())) shown = juce::jmax(0, shown - 1);
        for (int i = 0; i < shown; ++i) contactRow(contacts[size_t(i)].port, contacts[size_t(i)].peer, contacts[size_t(i)].wire, hifi::ink);
        if (shown < int(contacts.size()) && box.getHeight() >= 17)
            contactRow("", "+" + juce::String(int(contacts.size()) - shown), "", hifi::muted);
        if (contacts.empty() && box.getHeight() >= 17 && freeRow == 0)
            contactRow("", juce::String::fromUTF8("未接线"), "", hifi::muted);
        if (freeRow && box.getHeight() >= 17)
            contactRow(juce::String::fromUTF8("空"), (freeIn > 0 ? "IN " + juce::String::fromUTF8("×") + juce::String(freeIn) : juce::String())
                + (freeIn > 0 && freeOut ? juce::String::fromUTF8(" · ") : juce::String()) + (freeOut ? "OUT" : ""), "", hifi::muted);
        if (st.detail.isNotEmpty() && box.getHeight() >= 34)
        {
            g.setFont(juce::Font(juce::FontOptions(10)));
            hifi::glowFittedText(g, st.detail, box.removeFromBottom(28), hifi::muted, juce::Justification::bottomLeft, 2);
        }
        // Leftover depth opens a small port onto the same board. It is cabinet
        // scenery, not the selected machine, and claims no state.
        if (box.getHeight() >= 64)
        {
            auto port = box.withTrimmedTop(8).withTrimmedBottom(6);
            hifi::smokedInterior(g, port.withTop(juce::jmax(port.getY(), port.getBottom() - 112)), {768.0f, 905.0f}, .5f, .74f);
        }
    }
    WorkspaceViewport viewport;
    juce::Component workspace;
    MonoPatchPanel patchPanel;
    MonoPatchPanel deskPatchPanel;
    const DeskProjection& deskProjection() const noexcept { return projection; }
    std::vector<juce::String> selectedRackInsertPath() const
    {
        return projection.insertPathIds(deskChannelId, model, leads);
    }
    struct MachineNavigationEntry
    {
        juce::String id, caption;
        int lane = -2, slot = -1;
        juce::String screenName, screenPath;
    };
    // The drawer names the same signal paths as the desk. Processor storage
    // addresses remain targets, never evidence of channel ownership or order.
    std::vector<MachineNavigationEntry> machineNavigation() const
    {
        std::vector<MachineNavigationEntry> result;
        juce::StringArray emitted;
        const auto endpoint = [&](const juce::String& id) -> const Endpoint*
        { for (const auto& item : model) if (item.id == id) return &item; return nullptr; };
        const auto channel = [&](const juce::String& id, bool screen = false)
        {
            if (id == projection.output.id) return juce::String::fromUTF8("主输出");
            const auto* item = endpoint(id);
            if (!item) return id;
            if (item->lane < 0) return item->name;
            const auto face = Card::faderCaption(item->name, item->lane);
            if (face != item->name) return face;
            // Custom names can repeat. Keep the lane number to disambiguate them.
            const auto name = juce::String(item->lane + 1).paddedLeft('0', 2) + " " + item->name;
            return screen ? juce::String::fromUTF8("通道 ") + name : name;
        };
        const auto append = [&](const juce::String& id, const juce::String& group, int ordinal,
                                const juce::String& path = {})
        {
            const auto* item = endpoint(id);
            if (!item || item->kind != PatchGraph::Kind::processor || item->slot < 0 || emitted.contains(id)) return false;
            const auto position = juce::String(ordinal).paddedLeft('0', 2);
            result.push_back({id, group + " / " + position + juce::String::fromUTF8(" · ") + item->name, item->lane, item->slot,
                              position + "  " + item->name, path.isEmpty() ? group : path});
            emitted.add(id); return true;
        };
        const auto inserts = [&](const DeskProjection::Strip& strip)
        {
            if (strip.inserts.empty()) return;
            const auto label = channel(strip.id), path = channel(strip.id, true);
            for (size_t n = 0; n < strip.inserts.size(); ++n) append(strip.inserts[n], label, int(n) + 1, path);
        };
        for (const auto& item : cards) if (item->state.id != projection.output.id)
            if (const auto* strip = projection.strip(item->state.id)) inserts(*strip);
        inserts(projection.output);
        std::map<std::pair<juce::String, juce::String>, int> sendOrdinals;
        for (const auto& send : projection.sends)
            append(send.id, channel(send.source) + " → " + channel(send.destination) + " / SEND", ++sendOrdinals[{send.source, send.destination}]);
        const auto group = [&](const auto& ids, const juce::String& title)
        { int ordinal = 0; for (const auto& id : ids) if (append(id, title, ordinal + 1)) ++ordinal; };
        group(projection.external, juce::String::fromUTF8("接线机器"));
        group(projection.waiting, juce::String::fromUTF8("未接线"));
        int other = 0;
        for (const auto& item : model) if (append(item.id, juce::String::fromUTF8("其他机器"), other + 1)) ++other;
        return result;
    }
    // Cache invalidation only: no vector or caption allocation on meter ticks.
    uint64_t machineNavigationKey() const noexcept
    {
        uint64_t key = 14695981039346656037ull;
        const auto text = [&](const juce::String& value)
        { for (const auto ch : value) key = (key ^ uint64_t(ch)) * 1099511628211ull; key *= 1099511628211ull; };
        const auto ids = [&](const auto& values) { for (const auto& id : values) text(id); key ^= 255; };
        for (const auto& item : cards) text(item->state.id);
        for (const auto& strip : projection.strips) { text(strip.id); ids(strip.inserts); }
        text(projection.output.id); ids(projection.output.inserts);
        for (const auto& send : projection.sends) { text(send.id); text(send.source); text(send.destination); }
        ids(projection.external); ids(projection.waiting); return key;
    }
    const DeskApronLayout::Result& deskApron() const noexcept { return apron; }
    int hiddenDeskRouteCount() const noexcept { return int(apron.hiddenRoutes.size()); }
    bool revealHiddenDeskRoute(int edgeIndex)
    {
        if (edgeIndex < 0 || size_t(edgeIndex) >= leads.size()) return false;
        const auto edge = leads[size_t(edgeIndex)];
        if (projection.internalRouteOwner(edge).isNotEmpty()) return revealNode(edge.destination);
        const auto shown = [&](const juce::String& id, bool output, int channel, int port)
        { for (const auto& socket : deskPatchPanel.ports()) if (socket.machine == id && socket.output == output && socket.channel == channel && socket.port == port) return socket.visible; return false; };
        if (!shown(edge.destination,false,edge.destinationChannel,edge.inputPort))
        { return revealSocket(edge.destination,false,edge.destinationChannel,edge.inputPort); }
        else if (!shown(edge.source,true,edge.sourceChannel,0))
        { return revealSocket(edge.source,true,edge.sourceChannel,0); }
        else return false;
    }
    void reconcileDeferredSliderValues()
    {
        if (!hasDeferredSliderSync) return;
        hasDeferredSliderSync = false;
        for (auto& card : cards)
            if (card->sliderSyncDeferred) card->syncSliderValues();
    }
    std::vector<std::unique_ptr<Card>> cards;
    // One resolution per finish and node type. The backgrounds contain no names,
    // control values, meters, ports, slot numbers or selection state.
    struct ProcessorBase
    {
        juce::Image image;
        juce::Rectangle<int> bounds;
        float scale = 0;
        hifi::Skin skin{};
    };
    std::array<ProcessorBase, 6> nodeBases;
    bool moving = false;
    std::pair<int, double> rackWarmupWork() const noexcept { return {rackWarmCount, rackWarmMs}; }
    std::pair<int, double> bankWarmupWork() const noexcept { return {bankWarmCount, bankWarmMs}; }
private:
    bool hasDeferredSliderSync = false;
    std::optional<MachineOpeningPointer> pointerOpening;
    struct CardRefinementTimer final : juce::Timer
    {
        explicit CardRefinementTimer(SignalCabinet& value) : owner(value) {}
        void timerCallback() override { owner.advanceCardRefinement(); }
        SignalCabinet& owner;
    };
    static CameraAwareCardCache* refinementCache(Card* c)
    { return c ? dynamic_cast<CameraAwareCardCache*>(c->getCachedComponentImage()) : nullptr; }
    struct BankWarmTimer final : juce::Timer
    {
        explicit BankWarmTimer(SignalCabinet& value) : owner(value) {}
        void timerCallback() override { owner.warmAdjacentStrip(); }
        SignalCabinet& owner;
    };
    void queueBankWarmup()
    {
        // A wheel gesture schedules once at rest. Other motion still uses
        // the paint path. A valid visible face is checked before priming.
        if (!mixerView || viewport.wheelMotionActive() || workspace.getWidth() <= viewport.getWidth()
            || mixerWiringVisible || machineEditingContext) return;
        const auto area = viewport.getViewArea();
        if (area == bankWarmArea && bankWarmWidth == workspace.getWidth()) return;
        bankWarmArea = area;
        bankWarmWidth = workspace.getWidth();
        bankWarmRemaining = 4;
        bankWarmTimer.startTimer(55);
    }
    void warmAdjacentStrip()
    {
        bankWarmTimer.stopTimer();
        const auto* peer = viewport.getPeer();
        if (!peer || peer->isMinimised() || !viewport.isShowing() || !viewport.isEnabled()
            || !mixerView || mixerWiringVisible || machineEditingContext || insertDrag.active || moving || cameraPanning
            || viewport.wheelMotionActive() || bankWarmArea != viewport.getViewArea() || bankWarmWidth != workspace.getWidth()
            || juce::ModifierKeys::getCurrentModifiersRealtime().isAnyMouseButtonDown()
            || juce::Component::getCurrentlyModalComponent() || bankWarmRemaining <= 0) return;
        Card::CardImage *visible = nullptr, *next = nullptr;
        int distance = std::numeric_limits<int>::max();
        for (const auto& c : cards)
        {
            if (c->face != Card::Face::strip || c->getParentComponent() != &workspace
                || !c->isVisible() || !c->canSeparateLights()) continue;
            auto* cache = dynamic_cast<Card::CardImage*>(c->getCachedComponentImage());
            if (!cache) continue;
            const auto box = c->getBounds();
            if (bankWarmArea.intersects(box))
            {
                if (cache->separated && !cache->needsRackRaster() && !cache->isRackPrepared()) visible = cache;
                continue;
            }
            const int gap = juce::jmax(bankWarmArea.getX()-box.getRight(), box.getX()-bankWarmArea.getRight());
            if (gap < distance && cache->needsRackRaster()) { next = cache; distance = gap; }
        }
        if (!visible || !next) return;
        // Prime only the fixed metalwork. Live gain and peak LEDs stay on
        // the normal per-paint path, including the first frame after a pan.
        const auto start = juce::Time::getMillisecondCounterHiRes();
        const juce::ScopedValueSetter<bool> plate(next->card.drawingStripFace, true);
        if (!next->primeRackRasterLike(*visible)) return;
        next->separated = true;
        ++bankWarmCount;
        bankWarmMs += juce::Time::getMillisecondCounterHiRes()-start;
        if (--bankWarmRemaining > 0) bankWarmTimer.startTimer(55);
    }
    struct RackWarmTimer final : juce::Timer
    {
        explicit RackWarmTimer(SignalCabinet& value) : owner(value) {}
        void timerCallback() override { owner.warmAdjacentRackCard(); }
        SignalCabinet& owner;
    };
    bool rackWarmupEligible() const
    {
        const auto* peer = rackBoard.getPeer();
        return isGuidedEffectsRack() && !mixerWiringVisible && !insertDrag.active
            && rackViewport.isShowing() && rackViewport.isEnabled() && rackBoard.getHeight() > rackViewport.getViewHeight()
            && peer && !peer->isMinimised();
    }
    void queueRackWarmup()
    {
        if (rackViewport.wheelMotionActive() || !rackWarmupEligible()) return;
        const auto area = rackViewport.getViewArea();
        if (area == rackWarmArea) return;
        rackWarmArea = area;
        rackWarmRemaining = 3;
        rackWarmTimer.startTimer(55);
    }
    void warmAdjacentRackCard()
    {
        rackWarmTimer.stopTimer();
        if (!rackWarmupEligible() || rackWarmRemaining <= 0 || rackWarmArea != rackViewport.getViewArea()
            || rackViewport.wheelMotionActive() || juce::ModifierKeys::getCurrentModifiersRealtime().isAnyMouseButtonDown()
            || juce::Component::getCurrentlyModalComponent()) return;
        CameraAwareCardCache* adjacent = nullptr;
        CameraAwareCardCache* visible = nullptr;
        int nearest = std::numeric_limits<int>::max(), prepared = 0;
        for (const auto& card : cards)
        {
            auto* cache = refinementCache(card.get());
            if (!cache) continue;
            if (card->getParentComponent() != &rackBoard || !card->isVisible() || !card->compactInsertRow()) continue;
            prepared += int(cache->isRackPrepared());
            const auto bounds = card->getBounds();
            if (rackWarmArea.intersects(bounds))
            {
                if (!cache->needsRackRaster() && !cache->isRackPrepared()) visible = cache;
                continue;
            }
            const int distance = juce::jmax(rackWarmArea.getY() - bounds.getBottom(), bounds.getY() - rackWarmArea.getBottom());
            if (distance >= 0 && distance <= 3 * bounds.getHeight() && distance < nearest && cache->needsRackRaster())
            { adjacent = cache; nearest = distance; }
        }
        if (!adjacent || !visible || prepared >= 3) return;
        const auto started = juce::Time::getMillisecondCounterHiRes();
        if (!adjacent->primeRackRasterLike(*visible)) return;
        ++rackWarmCount;
        rackWarmMs += juce::Time::getMillisecondCounterHiRes() - started;
        if (--rackWarmRemaining > 0 && prepared < 2) rackWarmTimer.startTimer(55);
    }
    bool refinementVisible(const Card& c) const
    {
        for (const auto* parent = static_cast<const juce::Component*>(&c); parent != nullptr; parent = parent->getParentComponent())
            if (!parent->isVisible()) return false;
        return !mixerView && c.getParentComponent() == &workspace
            && !isTerminal(c.state) && !c.getLocalBounds().isEmpty()
            && viewport.getLocalArea(&c, c.getLocalBounds()).intersects(viewport.getLocalBounds());
    }
    void cancelCardRefinement(bool requestPaint)
    {
        cardRefinementTimer.stopTimer();
        const bool hadWork = refiningCard != nullptr || !pendingCardRefinements.empty();
        if (auto* cache = refinementCache(refiningCard.getComponent())) cache->cancelFinalDensity();
        for (auto& pending : pendingCardRefinements)
            if (auto* cache = refinementCache(pending.getComponent())) cache->cancelFinalDensity();
        refiningCard = nullptr; pendingCardRefinements.clear(); refinementDeadline = refinementAckDeadline = 0;
        if (hadWork && requestPaint) repaint(viewport.getBounds());
    }
    void pruneCardRefinement()
    {
        if (refinementDeadline <= 0) return;
        const auto usable = [this](Card* c)
        { auto* cache = refinementCache(c); return c && refinementVisible(*c) && cache && cache->canDeferFinalDensity(nodeScale); };
        bool removedActive = false;
        if (refiningCard != nullptr && !usable(refiningCard.getComponent()))
        {
            if (auto* cache = refinementCache(refiningCard.getComponent())) cache->cancelFinalDensity();
            refiningCard = nullptr; refinementAckDeadline = 0; removedActive = true;
        }
        pendingCardRefinements.erase(std::remove_if(pendingCardRefinements.begin(), pendingCardRefinements.end(),
            [&](auto& pending)
            {
                if (usable(pending.getComponent())) return false;
                if (auto* cache = refinementCache(pending.getComponent())) cache->cancelFinalDensity();
                return true;
            }), pendingCardRefinements.end());
        if (refiningCard == nullptr && pendingCardRefinements.empty())
        { cardRefinementTimer.stopTimer(); refinementDeadline = refinementAckDeadline = 0; }
        else if (removedActive) cardRefinementTimer.startTimer(16);
    }
    void advanceCardRefinement()
    {
        cardRefinementTimer.stopTimer();
        if (mixerView || isTimerRunning() || cameraPanning) { cancelCardRefinement(false); return; }
        if (refinementDeadline <= 0) return;
        const auto now = juce::Time::getMillisecondCounterHiRes();
        const auto remaining = refinementDeadline - now;
        if (remaining <= 0) { cancelCardRefinement(true); return; }
        if (wheelMaterialTimer.isTimerRunning()) { cardRefinementTimer.startTimer(16); return; }
        pruneCardRefinement();
        if (refiningCard != nullptr && now >= refinementAckDeadline)
        {
            // An opaque sibling or occluded peer may never paint this Card.
            // Let it sharpen on its next paint without blocking other Cards.
            if (auto* cache = refinementCache(refiningCard.getComponent()))
            {
                // The timer can beat the queued second half of a split paint.
                // Once we release this Card that callback will skip it.
                const bool retry = cache->awaitingYieldedPaint();
                cache->cancelFinalDensity();
                if (retry) refiningCard->requestDensityPaint();
            }
            refiningCard = nullptr; refinementAckDeadline = 0;
        }
        if (refiningCard == nullptr && !pendingCardRefinements.empty())
        {
            refiningCard = pendingCardRefinements.front();
            pendingCardRefinements.erase(pendingCardRefinements.begin());
            if (auto* cache = refinementCache(refiningCard.getComponent()))
            { cache->releaseFinalDensity(); refinementAckDeadline = now + 250.0; refiningCard->requestDensityPaint(); }
        }
        // Wait for actual paint completion or this Card's single ACK deadline.
        // Repeated callbacks before either event cannot release another Card.
        if (refiningCard != nullptr)
            cardRefinementTimer.startTimer(juce::jmax(1, int(std::ceil(juce::jmin(remaining, refinementAckDeadline - now)))));
        else if (pendingCardRefinements.empty()) refinementDeadline = refinementAckDeadline = 0;
    }
    void beginCardRefinement()
    {
        cancelCardRefinement(false);
        if (mixerView || isTimerRunning() || cameraPanning) return;
        for (const auto& c : cards)
            if (refinementVisible(*c)) if (auto* cache = refinementCache(c.get()))
                if (cache->canDeferFinalDensity(nodeScale))
                { cache->deferFinalDensity(); pendingCardRefinements.emplace_back(c.get()); }
        if (pendingCardRefinements.empty()) return;
        refinementDeadline = juce::Time::getMillisecondCounterHiRes() + 2000.0 + 40.0 * pendingCardRefinements.size();
        // Fine wheel steps can arrive just after the short pose ease finishes.
        // Hold only raster density until the same quiet interval as the cables.
        // Retargeting cancels this queue, while live content still invalidates.
        if (wheelMaterialTimer.isTimerRunning())
            cardRefinementTimer.startTimer(fineWheelQuietMs + 16); // Fallback if the quiet callback is cancelled.
        else
            advanceCardRefinement();
    }
    void cardFinalDensityPainted(Card& c)
    {
        if (refiningCard.getComponent() != &c) return;
        refiningCard = nullptr; refinementAckDeadline = 0; cardRefinementTimer.stopTimer();
        if (pendingCardRefinements.empty()) refinementDeadline = 0;
        else cardRefinementTimer.startTimer(16); // Never release another Card inside this paint traversal.
    }
    void visibilityChanged() override
    {
        if (!isVisible()) { bankWarmTimer.stopTimer(); bankWarmArea = {}; }
        if (!isVisible())
        { endCameraPan(false); detachNodeCameraVBlank(); cancelCardRefinement(false); rackWarmTimer.stopTimer(); rackWarmArea = {}; }
        else if (isTimerRunning()) attachNodeCameraVBlank();
    }
    void enablementChanged() override
    {
        // An open drawer may start its own context pan after disabling controls.
        if (!isEnabled()) endCameraPan(false);
    }
    juce::Point<float> cameraCentre() const
    { return {viewport.getWidth() * .5f, viewport.getHeight() * .5f}; }
    juce::Point<float> nodeEdgePanVelocity(juce::Point<float> cursor) const
    {
        const auto area = viewport.getLocalBounds().toFloat();
        if (!area.contains(cursor)) return {}; // Fixed input and output panels keep their own controls.
        const float edge = juce::jmin(56.f, juce::jmin(area.getWidth(), area.getHeight()) * .25f);
        const auto velocity = [edge](float coordinate, float extent)
        {
            const float force = juce::jlimit(0.f, 1.f, (edge - juce::jmin(coordinate, extent - coordinate)) / edge);
            return (coordinate < extent * .5f ? -1.f : 1.f) * 860.f * force * force;
        };
        return {velocity(cursor.x, area.getWidth()), velocity(cursor.y, area.getHeight())};
    }
    juce::Point<float> boundedEdgePan(juce::Point<float> delta,
        juce::Point<float> first, juce::Point<float> last) const
    {
        const auto limit = [](float position, float step, float lower, float upper)
        {
            if (step < 0.f) return juce::jmax(step, juce::jmin(0.f, lower - position));
            return juce::jmin(step, juce::jmax(0.f, upper - position));
        };
        return nodeCameraPan + juce::Point<float>(limit(nodeCameraPan.x, delta.x, first.x, last.x),
            limit(nodeCameraPan.y, delta.y, first.y, last.y));
    }
    juce::Rectangle<float> nodeCameraContent() const
    {
        juce::Rectangle<float> content;
        for (const auto& c : cards) if (!isTerminal(c->state)) content = content.getUnion(c->getBounds().toFloat());
        // These are world-space machines only. Physical cable slack must not
        // be shrunk with this rectangle; frameCableRoom reserves screen pixels.
        return content;
    }
    juce::Rectangle<float> nodeMachineInkBounds(const Card& machine, float scale) const
    {
        auto ink = machine.getBounds().toFloat() * scale;
        const auto include = [&](bool output, int port)
        {
            for (int channel = 0; channel < 2; ++channel)
            {
                const auto point = (machine.socket(output, channel, port) + machine.getPosition().toFloat()) * scale;
                // Physical plugs stay in screen pixels while the chassis zooms.
                ink = ink.getUnion({point.x - 14, point.y - 14, 28, 46});
            }
        };
        for (int port = 0; port < machine.state.inputPorts; ++port) include(false, port);
        if (machine.state.kind != PatchGraph::Kind::sink) include(true, 0);
        return ink;
    }
    static constexpr float overviewNameScale = .60f;
    void refreshNodeTrace()
    {
        const auto* machine = card(overviewHover.isNotEmpty() ? overviewHover : selectedId);
        patchPanel.setTracedMachine(!mixerView && machine && machine->state.confirmed ? machine->state.id : juce::String());
    }
    void clearOverviewHover()
    {
        if (overviewHover.isEmpty()) return;
        overviewHover.clear();
        refreshNodeTrace();
    }
    void hideOverviewKeys()
    {
        clearOverviewHover();
        overviewKeys.setVisible(false);
    }
    bool showOverviewKeys() const
    {
        return nodeScale < overviewKeyScale && !mixerView && !machineEditingContext && nodeVisibleContext.isEmpty()
            && !moving && !cameraPanning && !isTimerRunning() && !wheelMaterialTimer.isTimerRunning()
            && !patchPanel.acceptsPointerDrag();
    }
    void layoutOverviewKeys()
    {
        if (!showOverviewKeys()) { hideOverviewKeys(); return; }
        overviewKeys.setBounds(viewport.getBounds());
        const auto room = overviewKeys.getLocalBounds().reduced(6);
        constexpr int height = 32;
        if (room.getWidth() < 102 || room.getHeight() < height) { hideOverviewKeys(); return; }
        // Reserve the actual screen-space jack targets, including edge markers.
        std::vector<juce::Rectangle<int>> taken;
        for (const auto& port : patchPanel.ports())
            if (port.presented)
                taken.push_back(overviewKeys.getLocalArea(&patchPanel, port.hitBounds.getSmallestIntegerContainer()).expanded(4));
        std::vector<std::pair<Card*, juce::Rectangle<int>>> visible;
        for (const auto& machine : cards)
        {
            if (machine->getParentComponent() != &workspace || !machine->isVisible() || isTerminal(machine->state))
            {
                if (machine->overviewKey) machine->overviewKey->setVisible(false);
                continue;
            }
            auto face = viewport.getLocalArea(machine.get(), machine->getLocalBounds());
            taken.push_back(face.expanded(3));
            if (room.contains(face.getCentre()) && machine->isEnabled()) visible.emplace_back(machine.get(), face);
            else if (machine->overviewKey) machine->overviewKey->setVisible(false);
        }
        // Leftmost machines claim the left side first when a cluster is tight.
        std::stable_sort(visible.begin(), visible.end(), [](const auto& a, const auto& b)
        { return a.second.getCentreX() < b.second.getCentreX(); });
        int shown = 0;
        for (const auto& [machine, face] : visible)
        {
            auto& key = machine->overviewKey;
            auto name = machine->state.name.replaceCharacters("\r\n\t", "   ").trim();
            if (name.isEmpty()) name = machine->patchDisplayName;
            if (std::any_of(cards.begin(), cards.end(), [&](const auto& other)
                { return other.get() != machine && other->state.name.trim().equalsIgnoreCase(machine->state.name.trim()); }))
            {
                const auto index = std::find_if(cards.begin(), cards.end(), [&](const auto& item){ return item.get() == machine; });
                name = locatorAddress(size_t(index - cards.begin())) + name;
            }
            const auto point = face.getCentre();
            const int width = juce::jlimit(102, juce::jmin(184, room.getWidth()), 44 + 10 * name.length());
            juce::Rectangle<int> slot;
            const auto tryAt = [&](int x, int y)
            {
                if (!slot.isEmpty()) return;
                juce::Rectangle<int> candidate(x, y, width, height);
                if (!room.contains(candidate)) return;
                for (auto other : taken) if (other.intersects(candidate)) return;
                slot = candidate;
            };
            // Keep labels local. In a saturated cluster use the existing name
            // picker for overflow instead of covering a plug or another machine.
            const int startY = juce::jlimit(room.getY(), room.getBottom() - height, point.y - height / 2);
            const int left = face.getX() - 30 - width, right = face.getRight() + 30;
            const bool preferLeft = point.x < room.getCentreX();
            // On a readable chassis keep the magnifier directly above its
            // owner, with a short leader clear of the wiring underneath.
            if (nodeScale >= locatorScale)
                tryAt(juce::jlimit(room.getX(), room.getRight() - width, point.x - width / 2),
                      face.getY() - 10 - height);
            for (int step : {0, -1, 1, -2, 2, -3, 3})
            {
                const int y = startY + step * (height + 6);
                tryAt(preferLeft ? left : right, y);
                tryAt(preferLeft ? right : left, y);
                if (step == 0) tryAt(point.x - width / 2, face.getY() - 28 - height);
                if (step == 1) tryAt(point.x - width / 2, face.getBottom() + 40);
                if (!slot.isEmpty()) break;
            }
            if (slot.isEmpty()) { if (key) key->setVisible(false); continue; }
            if (!key)
            {
                key = std::make_unique<Card::OverviewKey>(*machine);
                overviewKeys.addChildComponent(*key);
            }
            key->setButtonText(name);
            key->setTitle(juce::String::fromUTF8("放大 ") + machine->patchDisplayName);
            key->setTooltip(key->getTitle());
            key->setBounds(slot);
            key->setVisible(true);
            taken.push_back(slot.expanded(5));
            ++shown;
        }
        overviewKeys.setVisible(shown > 0);
        if (shown) overviewKeys.toFront(false);
        if (overviewHover.isNotEmpty())
        {
            auto* current = card(overviewHover);
            if (!current || !current->overviewKey || !current->overviewKey->isShowing()) clearOverviewHover();
        }
    }
    void paintOverviewNameplates(juce::Graphics& g) const
    {
        if (mixerView || machineEditingContext || moving || cameraPanning || isTimerRunning()
            || wheelMaterialTimer.isTimerRunning() || nodeScale >= overviewNameScale) return;
        if (overviewKeys.isVisible())
        {
            for (const auto& machine : cards)
            {
                auto* key = machine->overviewKey.get();
                if (!key || !key->isVisible()) continue;
                const auto box = key->getBounds().toFloat();
                const auto face = viewport.getLocalArea(machine.get(), machine->getLocalBounds()).toFloat();
                const auto end = box.getConstrainedPoint(face.getCentre());
                g.setColour(hifi::copper.withAlpha(.78f));
                g.drawLine({face.getConstrainedPoint(end), end}, 1.25f);
                g.fillEllipse(end.x - 2, end.y - 2, 4, 4);
            }
        }
        const auto transform = workspace.getTransform();
        juce::Graphics::ScopedSaveState layer(g);
        // Front chassis occlude the labels painted for machines behind them.
        // The overlay belongs to the camera surface, so it adds no hit targets.
        for (int index = workspace.getNumChildComponents() - 1; index >= 0 && !g.isClipEmpty(); --index)
        {
            const auto* machine = dynamic_cast<const Card*>(workspace.getChildComponent(index));
            if (!machine || !machine->isVisible()) continue;
            const auto face = machine->getBounds().transformedBy(transform);
            if (!g.clipRegionIntersects(face)) continue;
            const auto plate = face.reduced(2, 0).withY(face.getY() + juce::roundToInt(23.f * nodeScale)).withHeight(18);
            const bool labelled = overviewKeys.isVisible() && machine->overviewKey && machine->overviewKey->isVisible();
            if (!labelled && plate.getWidth() >= 46 && face.contains(plate) && g.clipRegionIntersects(plate))
            {
                g.setColour(juce::Colour(0xff0a0b0b));
                g.fillRoundedRectangle(plate.toFloat(), 2.f);
                g.setColour(hifi::copper.withAlpha(machine->state.id == selectedId ? .74f : .28f));
                g.drawRoundedRectangle(plate.toFloat().reduced(.5f), 2.f, 1.f);
                // Changing zoom makes new glyph widths. Build the masks in memory
                // instead of reading back a render target for each machine.
                hifi::screenText(g, machine->state.name, plate.reduced(3, 0), 12.f,
                    machine->state.confirmed ? hifi::ink : hifi::muted, juce::Justification::centred, 1, true);
            }
            g.excludeClipRegion(face);
        }
    }
    float shortCableDrop() const noexcept
    {
        return nodeVisibleContext.isEmpty() && viewport.getHeight() < 352 ? viewport.getHeight() * .2f : -1.f;
    }
    float frameCableRoom() const
    {
        if (leads.empty()) return 0.f;
        if (const auto drop = shortCableDrop(); drop >= 0.f) return drop + 22.f;
        // In the short read-only context, machine identity takes priority over
        // fitting every hanging cable. The real wire remains clipped, not altered.
        return nodeVisibleContext.isEmpty() ? juce::jmin(184.f, float(juce::jmax(0, viewport.getHeight() - 64)))
                                           : juce::jmin(184.f, viewport.getHeight() * .2f);
    }
    juce::Point<float> frameCameraCentre() const
    { return {viewport.getWidth() * .5f, (viewport.getHeight() - frameCableRoom()) * .5f}; }
    void updateCameraCaption()
    {
        if (mixerView || nodeScale <= 0) return;
        patchPanel.setCaptionBounds(viewport.getBounds().reduced(12));
        if (!nodeOverview) nodeDetailView.reset();
        updateNodeOverviewButton();
        // The percentage is a settled camera reading. Updating the label and
        // its accessibility description on every animation frame competes
        // with painting the moving rack. Keep the small-card hint responsive.
        if (cameraHintTiny != tinyNodeOverview()
            || (!isTimerRunning() && cameraHintPercent != juce::roundToInt(nodeScale * 100.f)))
            refreshAddHint();
    }
    void updateNodeOverviewButton()
    {
        const bool canReturn = nodeOverview && nodeDetailView.has_value();
        if (canReturn == nodeDetailReturnShown) return;
        nodeDetailReturnShown = canReturn;
        overviewButton.setButtonText(juce::String::fromUTF8(canReturn ? "返回原视角" : "查看全部"));
        overviewButton.setTooltip(juce::String::fromUTF8(canReturn
            ? "返回查看全部之前的缩放和位置（0）。"
            : "0 切换全图和原视角，Home 查看全部，1 恢复原尺寸。"));
    }
    void showNodeOverview(bool allowReturn)
    {
        if (mixerView || moving || cameraPanning || patchPanel.acceptsPointerDrag() || cards.empty()
            || viewport.getWidth() <= 0 || viewport.getHeight() <= 0) return;
        if (allowReturn && nodeOverview && nodeDetailView)
        {
            const auto detail = *nodeDetailView;
            nodeDetailView.reset();
            nodeOverview = false;
            updateNodeOverviewButton();
            requestNodeCamera(detail.scale, detail.worldCentre, cameraCentre(), true);
            return;
        }
        if (!nodeOverview) nodeDetailView = NodeDetailView{nodeScale, (nodeCameraPan + cameraCentre()) / nodeScale};
        frameNodeCamera(true);
        updateNodeOverviewButton();
    }
    bool nodeCameraVBlankAvailable() const
    {
        const auto* peer = getPeer();
        if (!peer || !isShowing()) return false;
       #if JUCE_WINDOWS
        // An embedded peer's native host may be hidden while every JUCE
        // ancestor remains visible. isShowing() alone cannot detect parking.
        return IsWindowVisible(static_cast<HWND>(peer->getNativeHandle())) != FALSE;
       #else
        return true;
       #endif
    }
    void attachNodeCameraVBlank()
    {
        if (cameraVBlank || !isTimerRunning() || !nodeCameraVBlankAvailable()) return;
        cameraVBlank = std::make_unique<juce::VBlankAttachment>(this, [this](double timestamp)
        {
            if (!isTimerRunning() || !nodeCameraVBlankAvailable()) return;
            juce::ScopedValueSetter<bool> dispatch(cameraVBlankDispatching, true);
            advanceNodeCameraFromVBlank(timestamp, juce::Time::getMillisecondCounterHiRes());
        });
    }
    void detachNodeCameraVBlank()
    {
        cameraVBlankClockValid = false;
        if (!cameraVBlank) return;
        if (!cameraVBlankDispatching) { cameraVBlank.reset(); return; }
        // Finishing can occur inside VBlankAttachment's std::function. Leave
        // that call before destroying it; a retarget keeps its live attachment.
        if (cameraVBlankDetachQueued) return;
        cameraVBlankDetachQueued = true;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        juce::MessageManager::callAsync([safe]
        {
            if (!safe) return;
            safe->cameraVBlankDetachQueued = false;
            if (!safe->isTimerRunning() || !safe->nodeCameraVBlankAvailable()) safe->detachNodeCameraVBlank();
        });
    }
    void startNodeCameraDriver()
    {
        hideOverviewKeys();
        cameraVBlankClockValid = false;
        cameraAdvancedAt = juce::Time::getMillisecondCounterHiRes();
        // Keep the existing activity/pinning contract. Timer is also the
        // finite no-peer/hidden/missing-VBlank fallback, not a second pose clock.
        startTimerHz(60); attachNodeCameraVBlank();
    }
    bool nodeCameraVBlankRecent(double now) const
    {
        const auto mapped = cameraVBlankLocalOrigin + (cameraVBlankLastStamp - cameraVBlankStampOrigin) * 1000.0;
        return cameraVBlankClockValid && now >= cameraVBlankReceivedAt && now - cameraVBlankReceivedAt < 50.0
            && now - mapped < 50.0;
    }
    void advanceNodeCameraFromVBlank(double timestamp, double receivedAt)
    {
        if (!isTimerRunning() || !std::isfinite(timestamp) || !std::isfinite(receivedAt)) return;
        if (cameraVBlankClockValid && (timestamp <= cameraVBlankLastStamp || receivedAt < cameraVBlankReceivedAt))
        { cameraVBlankClockValid = false; return; }
        auto mapped = cameraVBlankClockValid
            ? cameraVBlankLocalOrigin + (timestamp - cameraVBlankStampOrigin) * 1000.0 : receivedAt;
        if (!cameraVBlankClockValid || !std::isfinite(mapped) || mapped > receivedAt + 50.0)
        {
            // A replacement clock origin must not finish a gesture early. Late
            // delivery keeps its mapped phase; Recent lets Timer recover if the
            // display timestamp, rather than just its arrival, becomes stale.
            cameraVBlankStampOrigin = timestamp; cameraVBlankLocalOrigin = receivedAt; mapped = receivedAt;
        }
        cameraVBlankLastStamp = timestamp; cameraVBlankReceivedAt = receivedAt; cameraVBlankClockValid = true;
        // The public timestamp is monotonic seconds, with no required epoch in
        // common with Time's milliseconds. Only relative deltas cross clocks.
        advanceNodeCameraAt(mapped);
    }
    void advanceNodeCameraAt(double now)
    {
        // A delayed display callback may arrive after the fallback timer has
        // already presented that pose. Reprojecting the jacks would repaint
        // the same frame and reset cable geometry without moving the camera.
        if (!isTimerRunning() || !std::isfinite(now) || now <= cameraAdvancedAt) return;
        cameraAdvancedAt = now;
        const auto progress = juce::jlimit(0.0, 1.0, (now - cameraStartedAt) / cameraDurationMs);
        // The easing curve is an interpolation only. A log/exp round trip on
        // the last frame can strand the camera one float away from its target.
        if (progress >= 1.0)
        {
            applyNodeCamera(cameraTargetScale, cameraWorldAnchor, cameraScreenTo);
            stopNodeCamera(true, true);
            return;
        }
        const auto rest = 1.0 - progress;
        const auto eased = float(1.0 - rest * rest * rest);
        const auto scale = std::exp(std::log(cameraStartScale) + (std::log(cameraTargetScale) - std::log(cameraStartScale)) * eased);
        applyNodeCamera(scale, cameraWorldAnchor, cameraScreenFrom + (cameraScreenTo - cameraScreenFrom) * eased);
    }
    void finishFineWheel()
    {
        if (!wheelMaterialTimer.isTimerRunning()) return;
        wheelMaterialTimer.stopTimer();
        // Let the full wiring and nameplates present before touching the first
        // machine raster. Otherwise both timers put their peak on one paint.
        if (!isTimerRunning() && refiningCard == nullptr && !pendingCardRefinements.empty())
            cardRefinementTimer.startTimer(16);
        layoutOverviewKeys();
        if (!isTimerRunning() && !cameraPanning && !moving && nodeScale < overviewNameScale)
            nodeCameraLayer.repaint();
    }
    void stopNodeCamera(bool finishRaster = true, bool reachedTarget = false)
    {
        const bool animated = isTimerRunning();
        stopTimer(); detachNodeCameraVBlank(); cameraTargetScale = nodeScale;
        if (animated) updateCameraCaption();
        if (!reachedTarget) finishFineWheel();
        if (animated) layoutOverviewKeys();
        if (!cameraPanning && !moving && !wheelMaterialTimer.isTimerRunning()) patchPanel.setNavigationPaintMode(false);
        if (!finishRaster) cancelCardRefinement(false);
        else if (animated) { beginCardRefinement(); repaint(viewport.getBounds()); }
    }
    void updateNodeTransform()
    {
        // Keep the viewed component stationary. Translating its grandchild
        // cannot enter Viewport's content-size/clamping feedback loop.
        workspace.setTransform(juce::AffineTransform::scale(nodeScale).translated(-nodeCameraPan.x, -nodeCameraPan.y));
    }
    void presentNodeCamera(float scale, juce::Point<float> position, bool followingPointer = false)
    {
        if (mixerView || !std::isfinite(scale) || scale <= 0.f || !std::isfinite(position.x) || !std::isfinite(position.y)) return;
        juce::ScopedValueSetter<bool> applying(applyingNodeCamera, true);
        const auto previousScale = nodeScale;
        nodeScale = juce::jlimit(.01f, 2.f, scale); nodeCameraPan = position;
        patchPanel.setNavigationPaintMode(isTimerRunning() || cameraPanning || followingPointer);
        if (!isTimerRunning()) cameraTargetScale = nodeScale;
        updateNodeTransform();
        patchPanel.setViewScale(1.f);
        updateCameraCaption();
        projectNodeSockets(true, {}, followingPointer);
        if (!isTimerRunning() && nodeScale != previousScale) beginCardRefinement();
        else if (!isTimerRunning()) pruneCardRefinement();
    }
    void applyNodeCamera(float scale, juce::Point<float> world, juce::Point<float> screen)
    {
        if (!std::isfinite(scale) || scale <= 0.f || !std::isfinite(world.x) || !std::isfinite(world.y)
            || !std::isfinite(screen.x) || !std::isfinite(screen.y)) return;
        scale = juce::jlimit(.01f, 2.f, scale);
        presentNodeCamera(scale, world * scale - screen);
    }
    void requestNodeCamera(float scale, juce::Point<float> world, juce::Point<float> screen, bool animate,
                           double durationMs = nodeCameraEaseMs)
    {
        if (moving || patchPanel.acceptsPointerDrag()) return; // The held chassis or plug owns the gesture.
        if (!std::isfinite(scale) || !std::isfinite(world.x) || !std::isfinite(world.y)
            || !std::isfinite(screen.x) || !std::isfinite(screen.y)) return;
        if (!nodeOverview) nodeDetailView.reset();
        updateNodeOverviewButton();
        const auto target = juce::jlimit(.01f, 2.f, scale);
        const auto from = world * nodeScale - nodeCameraPan;
        if (!animate || reduceCameraMotion || (std::abs(target - nodeScale) < .00001f && from.getDistanceFrom(screen) < 1.f))
        {
            stopNodeCamera(false);
            applyNodeCamera(target, world, screen);
            if (refinementDeadline <= 0) beginCardRefinement();
            repaint(viewport.getBounds());
            return;
        }
        cancelCardRefinement(false);
        cameraStartScale = nodeScale;
        cameraTargetScale = target;
        cameraWorldAnchor = world;
        cameraScreenFrom = from;
        cameraScreenTo = screen;
        cameraDurationMs = durationMs;
        cameraStartedAt = juce::Time::getMillisecondCounterHiRes();
        // Keep the pending display callback when consecutive wheel events
        // retarget the curve. The new segment starts from the presented pose.
        if (isTimerRunning()) cameraAdvancedAt = cameraStartedAt;
        else startNodeCameraDriver();
    }
    void frameNodeCamera(bool animate)
    {
        if (mixerView || moving || cards.empty()) return;
        firstViewEligible = firstViewPending = false; nodeOverview = true;
        requestNodeCamera(overviewScaleFor(), nodeCameraContent().getCentre(), frameCameraCentre(), animate);
    }
    bool cameraSurface(const juce::MouseEvent& event, bool cardFace, bool bubbledWheel = false)
    {
        const auto* target = event.originalComponent;
        if (mixerView && target == this)
        {
            const auto point = event.getEventRelativeTo(this).position.toInt();
            return point.y >= 46 && point.y < getHeight() - 8 && !inspector.contains(point) && !patchViewport.getBounds().contains(point);
        }
        // Only wheel events already forwarded by their own control reach this
        // path. A passive label/button chain may belong to the same chassis;
        // sliders, combo boxes, editors and unknown wrappers retain ownership.
        bool passiveWheel = false;
        if (bubbledWheel && cardFace && target && target->findParentComponentOfClass<Card>())
        {
            if (mixerView)
            {
                const auto* name = dynamic_cast<const Card::Nameplate*>(target);
                const auto* strip = name ? dynamic_cast<const Card*>(name->getParentComponent()) : nullptr;
                passiveWheel = strip && strip->face == Card::Face::strip && !name->isBeingEdited();
            }
            else
            {
                passiveWheel = true;
                for (auto* part = target; part && !dynamic_cast<const Card*>(part); part = part->getParentComponent())
                    if (!dynamic_cast<const juce::Label*>(part) && !dynamic_cast<const juce::Button*>(part))
                    { passiveWheel = false; break; }
            }
        }
        if (target != &workspace && target != &nodeCameraLayer && target != &viewport
            && !(cardFace && (dynamic_cast<const Card*>(target) || passiveWheel))) return false;
        if (mixerView) return true;
        // Keep the actual input/output socket hit areas independent of the
        // camera, even when wiring is disabled. Obscured or folded jacks
        // cannot claim the camera gesture on the visible surface above them.
        return !patchPanel.hasSocketAt(event.getEventRelativeTo(&patchPanel).position);
    }
    bool cameraWheel(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel)
    {
        if (moving || cameraPanning || event.mods.isAnyMouseButtonDown() || !std::isfinite(wheel.deltaY)
            || !std::isfinite(wheel.deltaX) || !cameraSurface(event, true, true)) return false;
        return wheelCameraAt(event.getEventRelativeTo(&viewport).position,wheel);
    }
    void beginCameraPan(juce::Point<float> screen)
    {
        viewport.stopWheelMotion(); stopNodeCamera(false);cameraPanning=true;
        hideOverviewKeys();
        if (!mixerView)
        {
            nodeOverview = firstViewPending = firstViewEligible = false;
            updateCameraCaption();
        }
        cameraDragPointer=screen;cameraDragView=mixerView?viewport.getViewPosition().toFloat():nodeCameraPan;
        viewport.setMouseCursor(juce::MouseCursor::DraggingHandCursor);
    }
    void updateCameraPan(juce::Point<float> screen)
    {
        if (!cameraPanning || moving || !std::isfinite(screen.x) || !std::isfinite(screen.y)) return;
        const auto position=cameraDragView-(screen-cameraDragPointer);
        if (mixerView) viewport.setViewPosition(juce::roundToInt(cameraDragView.x) - juce::roundToInt(screen.x-cameraDragPointer.x), 0);
        else if (position != nodeCameraPan) presentNodeCamera(nodeScale, position);
    }
    void endCameraPan(bool finishRaster = true)
    {
        const bool wasPanning = cameraPanning;
        cameraPanning=false;viewport.setMouseCursor(juce::MouseCursor::NormalCursor);
        if (wasPanning && !isTimerRunning() && !moving) patchPanel.setNavigationPaintMode(false);
        // Keep warm density throughout the gesture; sharpen only once it ends.
        // Hidden/geometry-changing aborts must not start background refinement.
        if (wasPanning && finishRaster && !mixerView && isVisible())
        {
            layoutOverviewKeys();
            if (!getPeer() || nodeCameraVBlankAvailable()) beginCardRefinement();
            if (nodeScale < overviewNameScale) nodeCameraLayer.repaint();
        }
    }
    bool wheelCameraAt(juce::Point<float> screen,const juce::MouseWheelDetails& wheel)
    {
        if(moving || cameraPanning || !std::isfinite(wheel.deltaX) || !std::isfinite(wheel.deltaY)
            || !std::isfinite(screen.x) || !std::isfinite(screen.y)
            || (!mixerView && !viewport.getLocalBounds().toFloat().contains(screen)))return false;
        if (mixerView) return viewport.scrollHorizontally(wheel, !reduceCameraMotion, hasSimpleMixerPresentation());
        if (std::abs(wheel.deltaX) > std::abs(wheel.deltaY))
        {
            const bool direct = wheel.isSmooth || wheel.isInertial;
            const bool continuing = isTimerRunning() && !direct;
            auto scale = continuing ? cameraTargetScale : nodeScale;
            auto pan = continuing ? cameraWorldAnchor * scale - cameraScreenTo : nodeCameraPan;
            const auto dx = -juce::jlimit(-1.f, 1.f, wheel.deltaX) * 320.f;
            if (continuing && (pan.x + dx - nodeCameraPan.x) * dx < 0.f)
            {
                scale = nodeScale;
                pan = nodeCameraPan;
            }
            pan.x += dx;
            nodeOverview = false; firstViewPending = firstViewEligible = false;
            const auto duration = WorkspaceViewport::isWheelDetent(wheel, wheel.deltaX) ? nodeCameraEaseMs : fineWheelEaseMs;
            requestNodeCamera(scale, (pan + screen) / scale, screen, !direct, duration);
            return true;
        }
        if (wheel.deltaY == 0.f) return false;
        // Accumulate wheel deltas against the target and ease from the presented
        // pose. Fine wheel input retargets more often and needs a shorter tail.
        // Use the unrounded product while wheel targets remain consecutive.
        // Inverse gestures then land exactly on the earlier raster density.
        // A new fit, keyboard zoom or interrupted animation rebases the product.
        const double base = float(preciseWheelScale) == cameraTargetScale ? preciseWheelScale : double(cameraTargetScale);
        const auto factor = std::exp(double(juce::jlimit(-1.f, 1.f, wheel.deltaY)) * 1.6);
        // Reversals must turn at the image under the pointer. Preserve exact
        // inverse notches if the old destination is no longer ahead of us.
        const bool opposite = isTimerRunning() && (base * factor - double(nodeScale)) * wheel.deltaY < 0.;
        const auto next = juce::jlimit(double(.01f), 2.0, (opposite ? double(nodeScale) : base) * factor);
        const auto target = float(next);
        // Further notches at the zoom limit leave the current easing intact.
        if (target == cameraTargetScale) return true;
        const auto world = (nodeCameraPan + screen) / nodeScale;
        nodeOverview = false; firstViewPending = firstViewEligible = false;
        const auto duration = WorkspaceViewport::isWheelDetent(wheel, wheel.deltaY) ? nodeCameraEaseMs : fineWheelEaseMs;
        requestNodeCamera(target, world, screen, true, duration);
        if (target == cameraTargetScale) preciseWheelScale = next;
        // A fine wheel stream can pause longer than the short pose animation.
        // Let the pose finish on time; restore cable detail once the input is quiet.
        if (isTimerRunning() && duration == fineWheelEaseMs) wheelMaterialTimer.startTimer(fineWheelQuietMs);
        return true;
    }
    void timerCallback() override
    {
        if (!isTimerRunning()) return;
        if (nodeCameraVBlankAvailable()) attachNodeCameraVBlank(); else detachNodeCameraVBlank();
        const auto now = juce::Time::getMillisecondCounterHiRes();
        if (!nodeCameraVBlankRecent(now)) advanceNodeCameraAt(now);
    }
    bool isDeskChannel(const juce::String& id) const
    {
        const auto* c = card(id);
        return c && (c->state.kind == PatchGraph::Kind::source || projection.strip(id));
    }
    static bool isInsertChannel(const Card& card)
    {
        return card.state.confirmed && (card.face == Card::Face::output
            || (card.face == Card::Face::strip && card.state.kind == PatchGraph::Kind::mixer && card.state.lane >= 0));
    }
    bool isPreviewChannel(const Card& card) const
    {
        return mixerView && machineEditingContext && editingMachineId.isNotEmpty() && isInsertChannel(card);
    }
    bool canDragInsert(const Card& c) const
    {
        if (!mixerView || rackMode!=0 || (!creationEnabled && !canOfferLiveInsertMove(c))
            || machineEditingContext || !actions.moveInsert || guidedRouteNeedsReview()
            || !isEnabled() || !c.isEnabled() || !c.state.confirmed || c.face!=Card::Face::insert
            || c.getParentComponent()!=&rackBoard) return false;
        const auto* strip=projection.strip(deskChannelId);
        return strip && strip->inserts.size()>1 && std::find(strip->inserts.begin(),strip->inserts.end(),c.state.id)!=strip->inserts.end();
    }
    bool insertDragCurrent() const
    {
        const auto* source=card(insertDrag.id); const auto* strip=projection.strip(insertDrag.anchor);
        if (!(insertDrag.active && source && source==insertDrag.source.getComponent() && canDragInsert(*source)
            && (!actions.liveInsertChangeReady || actions.liveInsertChangeReady())
            && !moving && !cameraPanning && !isCurrentlyBlockedByAnotherModalComponent()
            && deskChannelId==insertDrag.anchor && strip && strip->inserts==insertDrag.order
            && rackViewport.getBounds()==insertDrag.viewportBounds && rackBoard.getWidth()==insertDrag.boardWidth)) return false;
        for (const auto& snapshot : insertDrag.rows)
        {
            const auto* row = snapshot.card.getComponent();
            if (!row || row->getParentComponent() != &rackBoard || row->getBounds() != snapshot.bounds) return false;
        }
        return true;
    }
    juce::Rectangle<int> insertMarkerBounds() const
    {
        return insertDrag.active && insertDrag.moved && insertDrag.valid && insertDrag.from!=insertDrag.to
            ? juce::Rectangle<int>(0,juce::roundToInt(insertDrag.line)-6,rackBoard.getWidth(),12).getIntersection(rackBoard.getLocalBounds())
            : juce::Rectangle<int>();
    }
    juce::Rectangle<int> insertReadoutBounds() const
    {
        if (insertMarkerBounds().isEmpty()) return {};
        return rackdrop::badge(rackViewport.getViewArea().getIntersection(rackBoard.getLocalBounds()),
                               insertDrag.press.x, insertDrag.pointer.y);
    }
    // Redraw only grips that change direction or enter/leave the preview.
    // Cache and row geometry stay valid throughout the drag, even on scroll.
    void insertShiftLights(int before, int after, juce::Graphics* paint = nullptr)
    {
        const int from = insertDrag.from;
        if (before == after || !isGuidedEffectsRack()) return;
        for (int n = juce::jmin(before, after); n <= juce::jmax(before, after); ++n)
        {
            const int direction = rackdrop::shift(n, from, after);
            if (direction == rackdrop::shift(n, from, before)) continue;
            auto& row = insertDrag.rows[size_t(n)];
            if (const auto* slot = row.card.getComponent(); slot && slot->handle.rackGrip && slot->handle.isVisible())
            {
                const auto area = slot->handle.getBounds().translated(row.bounds.getX(), row.bounds.getY());
                if (!paint) rackBoard.repaint(area);
                else if (direction && paint->clipRegionIntersects(area)) rackdrop::paintShift(*paint, area, direction);
            }
        }
    }
    void releaseInsertBadge()
    {
        if (auto* theme = dynamic_cast<hifi::LookAndFeel*>(&rackBoard.getLookAndFeel()))
            theme->motion.read(rackBoard, false, false, -1.f, true);
    }
    void cancelInsertDrag(bool returnToStart = false)
    {
        if (!insertDrag.active) return;
        const auto damage=insertMarkerBounds(); auto source=insertDrag.source;
        const auto readout = insertDrag.readout;
        if (!damage.isEmpty()) insertShiftLights(insertDrag.to, insertDrag.from);
        if (!readout.isEmpty()) releaseInsertBadge();
        // Only explicit cancellation belongs to the original viewport.
        // A graph refresh or view change must keep its own scroll position.
        const int start = insertDrag.startY;
        const bool restore = returnToStart && insertDrag.moved && insertDragCurrent();
        if (insertDrag.fromName && source) source->nameplate.primaryPress = false;
        if (insertDrag.scroll.direction != 0) juce::Component::beginDragAutoRepeat(0);
        insertDrag={};
        if (restore) rackViewport.setViewPosition(0, start);
        if (!damage.isEmpty()) rackBoard.repaint(damage);
        if (!readout.isEmpty()) rackBoard.repaint(readout);
        if (source) source->repaint();
    }
    void updateInsertDrop()
    {
        if (!insertDragCurrent()) { cancelInsertDrag(); return; }
        const auto old=insertMarkerBounds();
        const int before = old.isEmpty() ? insertDrag.from : insertDrag.to;
        insertDrag.valid=juce::Rectangle<float>(0,0,float(rackViewport.getViewWidth()),float(rackViewport.getViewHeight())).contains(insertDrag.pointer);
        const float y=insertDrag.pointer.y+float(rackViewport.getViewPositionY());
        int target=0; Card* after=nullptr; Card* last=nullptr;
        for (const auto& snapshot : insertDrag.rows)
        {
            auto* row = snapshot.card.getComponent();
            if (row == insertDrag.source.getComponent()) continue;
            if (!row || !row->isVisible()) { cancelInsertDrag(); return; }
            if (y>=float(row->getBounds().getCentreY())) ++target;
            else if (!after) after=row;
            last=row;
        }
        insertDrag.to=target;
        insertDrag.line=juce::jlimit(1.f,float(juce::jmax(2,rackBoard.getHeight()-2)),float(after ? after->getY()-1 : last ? last->getBottom()+1 : 1));
        const auto next = insertMarkerBounds();
        insertShiftLights(before, next.isEmpty() ? insertDrag.from : insertDrag.to);
        // The viewport has already moved in its changed callback. Invalidate
        // the previous board coordinates, not the old slot in the new view.
        const auto readout = insertReadoutBounds();
        if (readout != insertDrag.readout || (!readout.isEmpty() && before != insertDrag.to))
        {
            if (!insertDrag.readout.isEmpty()) rackBoard.repaint(insertDrag.readout);
            if (readout.isEmpty()) releaseInsertBadge();
            insertDrag.readout = readout;
            if (!readout.isEmpty()) rackBoard.repaint(readout);
        }
        if (old == next) return;
        if (!old.isEmpty()) rackBoard.repaint(old);
        if (!next.isEmpty()) rackBoard.repaint(next);
    }
    struct InsertEdgeScroll
    {
        int direction = 0;
        double lastMs = 0, fraction = 0;

        // Integrate distance, not mouse messages. Discard time outside the
        // edge and cap stalls so a delayed frame cannot skip an entire row.
        int advance(double depth, double nowMs)
        {
            const int sign = (depth > 0) - (depth < 0);
            const double elapsed = juce::jlimit(0., 50., nowMs - lastMs);
            lastMs = nowMs;
            if (sign != direction) { direction = sign; fraction = 0; return 0; }
            if (sign == 0) return 0;
            const double pixelsPerSecond = 40. + 360. * depth * depth;
            fraction += elapsed * pixelsPerSecond / 1000.;
            const int pixels = int(fraction);
            fraction -= pixels;
            return sign * pixels;
        }
    };
    void scrollInsertAtEdge(juce::Point<float> point)
    {
        const int y = rackViewport.getViewPositionY();
        const int height = rackViewport.getViewHeight();
        const int bottom = juce::jmax(0, rackBoard.getHeight() - height);
        double depth = 0;
        if (bottom > 0 && juce::Rectangle<float>(0,0,float(rackViewport.getViewWidth()),float(height)).contains(point))
        {
            const double band = juce::jmin(24., height * .5);
            if (point.y < band && y > 0) depth = point.y / band - 1.;
            else if (point.y > height - band && y < bottom) depth = 1. - (height - point.y) / band;
        }
        auto& scroll = insertDrag.scroll;
        const bool repeating = scroll.direction != 0;
        const int pixels = scroll.advance(depth, juce::Time::getMillisecondCounterHiRes());
        if (repeating != (scroll.direction != 0))
            juce::Component::beginDragAutoRepeat(repeating ? 0 : 16);
        if (pixels != 0) rackViewport.setViewPosition(0, juce::jlimit(0, bottom, y + pixels));
    }
    void insertHandleGesture(const juce::String& id,int phase,juce::Point<float> point, bool fromName = false)
    {
        if (phase==0)
        {
            cancelInsertDrag(); auto* source=card(id);
            if (!source || !canDragInsert(*source) || moving || cameraPanning || isCurrentlyBlockedByAnotherModalComponent()
                || (actions.liveInsertChangeReady && !actions.liveInsertChangeReady())
                || source->nameplate.isBeingEdited()) return;
            if (!fromName) select(id); // The nameplate has already selected the row.
            const auto* strip=projection.strip(deskChannelId); if (!strip) return;
            insertDrag.fromName = fromName;
            insertDrag.id=id; insertDrag.anchor=deskChannelId; insertDrag.order=strip->inserts;
            insertDrag.startY = rackViewport.getViewPositionY();
            insertDrag.viewportBounds=rackViewport.getBounds(); insertDrag.boardWidth=rackBoard.getWidth();
            insertDrag.rows.reserve(insertDrag.order.size());
            for (const auto& machine : insertDrag.order)
            {
                auto* row = card(machine);
                if (!row) { insertDrag = {}; return; }
                insertDrag.rows.push_back({row, row->getBounds()});
            }
            insertDrag.from=insertDrag.to=int(std::find(strip->inserts.begin(),strip->inserts.end(),id)-strip->inserts.begin());
            insertDrag.press=insertDrag.pointer=point; insertDrag.source=source; insertDrag.commit=actions.moveInsert; insertDrag.active=true;
            return;
        }
        if (!insertDrag.active || insertDrag.id!=id) return;
        if (!insertDragCurrent()) { cancelInsertDrag(); return; }
        insertDrag.pointer=point;
        if (phase==1 && !insertDrag.moved && point.getDistanceFrom(insertDrag.press)>=5.f)
        { insertDrag.moved=true; if (insertDrag.source) insertDrag.source->repaint(); }
        if (phase==1 && insertDrag.moved) scrollInsertAtEdge(point);
        updateInsertDrop();
        if (phase!=2 || !insertDrag.active) return;
        const bool commit=insertDrag.moved && insertDrag.valid && insertDrag.from!=insertDrag.to;
        const auto callback=insertDrag.commit; const auto anchor=insertDrag.anchor; const auto machine=insertDrag.id;
        const int delta=insertDrag.to-insertDrag.from;
        cancelInsertDrag(!commit);
        if (commit && callback) callback(anchor,machine,delta);
    }
    void paintCompactRackMeters(juce::Graphics& g) const
    {
        // The fixed well belongs to the cached card. Draw the changing ink in
        // board coordinates so a meter tick can reuse the whole faceplate.
        for (auto* child : rackBoard.getChildren())
        {
            const auto* row = static_cast<const Card*>(child);
            if (!row->isVisible() || !row->usesRackMeterOverlay()) continue;
            const auto box = row->deskMeterBox().translated(row->getX(), row->getY());
            if (g.clipRegionIntersects(box.expanded(2))) row->paintRowMeter(g, box);
        }
    }
    void paintInsertDrop(juce::Graphics& g)
    {
        if (!insertDrag.active || !insertDrag.moved) return;
        auto* source = insertDrag.source.getComponent();
        if (source && g.clipRegionIntersects(source->getBounds()))
        {
            g.setColour(juce::Colours::black.withAlpha(.47f));
            g.fillRoundedRectangle(source->getBounds().toFloat().reduced(2.f), 3.f);
        }
        if (insertMarkerBounds().isEmpty()) return;
        insertShiftLights(insertDrag.from, insertDrag.to, &g);
        const float y=insertDrag.line;
        g.setColour(hifi::copper.withAlpha(.16f)); g.fillRoundedRectangle(3,y-3,float(rackBoard.getWidth()-6),6,2);
        g.setColour(hifi::copper); g.fillRect(3.f,y-1.f,float(rackBoard.getWidth()-6),2.f);
        juce::Path ends; ends.addTriangle(3,y-4,3,y+4,9,y);
        const float right=float(rackBoard.getWidth()-3); ends.addTriangle(right,y-4,right,y+4,right-6,y);
        g.fillPath(ends);

        const auto box = insertDrag.readout;
        if (!source || box.isEmpty() || !g.clipRegionIntersects(box)) return;
        const auto lift = hifi::controlPose(rackBoard, !reduceCameraMotion, false, -1.f, box).light;
        rackdrop::paintBadge(g, box, source->deskFaceName(), source->state.symbol,
                             insertDrag.from, insertDrag.to, reduceCameraMotion ? 1.f : lift);
    }
    bool hasCardMenu(const Card& c) const
    {
        const bool guarded = c.face == Card::Face::insert && guidedRouteNeedsReview();
        return (creationEnabled && ((c.state.duplicable && actions.duplicate) || (c.state.replaceable && actions.replace)))
            || (!guarded && c.state.removable && actions.remove)
            || (c.state.renamable && actions.rename)
            || (!guarded && c.face == Card::Face::insert
                && ((actions.moveInsert && !actions.liveInsertChangeReady) || actions.removeInsert || canAddBeforeInsert(c)))
            || canOfferLiveInsertRemoval(c) || (!guarded && canOfferParallelMove(c)) || c.canToggleUtilities();
    }
    bool canOfferLiveInsertRemoval(const Card& c) const
    {
        if (!actions.removeLiveInsert || !hasGuidedRackInsertionTarget() || c.face != Card::Face::insert
            || !c.state.confirmed || !c.state.editable || c.state.offlineExcluded) return false;
        const auto* strip = projection.strip(deskChannelId);
        return strip && std::find(strip->inserts.begin(), strip->inserts.end(), c.state.id) != strip->inserts.end();
    }
    bool canOfferLiveInsertMove(const Card& c) const
    {
        return actions.moveInsert && canOfferLiveInsertRemoval(c);
    }
    bool canOfferParallelMove(const Card& c) const
    {
        return actions.moveToNewParallel && actions.canMoveToNewParallel
            && (creationEnabled || canOfferLiveInsertRemoval(c)) && actions.canMoveToNewParallel(c.state.id);
    }
    void toggleInsertUtilities(Card& target)
    {
        if (!mixerView && target.nodeUtilitiesEligible() && card(target.state.id) == &target && target.isVisible() && target.isEnabled()
            && target.getParentComponent() == &workspace)
        {
            select(target.state.id);
            target.utilitiesOpen = !target.utilitiesOpen;
            target.resized(); target.repaint();
            return;
        }
        if (!mixerView || rackMode != 0 || card(target.state.id) != &target || !target.state.confirmed
            || !target.isVisible() || target.getParentComponent() != &rackBoard || !target.canToggleUtilities()) return;
        const auto* strip = projection.strip(deskChannelId);
        if (!strip || std::find(strip->inserts.begin(),strip->inserts.end(),target.state.id) == strip->inserts.end()) return;
        select(target.state.id);
        target.utilitiesOpen = !target.utilitiesOpen;
        layoutMixer();
        const auto visible = rackViewport.getViewArea(); int y = visible.getY();
        if (target.getY() < y) y = target.getY();
        else if (target.getBottom() > visible.getBottom()) y = target.getBottom() - visible.getHeight();
        rackViewport.setViewPosition(0, juce::jmax(0,y));
        layoutDeskApron(); repaint();
    }
    juce::PopupMenu::Options cabinetMenuOptions(juce::Component* target)
    {
        // The cabinet can extend beyond its scrolling viewport, especially
        // above an open effect drawer. Anchor to the control, clip to the rack.
        auto* host = cabinetPopupHost.getComponent();
        return juce::PopupMenu::Options().withTargetComponent(target).withParentComponent(host ? host : this);
    }
    void showCardMenu(const juce::String& id, juce::Component* target)
    {
        auto* c = card(id); if (!c || !c->state.confirmed || !hasCardMenu(*c)) return;
        juce::PopupMenu menu;
        const auto anchor = deskChannelId;
        if (canAddBeforeInsert(*c))
            menu.addItem(8, juce::String::fromUTF8("在此之前添加效果…"));
        const bool guarded = c->face == Card::Face::insert && guidedRouteNeedsReview();
        if (c->face == Card::Face::insert && rackMode == 0 && actions.moveInsert && !guarded
            && (!actions.liveInsertChangeReady || canOfferLiveInsertMove(*c)))
        {
            const auto* strip = projection.strip(anchor);
            if (strip)
            {
                const auto found = std::find(strip->inserts.begin(), strip->inserts.end(), id);
                const bool ready = !actions.liveInsertChangeReady || actions.liveInsertChangeReady();
                menu.addItem(3, juce::String::fromUTF8("上移插入效果"), ready && found != strip->inserts.end() && found != strip->inserts.begin());
                menu.addItem(4, juce::String::fromUTF8("下移插入效果"), ready && found != strip->inserts.end() && found + 1 != strip->inserts.end());
            }
        }
        if (creationEnabled && c->state.duplicable && actions.duplicate) menu.addItem(1, juce::String::fromUTF8("复制机器"));
        if (creationEnabled && c->state.replaceable && actions.replace) menu.addItem(2, juce::String::fromUTF8("更换机器…"));
        if (!creationEnabled && !guarded && actions.replace && canOfferLiveInsertRemoval(*c))
            menu.addItem(12, juce::String::fromUTF8("更换此效果…"), actions.liveInsertChangeReady && actions.liveInsertChangeReady());
        if (!guarded && canOfferParallelMove(*c))
            menu.addItem(10, juce::String::fromUTF8(creationEnabled ? "移到新并联支路 · 初始静音" : "移到新并联支路…"));
        const auto reconnect = canRemoveSerialNode(*c) ? actions.removeAndReconnect : nullptr;
        if (reconnect) menu.addItem(11, juce::String::fromUTF8("移除并接回原线路"));
        if (!guarded && ((c->face == Card::Face::insert && actions.removeInsert) || (c->state.removable && actions.remove)))
            menu.addItem(5, juce::String::fromUTF8(c->face == Card::Face::insert ? "移除插入效果" : c->face == Card::Face::send ? "移除发送"
                : nodeHasCables(*c) ? "删除并断开接线" : "删除"));
        if (canOfferLiveInsertRemoval(*c))
            menu.addItem(9, juce::String::fromUTF8(c->state.hasProcessingDelay ? "移除此效果（播放可能短暂跳过）" : "移除此效果"), actions.liveInsertChangeReady && actions.liveInsertChangeReady());
        if(c->canToggleUtilities())
        {
            if(menu.getNumItems()) menu.addSeparator();
            menu.addItem(6,c->utilityMenuName(),true,c->utilitiesOpen);
        }
        if (c->state.renamable && actions.rename)
        {
            if (menu.getNumItems()) menu.addSeparator();
            menu.addItem(7, juce::String::fromUTF8("重命名    F2"));
        }
        juce::Component::SafePointer<SignalCabinet> safe(this);
        juce::Component::SafePointer<Card> expected(c); const auto face = c->face;
        const auto routeRevision = wiringRevision;
        menu.showMenuAsync(cabinetMenuOptions(target), [safe, expected, id, anchor, face, reconnect, routeRevision](int choice)
        {
            if (!safe || !expected || safe->card(id) != expected.getComponent() || expected->face != face || !expected->state.confirmed || choice <= 0) return;
            // The desk can change banks while this asynchronous menu is open.
            if (safe->mixerView && !expected->isVisible()) return;
            if (choice >= 3 && face == Card::Face::insert)
            {
                const auto* strip = safe->projection.strip(anchor);
                if (!strip || safe->rackMode != 0 || safe->deskChannelId != anchor
                    || std::find(strip->inserts.begin(), strip->inserts.end(), id) == strip->inserts.end()) return;
            }
            safe->select(id);
            if (choice == 1) safe->duplicateSelection();
            else if (choice == 2) safe->replaceSelection();
            else if (choice == 12 && !safe->creationEnabled && !safe->guidedRouteNeedsReview()
                && safe->wiringRevision == routeRevision && safe->canOfferLiveInsertRemoval(*expected)
                && safe->actions.replace && safe->actions.liveInsertChangeReady && safe->actions.liveInsertChangeReady())
            {
                const auto callback = safe->actions.replace;
                callback(id);
            }
            else if ((choice == 3 || choice == 4) && safe->actions.moveInsert && !safe->guidedRouteNeedsReview()
                && (!safe->actions.liveInsertChangeReady
                    || (safe->canOfferLiveInsertMove(*expected) && safe->actions.liveInsertChangeReady())))
                safe->actions.moveInsert(anchor, id, choice == 3 ? -1 : 1);
            else if (choice == 5 && (face != Card::Face::node || safe->wiringRevision == routeRevision))
                safe->removeSelection(false);
            else if (choice == 6) safe->toggleInsertUtilities(*expected);
            else if (choice == 7) expected->beginRename();
            else if (choice == 11 && reconnect && safe->wiringRevision == routeRevision) reconnect(id);
            else if (choice == 8 && safe->canAddBeforeInsert(*expected))
            {
                const auto callback = safe->actions.addInsert;
                callback(id);
            }
            else if (choice == 9 && safe->canOfferLiveInsertRemoval(*expected)
                && safe->actions.liveInsertChangeReady && safe->actions.liveInsertChangeReady())
            {
                const auto callback = safe->actions.removeLiveInsert;
                callback(id);
            }
            else if (choice == 10 && !safe->guidedRouteNeedsReview() && safe->canOfferParallelMove(*expected))
            {
                const auto callback = safe->actions.moveToNewParallel;
                callback(id);
            }
        });
    }
    bool canAddBeforeInsert(const Card& target) const
    {
        return isGuidedEffectsRack() && !guidedRouteNeedsReview() && creationEnabled && target.face == Card::Face::insert
            && actions.addInsert && actions.canInsert && actions.canInsert(target.state.id, -1);
    }
    void showOtherMachinesMenu()
    {
        struct Target { juce::String id; juce::Component::SafePointer<Card> card; };
        std::vector<Target> targets; juce::PopupMenu menu;
        const auto group = [&](const juce::String& title, const std::vector<juce::String>& ids)
        {
            if (ids.empty()) return;
            menu.addSectionHeader(title + " (" + juce::String(int(ids.size())) + ")");
            for (const auto& id : ids) if (auto* c = card(id))
            { targets.push_back({id, c}); menu.addItem(int(targets.size()), c->deskFaceName()); }
        };
        group(juce::String::fromUTF8("复杂接线机器"), projection.external);
        group(juce::String::fromUTF8("未连接机器"), projection.waiting);
        if (targets.empty()) return;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        menu.showMenuAsync(cabinetMenuOptions(&patchTab), [safe, targets](int choice)
        {
            if (!safe || choice <= 0 || size_t(choice) > targets.size()) return;
            const auto& target = targets[size_t(choice - 1)];
            if (target.card && safe->card(target.id) == target.card.getComponent()) safe->revealDeskEndpoint(target.id);
        });
    }
    bool hasRackMachines() const
    {
        return std::any_of(cards.begin(), cards.end(), [](const auto& c) { return !isTerminal(c->state); });
    }
    void refreshMoveControls()
    {
        // Chassis coordinates do not change insert eligibility or selection.
        // Keep only move-owned toolbar state on the pointer path.
        arrange.setButtonText(juce::String::fromUTF8(arrangementBefore.empty() ? "整理机位" : "还原机位"));
        arrange.setEnabled(!mixerView && !moving && hasRackMachines()
            && std::all_of(cards.begin(), cards.end(), [](const auto& machine) { return machine->state.confirmed; }));
        viewTools.setEnabled(!moving);
    }
    void refreshSelection(bool refreshMap = true)
    {
        const bool viewOnly = machineEditingContext || !hasRackMachines();
        viewTools.setButtonText(juce::String::fromUTF8(mixerView ? (mixerWiringVisible ? "隐藏接线" : "显示接线")
            : viewOnly ? "视图  ▾" : "定位机器  ▾"));
        viewTools.setTitle(juce::String::fromUTF8(mixerView ? "显示或隐藏接线面板" : viewOnly ? "机柜视图设置" : "定位机柜中的机器"));
        viewTools.setTooltip(juce::String::fromUTF8(mixerView ? "显示或隐藏底部的插孔和电线。" : !machineEditingContext && viewOnly
            ? "调整视图比例、机器信息和动态效果。" : machineEditingContext
            ? "原尺寸、机器信息（I）和整理机位；点击下方机器或面板标题选择屏可切换机器。"
            : "按名称定位机器（Ctrl+F）；视图子菜单提供原尺寸、机器信息（I）和整理机位。"));
        const auto* c = card(selectedId);
        refreshNodeTrace();
        const auto* output = card("OUTPUT");
        const bool canInsert = !mixerView && creationEnabled && output && output->state.confirmed && actions.addInsert
            && actions.canInsert && actions.canInsert("OUTPUT", -1);
        appendUnavailableHint = !mixerView && !canInsert && creationEnabled && !machineEditingContext && actions.appendUnavailableReason
            ? actions.appendUnavailableReason() : juce::String();
        addMachine.setEnabled(canInsert);
        addMachine.setTitle(juce::String::fromUTF8("在处理链末尾添加效果"));
        addMachine.setTooltip(canInsert
            ? juce::String::fromUTF8("将效果接在主输出之前。原有设备和其它接线保留。")
            : machineEditingContext ? juce::String::fromUTF8("正在调节机器。收起机器后可继续添加效果；原接线保持不变。")
            : appendUnavailableHint.isNotEmpty() ? appendUnavailableHint
            : juce::String::fromUTF8("主输出暂不可串联追加。请检查主输出的接线与空余机位；也可在输入插孔或电线上选择插入位置。"));
        remove.setEnabled(c && (!mixerView || c->isVisible()) && c->state.confirmed && c->state.removable && bool(actions.remove));
        duplicate.setEnabled(creationEnabled && c && (!mixerView || c->isVisible()) && c->state.confirmed && c->state.duplicable && bool(actions.duplicate));
        replace.setEnabled(creationEnabled && c && (!mixerView || c->isVisible()) && c->state.confirmed && c->state.replaceable && bool(actions.replace));
        refreshMoveControls();
        refreshAddHint(refreshMap);
    }
    void describeMainViewport()
    {
        viewport.setTitle(juce::String::fromUTF8(mixerView ? "混音通道" : "节点画布"));
        viewport.setDescription(juce::String::fromUTF8(mixerView
            ? "在通道区滚动可左右浏览，也可拖动空白处。"
            : "纵向滚轮缩放；横向滚动、拖动空白或中键移动。0 或 Home 查看全部，1 原尺寸，加减号缩放，I 显示或收起机器信息。"));
    }
    void refreshAddHint(bool refreshMap = true)
    {
        const bool firstHint = cameraHintPercent < 0;
        cameraHintPercent = juce::roundToInt(nodeScale * 100.f);
        cameraHintTiny = tinyNodeOverview();
        // Use the spare end of the caption only. Editing and routing notices
        // own the entire row, and the permanent navigation keys never move.
        const bool navigation = !machineEditingContext && !mixerView
            && (!actions.addInsert || (creationEnabled && addMachine.isEnabled()));
        const bool showOriginal = navigation && cameraHintPercent != 100 && !originalSize.getBounds().isEmpty();
        originalSize.setVisible(showOriginal);
        // Leave a fixed slot for the reset key even at 100%. Otherwise the
        // map would slide under the pointer just as a zoom finished.
        const int mapRight = originalSize.getBounds().isEmpty() ? overviewButton.getX() - 8 : originalSize.getX() - 8;
        const int mapWidth = juce::jmin(215, mapRight - cameraHint.getX() - 212);
        nodeMap.setVisible(navigation && mapWidth >= 136 && hasRackMachines());
        if (nodeMap.isVisible())
        {
            nodeMap.setBounds(mapRight - mapWidth, cameraHint.getY(), mapWidth, cameraHint.getHeight());
            if (refreshMap) nodeMap.repaint();
        }
        if (!mixerView)
        {
            const auto right = nodeMap.isVisible() ? nodeMap.getX() : showOriginal ? originalSize.getX() : overviewButton.getX();
            cameraHint.setSize(juce::jmax(0, right - 8 - cameraHint.getX()), cameraHint.getHeight());
        }
       #if JUCE_MAC
        const auto mixerHint = juce::String::fromUTF8("效果上下滚 · 通道左右滚 · ⌘+滚轮调值");
       #else
        const auto mixerHint = juce::String::fromUTF8("效果上下滚 · 通道左右滚 · Ctrl+滚轮调值");
       #endif
        const auto hint = nodeMap.isVisible() && nodeMap.hoverName.isNotEmpty()
            ? juce::String::fromUTF8("定位   ") + nodeMap.hoverName + juce::String::fromUTF8("   ·   拖动平移")
            : machineEditingContext ? juce::String::fromUTF8("正在调节机器 · 收起机器后可继续添加与接线")
            : mixerView ? mixerHint
            : !creationEnabled && actions.addInsert ? juce::String::fromUTF8("当前操作完成后再添加效果")
            : actions.addInsert && !addMachine.isEnabled() ? (appendUnavailableHint.isNotEmpty() ? appendUnavailableHint
                : juce::String::fromUTF8("主输出暂不可追加；请检查接线或空余机位"))
            : juce::String::fromUTF8("缩放 ") + juce::String(cameraHintPercent)
                + juce::String::fromUTF8(cameraHintTiny ? "% · 点击机器放大 · 滚轮缩放" : "% · 滚轮缩放 · 拖动平移");
        const auto caption = navigation && nodeMap.hoverName.isEmpty() && cameraHint.getWidth() < 148
            ? (cameraHint.getWidth() < 38 ? juce::String() : juce::String(cameraHintPercent) + "%") : hint;
        if (firstHint || cameraHint.getText() != caption || (caption != hint && cameraHint.getDescription() != hint))
        {
            cameraHint.setText(caption, juce::dontSendNotification);
            const auto help = mixerView && !machineEditingContext
                ? hint + juce::String::fromUTF8(" · 拖动空白平移") : hint;
            cameraHint.setTooltip(help); cameraHint.setDescription(help);
        }
        cameraHint.setColour(juce::Label::textColourId, !mixerView && !machineEditingContext && appendUnavailableHint.isNotEmpty()
            ? hifi::copper : hifi::muted);
    }
    struct NodeInsertLocation
    {
        juce::String source, receiver, caption;
        int port=0;
    };
    std::vector<NodeInsertLocation> nodeInsertionLocations() const
    {
        std::vector<NodeInsertLocation> available, ordered;
        if(mixerView || !isEnabled() || !creationEnabled || machineEditingContext || !actions.canInsert || !actions.addInsert)return ordered;
        const auto name=[&](const Endpoint& endpoint)
        {
            auto value=endpoint.kind==PatchGraph::Kind::source ? juce::String("INPUT")
                : endpoint.kind==PatchGraph::Kind::sink ? juce::String("OUTPUT") : endpoint.name.replaceCharacters("\r\n\t","   ").trim();
            if(value.isEmpty() || std::count_if(model.begin(),model.end(),[&](const auto& other){return other.name==endpoint.name;})>1)
                value=locatorMachineName(endpoint);
            return value.length()<=36 ? value : value.substring(0,16)+juce::String::fromUTF8("…")+value.substring(value.length()-16);
        };
        for(const auto& receiver:model)
        {
            juce::String upstream;int port=-1;
            if(DeskProjection::inputChannels(leads,receiver.id,upstream,port)!=3 || !actions.canInsert(receiver.id,port))continue;
            const auto source=std::find_if(model.begin(),model.end(),[&](const auto& endpoint){return endpoint.id==upstream;});
            if(source==model.end())continue;
            auto caption=name(*source)+juce::String::fromUTF8(" → ")+name(receiver);
            if(port>0)caption+=juce::String::fromUTF8(" / 输入 ")+juce::String(port+1);
            available.push_back({upstream,receiver.id,caption,port});
        }
        // Existing unique insert projections provide order within a real rack.
        // Shared/custom edges remain individual locations, never a made-up chain.
        const auto append=[&](const juce::String& id)
        {
            for(const auto& location:available)if(location.receiver==id
                &&std::none_of(ordered.begin(),ordered.end(),[&](const auto& item){return item.receiver==id;}))ordered.push_back(location);
        };
        for(const auto& strip:projection.strips){for(const auto& id:strip.inserts)append(id);append(strip.id);}
        for(const auto& id:projection.output.inserts)append(id);append("OUTPUT");
        for(const auto& location:available)append(location.receiver);
        // A shortened/shared duplicate label cannot identify a safe choice.
        // Its direct physical input-jack insertion remains available.
        std::vector<NodeInsertLocation> unique;
        for(const auto& location:ordered)
            if(std::count_if(ordered.begin(),ordered.end(),[&](const auto& item){return item.caption==location.caption;})==1)unique.push_back(location);
        return unique;
    }
    void showAdvancedAdd()
    {
        if(mixerView || !isEnabled() || !creationEnabled || machineEditingContext || !actions.addMachine)return;
        const auto revision=wiringRevision;const auto routes=leads;const auto locations=nodeInsertionLocations();
        juce::PopupMenu menu;
        // Keep the non-routing choice in a stable position even in long chains.
        menu.addItem(1,juce::String::fromUTF8("新建未接线机器…"));
        if(!locations.empty())
        {
            menu.addSeparator();
            menu.addSectionHeader(juce::String::fromUTF8("串联插入位置"));
            for(size_t i=0;i<locations.size();++i)menu.addItem(100+int(i),locations[i].caption);
        }
        juce::Component::SafePointer<SignalCabinet> safe(this);
        menu.showMenuAsync(cabinetMenuOptions(&addMachineOptions),[safe,revision,routes,locations](int choice)
        {
            if(!safe || safe->mixerView || !safe->isEnabled() || !safe->creationEnabled || safe->machineEditingContext
                || safe->wiringRevision!=revision || safe->leads!=routes || juce::Component::getCurrentlyModalComponent())return;
            if(choice==1){const auto callback=safe->actions.addMachine;if(callback)callback();return;}
            if(choice<100 || size_t(choice-100)>=locations.size())return;
            const auto& selected=locations[size_t(choice-100)];const auto current=safe->nodeInsertionLocations();
            if(std::none_of(current.begin(),current.end(),[&](const auto& item)
                {return item.source==selected.source && item.receiver==selected.receiver && item.port==selected.port;}))return;
            const auto callback=safe->actions.addInsert;if(callback)callback(selected.receiver);
        });
    }
    juce::String locatorMachineName(const Endpoint& machine) const
    {
        const auto text=[](juce::String value,int limit)
        {
            value=value.replaceCharacters("\r\n\t","   ").trim();
            if(value.isEmpty())value=juce::String::fromUTF8("未命名机器");
            return value.length()>limit ? value.substring(0,limit-1)+juce::String::fromUTF8("…") : value;
        };
        if(machine.kind==PatchGraph::Kind::source)return "INPUT";
        if(machine.kind==PatchGraph::Kind::sink)return "OUTPUT";
        if(machine.kind!=PatchGraph::Kind::processor)return text(machine.name,80);
        const DeskProjection::Strip* owner=nullptr;int ordinal=0,matches=0;
        const auto consider=[&](const DeskProjection::Strip& strip)
        {
            const auto found=std::find(strip.inserts.begin(),strip.inserts.end(),machine.id);
            if(found!=strip.inserts.end()){owner=&strip;ordinal=int(found-strip.inserts.begin())+1;++matches;}
        };
        // Only the existing projection of exclusive real insert edges proves
        // ownership. A shared/unassigned graph machine keeps its own name.
        consider(projection.output);for(const auto& strip:projection.strips)consider(strip);
        if(matches!=1 || !owner)return text(machine.name,80);
        const auto* parent=card(owner->id);
        const auto ownerName=owner->id=="OUTPUT" ? juce::String("OUTPUT") : parent ? parent->state.name : owner->id;
        return text(machine.name,40)+juce::String::fromUTF8(" · ")+text(ownerName,24)+" / "+juce::String(ordinal);
    }
    static juce::String locatorAddress(size_t cardIndex)
    {
        return juce::String(int(cardIndex) + 1).paddedLeft('0', 2) + "  ";
    }
public:
    struct TimingButton final : juce::TextButton
    {
        struct Picker final : juce::TextButton
        {
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                if (!isEnabled() || !(over || down || hasKeyboardFocus(false))) return;
                const auto frame = getLocalBounds().toFloat().reduced(.5f);
                g.setColour(hifi::copper.withAlpha(down ? .20f : .10f));
                g.fillRoundedRectangle(frame, 3.f);
                g.setColour(hifi::accent);
                g.drawRoundedRectangle(frame, 3.f, 1.f);
            }
        } queueMenu, reserveMenu, periodMenu;
        juce::Rectangle<int> columnBounds(int index) const
        {
            auto row = getLocalBounds().reduced(7, 4).withTrimmedBottom(22);
            const int left = row.getWidth() * index / 4;
            return row.withX(row.getX() + left).withWidth(row.getWidth() * (index + 1) / 4 - left);
        }
        void resized() override
        {
            queueMenu.setBounds(columnBounds(0).reduced(2, 0));
            reserveMenu.setBounds(columnBounds(1).reduced(2, 0));
            periodMenu.setBounds(columnBounds(3).reduced(2, 0));
        }
        void enableMenus(bool value)
        {
            for (auto* key : {&queueMenu, &reserveMenu, &periodMenu})
                if (key->isVisible() && key->isEnabled() != value) key->setEnabled(value);
        }
        DelaySnapshot snapshot;
        juce::String range;
        juce::Component::SafePointer<juce::Button> trial;
        struct Frames
        {
            juce::int64 target, reserve, dsp, requested, actual;
            bool operator==(const Frames&) const = default;
        };
        Frames frames{};
        std::array<juce::String, 4> frameLabels;
        juce::String frameSummary;
        static constexpr int compactHeight = 72, fullHeight = 92;
        void setFrameCounts(Frames next)
        {
            if (frames == next) return;
            frames = next;
            const auto unit = juce::String::fromUTF8(" 帧");
            const auto count = [&](juce::int64 n) { return n > 0 ? juce::String(n) + unit : juce::String(); };
            const auto aligned = frames.actual > 0 && frames.requested > 0 && frames.actual != frames.requested;
            frameLabels[0] = frames.target > 0 ? juce::String::fromUTF8("目标 ") + count(frames.target) : juce::String();
            frameLabels[1] = count(frames.reserve);
            frameLabels[2] = frames.dsp >= 0 ? juce::String(frames.dsp) + unit : juce::String();
            frameLabels[3] = aligned ? juce::String(frames.requested) + juce::String::fromUTF8("→") + count(frames.actual)
                                     : count(frames.actual);
            const auto cycle = aligned ? juce::String::fromUTF8("请求 ") + count(frames.requested)
                + juce::String::fromUTF8("，实际 ") + count(frames.actual) : frameLabels[3];
            const auto add = [](const char* name, const juce::String& value)
            { return value.isEmpty() ? juce::String() : juce::String::fromUTF8(name) + value; };
            frameSummary = add("，入口缓冲", frameLabels[0]) + add("，处理余量 ", frameLabels[1])
                + add("，DSP 延迟 ", frameLabels[2]) + add("，输出周期 ", cycle);
            periodMenu.setTooltip(juce::String::fromUTF8("输出周期 ") + cycle
                + juce::String::fromUTF8("。切换会短暂断音。"));
            updateTitle();
            repaint();
        }
        void present(juce::String queue, juce::String dsp, juce::String period, juce::String reserve, const juce::String& window)
        {
            const bool first = getTitle().isEmpty();
            const bool other = first || snapshot.dsp != dsp || snapshot.period != period || snapshot.reserve != reserve;
            const bool queueChanged = first || snapshot.queue != queue;
            const bool rangeChanged = range != window;
            if (!other && !queueChanged && !rangeChanged) return;
            snapshot.queue = std::move(queue);
            snapshot.dsp = std::move(dsp);
            snapshot.period = std::move(period);
            snapshot.reserve = std::move(reserve);
            range = window;
            updateTitle();
            if (other) { repaint(); return; }
            auto cells = getLocalBounds().reduced(7, 4);
            const auto footer = cells.removeFromBottom(22);
            if (queueChanged) repaint(columnBounds(0).withTrimmedTop(17).withHeight(25).expanded(3));
            if (rangeChanged || (queueChanged && range.isEmpty())) repaint(footer.withTrimmedRight(104).expanded(2));
        }
        void updateTitle()
        {
            setTitle(juce::String::fromUTF8("入口排队 ") + snapshot.queue
                + juce::String::fromUTF8("，处理余量 ") + snapshot.reserve
                + juce::String::fromUTF8("，DSP 延迟 ") + snapshot.dsp + juce::String::fromUTF8("，输出周期 ") + snapshot.period
                + frameSummary
                + (range.isEmpty() ? juce::String() : juce::String::fromUTF8("，") + range)
                + juce::String::fromUTF8("。打开设备与缓冲"));
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto frame = getLocalBounds().reduced(1);
            const bool lit = over || down || hasKeyboardFocus(true);
            hifi::lacquerGlass(g, frame.toFloat(), 4.f);
            auto area = frame.reduced(6, 3);
            auto footer = area.removeFromBottom(22);
            const auto column = [&](int index, const char* label, const juce::String& reading, Picker* menu)
            {
                auto cell = columnBounds(index);
                if (index) { g.setColour(hifi::muted.withAlpha(.25f)); g.fillRect(cell.getX(), cell.getY()+4, 1, cell.getHeight()-8); }
                const bool choose = menu && menu->isVisible() && menu->isEnabled();
                const auto caption = juce::String::fromUTF8(label) + (choose ? juce::String::fromUTF8(" ▾") : juce::String());
                hifi::screenText(g, caption, cell.removeFromTop(18), 12.f, choose ? hifi::accent : hifi::muted, juce::Justification::centred);
                if (getHeight() >= fullHeight)
                {
                    const auto line = cell.removeFromBottom(20).reduced(2, 0);
                    const bool adjusted = index == 3 && frames.requested > 0 && frames.actual != frames.requested;
                    hifi::screenText(g, frameLabels[size_t(index)], line, 12.f, adjusted ? hifi::copper : hifi::muted,
                        juce::Justification::centred);
                }
                hifi::screenText(g, reading, cell.reduced(2, 0), cell.getWidth() >= 88 ? 14.f : 12.f, hifi::ink, juce::Justification::centred, 1);
            };
            column(0, "入口排队", snapshot.queue, &queueMenu);
            column(1, "处理余量", snapshot.reserve, &reserveMenu);
            column(2, "DSP 延迟", snapshot.dsp, nullptr);
            column(3, "输出周期", snapshot.period, &periodMenu);
            const auto history = footer.removeFromLeft(footer.getWidth() - 104);
            if (range.isNotEmpty())
                hifi::screenText(g, range, history, 12.f, hifi::copper, juce::Justification::centredLeft, 1);
            else
                hifi::screenLabel(g, juce::String::fromUTF8(snapshot.queue.endsWith(" ms") ? "实时排队" : "等待读数"),
                                  history, 12.f, hifi::muted);
            hifi::screenText(g, juce::String::fromUTF8("设备与缓冲  ›"), footer, 13.f, hifi::accent, juce::Justification::centredRight);
            if (lit) { g.setColour(hifi::accent); g.drawRoundedRectangle(frame.toFloat(), 4.f, 1.f); }
        }
    };
    // PROGRAMME can search the prepared graph without mounting a mixer.
    class MachineSearch final : public juce::Component, private juce::ListBoxModel, private juce::KeyListener
    {
    public:
        struct Entry
        {
            juce::String id, label;
            juce::Component::SafePointer<Card> card;
            size_t cardIndex;
            juce::String address, original;
            bool opens = false;
            int channelNumber = 0;
            juce::String controlFamily;
            juce::String delay;
            uint32_t delayFrames = 0;
            bool onSelectedStrip = false;
            juce::Component::SafePointer<Card> channelOwner;
            std::function<bool()> projectedMute;
            bool inEditor = false, currentEditor = false;
            juce::String channelName;
            bool channelMuted() const
            {
                if (projectedMute) return projectedMute();
                // A live desk can lose confirmation while the search stays open.
                if (!channelOwner || !card || !card->state.confirmed) return false;
                const auto& owner = channelOwner->state;
                const auto& desk = channelOwner->cabinet;
                if (!desk.connectionsKnown || !owner.confirmed || !owner.muteAvailable || !owner.mute) return false;
                const auto* strip = desk.projection.strip(owner.id);
                return strip && std::find(strip->inserts.begin(), strip->inserts.end(), id) != strip->inserts.end();
            }
            juce::String spokenAddress() const
            { return channelMuted() ? address + juce::String::fromUTF8("  通道已静音") : address; }
        };
        using Selection = std::function<void(const Entry&, const ListeningControlMatch::Option&, bool)>;
        using Library = std::function<void(const juce::String&)>;
        MachineSearch(std::vector<Entry> entries, Selection select, juce::Point<int> size, bool canFocusControls,
                      bool delaysFirst, Library library, const juce::String& destination, int destinationChannel, DelaySnapshot timing,
                      bool startOnStrip = false)
            : machines(std::move(entries)), selectMachine(std::move(select)), openLibrary(std::move(library)),
              libraryChannel(destinationChannel)
        {
            timingOnly = delaysFirst && machines.empty();
            setComponentID(timingOnly ? "cabinet-live-timing" : "cabinet-machine-search");
            field.setComponentID("cabinet-machine-query");
            rack = !machines.empty() && machines.front().address.isNotEmpty();
            hasControls = rack && canFocusControls && std::any_of(machines.begin(), machines.end(),
                [](const auto& item) { return item.opens && item.controlFamily.isNotEmpty(); });
            maxHeight = size.y;
            field.setTitle(juce::String::fromUTF8(rack ? "查找已有的效果" : "搜索机器"));
            if (!rack) field.setTextToShowWhenEmpty(juce::String::fromUTF8("机器名、通道或插入序号"), hifi::muted);
            else
            {
                field.setFont(juce::Font(juce::FontOptions(15.f)));
                field.setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
                field.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
                field.setColour(juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
            }
            field.addKeyListener(this);
            field.onTextChange = [this] { filter(); };
            field.onReturnKey = [this]
            {
                if (browse.isVisible()) browseLibrary();
                else choose(results.getSelectedRow());
            };
            field.onEscapeKey = [this]
            {
                if (canReturnToTopic()) { setQuery(parentQuery); return; }
                if (auto* box = findParentComponentOfClass<juce::CallOutBox>()) box->dismiss();
            };
            results.setComponentID("cabinet-machine-results");
            results.setTitle(juce::String::fromUTF8(rack ? "机架中的效果" : "匹配的机器"));
            results.setColour(juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
            if (!timingOnly)
            {
                addAndMakeVisible(field);
                addAndMakeVisible(results);
            }
            if (rack || timingOnly)
            {
                if (delaysFirst && timing.devices && size.x >= 320 && size.y >= 184)
                {
                    addChildComponent(timingButton);
                    timingButton.setComponentID("cabinet-delay-breakdown");
                    timingButton.setTooltip(juce::String::fromUTF8("入口排队随播放变化。处理余量为进程预留的时间。DSP 延迟含过采样滤波和并联对齐。输出周期是设备更新间隔。各项不能相加推算整机延迟。"));
                    timingButton.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                    auto attach = std::move(timing.attach);
                    timingButton.snapshot = std::move(timing);
                    timingButton.present(timingButton.snapshot.queue, timingButton.snapshot.dsp, timingButton.snapshot.period,
                                         timingButton.snapshot.reserve, {});
                    auto bindAction = [this](juce::Button& button, const std::function<void()>& action)
                    {
                        button.onClick = [this, &button, action]
                        {
                            auto* box = findParentComponentOfClass<juce::CallOutBox>();
                            if (!box || choosing || !button.isShowing() || !button.isEnabled()) return;
                            choosing = true;
                            box->dismiss();
                            juce::MessageManager::callAsync(action);
                        };
                    };
                    bindAction(timingButton, timingButton.snapshot.devices);
                    const auto picker = [&](juce::Button& key, const char* id, const char* title, const char* tooltip,
                                            const std::function<void()>& action)
                    {
                        if (!action) return;
                        timingButton.addAndMakeVisible(key);
                        key.setComponentID(id);
                        key.setTitle(juce::String::fromUTF8(title));
                        key.setTooltip(juce::String::fromUTF8(tooltip));
                        key.setWantsKeyboardFocus(true);
                        key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                        bindAction(key, action);
                    };
                    picker(timingButton.queueMenu, "rack-queue-menu", "调整入口缓冲", "显示当前排队时长。点击选择入口缓冲目标。", timingButton.snapshot.choosePrefill);
                    picker(timingButton.reserveMenu, "rack-reserve-menu", "调整处理余量", "预留更多时间可减少处理超时。切换会短暂断音。", timingButton.snapshot.chooseReserve);
                    picker(timingButton.periodMenu, "rack-period-menu", "调整输出周期", "选择设备支持的输出周期。切换会短暂断音。", timingButton.snapshot.choosePeriod);
                    if (timingButton.snapshot.trial && size.y >= 220)
                    {
                        addChildComponent(trialButton);
                        trialButton.setComponentID("cabinet-delay-trial");
                        trialButton.setButtonText(timingButton.snapshot.trialTitle);
                        trialButton.setTitle(trialButton.getButtonText());
                        trialButton.setTooltip(juce::String::fromUTF8("等到静音才切换并保存。按 Esc 取消等待，超时保留原值。本次播放中可在这里恢复。"));
                        trialButton.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                        bindAction(trialButton, timingButton.snapshot.trial);
                        timingButton.trial = &trialButton;
                    }
                    if (attach) attach(timingButton);
                }
                if (timingOnly)
                {
                    timingButton.setVisible(true);
                    trialButton.setVisible(trialButton.getParentComponent() != nullptr);
                    setSize(size.x, 16 + TimingButton::fullHeight + (trialButton.isVisible() ? 38 : 0));
                    return;
                }
                // Offer a local search only where it can narrow the list.
                // A saved strip shortcut can open here directly. The global
                // finder and latency view still start on the entire rack.
                if (!delaysFirst && destination.isNotEmpty() && size.x >= 300 && size.y >= 166
                    && std::any_of(machines.begin(), machines.end(), [](const auto& e) { return !e.onSelectedStrip; }))
                {
                    stripLabel = destination;
                    localOnly = startOnStrip;
                    for (auto* button : { &allStrips, &thisStrip })
                    {
                        addChildComponent(button);
                        button->setMouseCursor(juce::MouseCursor::PointingHandCursor);
                        button->setComponentID(button == &thisStrip ? "cabinet-scope-strip" : "cabinet-scope-all");
                        button->onClick = [this, local = button == &thisStrip]
                        {
                            localOnly = local;
                            filter();
                            focusQuery();
                        };
                    }
                }
                if (openLibrary)
                {
                    addChildComponent(browse);
                    browse.setComponentID("cabinet-search-library");
                    browse.setButtonText(juce::String::fromUTF8("去效果库查找  ·  ") + destination + "  ›");
                    browse.setTitle(browse.getButtonText());
                    browse.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                    browse.setColour(juce::TextButton::textColourOffId, hifi::accent);
                    browse.onClick = [this] { browseLibrary(); };
                }
                addChildComponent(clearQuery);
                clearQuery.setComponentID("cabinet-clear-query");
                clearQuery.setTitle(juce::String::fromUTF8("清空搜索"));
                clearQuery.setTooltip(clearQuery.getTitle());
                clearQuery.setButtonText(juce::String::fromUTF8("×"));
                clearQuery.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                clearQuery.onClick = [this] { setQuery(canReturnToTopic() ? parentQuery : juce::String{}); };
                if (hasControls || openLibrary)
                    for (size_t i = 0; i < questions.size(); ++i)
                    {
                        auto& key = questions[i];
                        addChildComponent(key);
                        key.setComponentID("cabinet-hearing-" + juce::String(i));
                        key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                        key.setWantsKeyboardFocus(true);
                        key.onClick = [this, i]
                        {
                            // The text editor may still have a queued change notification.
                            if (choosing || !questions[i].isVisible() || field.getText() != topicSource) return;
                            parentQuery = topicSource;
                            refinedQuery = channelPrefix + questions[i].getButtonText();
                            setQuery(refinedQuery);
                        };
                    }
                if (size.x >= 286 && std::any_of(machines.begin(), machines.end(),
                        [](const auto& item) { return item.delayFrames > 0; }))
                {
                    addAndMakeVisible(delayFilter);
                    delayFilter.setComponentID("cabinet-delay-filter");
                    delayFilter.setButtonText(juce::String::fromUTF8("延迟 ↓"));
                    delayFilter.setTitle(juce::String::fromUTF8("只看有报告延迟的效果，按延迟从高到低排列"));
                    delayFilter.setTooltip(delayFilter.getTitle() + juce::String::fromUTF8("。再次点击恢复全部。单个效果的报告值不代表整链实测延迟。"));
                    delayFilter.setClickingTogglesState(true);
                    delayFilter.setToggleState(delaysFirst, juce::dontSendNotification);
                    delayFilter.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                    delayFilter.onClick = [this] { filter(); focusQuery(); };
                }
            }
            results.setRowHeight(rack ? 50 : 30);
            setSize(size.x, size.y);
            filter();
        }
        void resized() override
        {
            auto area = getLocalBounds().reduced(8);
            auto search = area.removeFromTop(timingOnly ? 0 : 30);
            if (rack)
            {
                if (delayFilter.isVisible()) delayFilter.setBounds(search.removeFromRight(68).withTrimmedLeft(6));
                search.removeFromLeft(27);
                if (clearQuery.isVisible()) clearQuery.setBounds(search.removeFromRight(refinedQuery.isEmpty() ? 28 : 50).reduced(1, 2));
                if (!allStrips.isVisible()) search.removeFromRight(43);
            }
            field.setBounds(search);
            if (!timingOnly) area.removeFromTop(6);
            if (timingButton.isVisible())
            {
                timingButton.setBounds(area.removeFromTop(timingHeight()));
                area.removeFromTop(6);
                if (trialButton.isVisible())
                {
                    trialButton.setBounds(area.removeFromTop(32));
                    area.removeFromTop(4);
                }
            }
            if (allStrips.isVisible())
            {
                auto row = area.removeFromTop(30);
                allStrips.setBounds(row.removeFromLeft(row.getWidth() * 2 / 5));
                thisStrip.setBounds(row);
                area.removeFromTop(4);
            }
            if (questionCount)
            {
                auto row = area.removeFromTop(30);
                int remaining = questionCount;
                for (auto& key : questions)
                    if (key.isVisible()) key.setBounds(row.removeFromLeft(row.getWidth() / remaining--).reduced(2, 0));
                area.removeFromTop(4);
            }
            results.setBounds(area);
            browse.setBounds(area.reduced(6, 0).removeFromBottom(34));
        }
        void paint(juce::Graphics& g) override
        {
            g.fillAll(hifi::base);
            if (timingOnly) return;
            if (rack)
            {
                auto box = getLocalBounds().reduced(8).removeFromTop(30);
                if (delayFilter.isVisible()) box.setRight(delayFilter.getX() - 6);
                hifi::lacquerGlass(g, box.toFloat(), 3.f);
                g.setColour(hifi::copper);
                g.drawEllipse(16.f, 15.f, 12.f, 12.f, 1.7f);
                g.drawLine(26.f, 25.f, 32.f, 31.f, 1.8f);
                if (field.getTotalNumChars() == 0)
                    hifi::screenLabel(g, juce::String::fromUTF8(hasControls || openLibrary ? "效果名、听感、通道或位置…" : "效果名、通道或位置…"), field.getBounds().withTrimmedLeft(8),
                                      14, hifi::muted);
                if (!allStrips.isVisible())
                    hifi::screenText(g, juce::String(getNumRows()), box.withLeft(field.getRight()).withWidth(35),
                                     14, hifi::accent, juce::Justification::centredRight);
            }
            if (matches.empty())
                hifi::screenText(g, juce::String::fromUTF8(!rack ? "没有匹配的机器" : channelScoped ? "此通道没有匹配的效果" : "机架中没有匹配的效果"), results.getBounds().reduced(8, 0).withY(results.getY() + 8).withHeight(28),
                    13.f, hifi::muted);
        }
        ~MachineSearch() override { field.removeKeyListener(this); }
        void focusQuery()
        {
            if (timingOnly) timingButton.grabKeyboardFocus();
            else field.grabKeyboardFocus();
        }
        static bool launch(std::vector<Entry> entries, Selection select, juce::Component& host,
                           juce::Component& anchor, bool canFocusControls, bool delaysFirst,
                           Library library, const juce::String& destination, int destinationChannel = 0, DelaySnapshot timing = {},
                           juce::Component::SafePointer<juce::CallOutBox>* floating = nullptr, bool startOnStrip = false)
        {
            if (host.getWidth() < 160 || host.getHeight() < 144) return false;
            if (entries.empty())
            {
                if (!delaysFirst || !timing.devices || host.getWidth() < 360 || host.getHeight() < 224) return false;
            }
            else if (delaysFirst && (host.getWidth() < 326 || std::none_of(entries.begin(), entries.end(),
                [](const auto& item) { return item.delayFrames > 0; }))) return false;
            auto content = std::make_unique<MachineSearch>(std::move(entries), std::move(select),
                juce::Point<int>{juce::jmin(400, host.getWidth() - 40), juce::jmin(delaysFirst ? 336 : 310, host.getHeight() - 40)},
                canFocusControls, delaysFirst, std::move(library), destination, destinationChannel, std::move(timing), startOnStrip);
            auto* panel = content.get();
            // An embedded plug-in owns a native child above the JUCE canvas.
            // Like a native dropdown, only this case needs its own peer.
            auto& box = juce::CallOutBox::launchAsynchronously(std::move(content),
                floating ? anchor.getScreenBounds() : host.getLocalArea(&anchor, anchor.getLocalBounds()),
                floating ? nullptr : &host);
            if (floating) *floating = &box;
            box.setDismissalMouseClicksAreAlwaysConsumed(true);
            panel->focusQuery();
            return true;
        }
    private:
        bool keyPressed(const juce::KeyPress& key, juce::Component*) override
        {
            if (key != juce::KeyPress::upKey && key != juce::KeyPress::downKey) return false;
            if (!matches.empty())
            {
                const int step = key == juce::KeyPress::downKey ? 1 : -1;
                const int row = juce::jlimit(0, getNumRows() - 1, results.getSelectedRow() + step);
                results.selectRow(row);
                results.scrollToEnsureRowIsOnscreen(row);
            }
            return true;
        }
        int getNumRows() override { return int(matches.size()); }
        struct Row
        {
            size_t machine;
            ListeningControlMatch::Option control;
            juce::String title(const Entry& entry) const
            { return control.id.isEmpty() ? entry.label : control.label + juce::String::fromUTF8("  ·  ") + entry.label; }
        };
        juce::String getNameForRow(int row) override
        {
            if (!juce::isPositiveAndBelow(row, getNumRows())) return {};
            const auto& match = matches[size_t(row)];
            const auto& item = machines[match.machine];
            return rack ? match.title(item) + "  " + item.spokenAddress()
                + (item.delay.isEmpty() ? juce::String() : juce::String::fromUTF8("  报告延迟 ") + item.delay)
                + juce::String::fromUTF8(item.currentEditor ? "  当前面板" : item.opens ? "  打开" : "  定位") : item.label;
        }
        // Keep the ordinary row and Return action intact. Only the locate
        // button consumes clicks, so scrolling and list selection stay native.
        struct LocateRow final : juce::Component
        {
            static constexpr int reserve = 54;
            juce::TextButton locate;
            LocateRow()
            {
                setInterceptsMouseClicks(false, true);
                addAndMakeVisible(locate);
                locate.setComponentID("cabinet-locate-effect");
                locate.setButtonText(juce::String::fromUTF8("定位"));
                locate.setTooltip(juce::String::fromUTF8("在效果架选中这台机器，不打开编辑器"));
                locate.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                locate.setWantsKeyboardFocus(true);
            }
            void resized() override
            {
                locate.setBounds(getLocalBounds().reduced(8, 9).removeFromRight(reserve - 8));
            }
        };
        bool canLocate(const Entry& item) const { return rack && item.opens && !item.inEditor && getWidth() >= 335; }
        juce::Component* refreshComponentForRow(int row, bool, juce::Component* existing) override
        {
            std::unique_ptr<LocateRow> overlay(static_cast<LocateRow*>(existing));
            if (!juce::isPositiveAndBelow(row, getNumRows())) return nullptr;
            const auto& item = machines[matches[size_t(row)].machine];
            if (!canLocate(item)) return nullptr;
            if (!overlay) overlay = std::make_unique<LocateRow>();
            overlay->locate.setTitle(juce::String::fromUTF8("在效果架定位 ") + item.label + "  " + item.address);
            overlay->locate.onClick = [this, row] { choose(row, true); };
            return overlay.release();
        }
        void paintListBoxItem(int row, juce::Graphics& g, int width, int height, bool selected) override
        {
            if (!juce::isPositiveAndBelow(row, getNumRows())) return;
            if (selected) g.fillAll(hifi::copper.withAlpha(.22f));
            if (rack)
            {
                const auto& match = matches[size_t(row)];
                const auto& item = machines[match.machine];
                auto area = juce::Rectangle<int>(width, height).reduced(10, 2);
                if (canLocate(item)) area.removeFromRight(LocateRow::reserve);
                const auto action = area.removeFromRight(48);
                if (selected) { g.setColour(hifi::copper); g.fillRect(0, 3, 3, height - 6); }
                auto title = area.removeFromTop(24);
                if (item.channelMuted())
                {
                    const bool compact = title.getWidth() < 132;
                    hifi::screenText(g, juce::String::fromUTF8(compact ? "已静音" : "通道已静音"),
                        title.removeFromRight(compact ? 42 : 72), 13, hifi::copper, juce::Justification::centredRight);
                    title.removeFromRight(4);
                }
                hifi::screenLabel(g, match.title(item), title, 15, selected ? hifi::accent : hifi::ink);
                if (item.delay.isNotEmpty() && area.getWidth() >= 200)
                {
                    const auto delay = area.removeFromRight(juce::jmin(136, area.getWidth() / 2));
                    hifi::screenText(g, juce::String::fromUTF8("延迟 ") + item.delay, delay, 13,
                                     hifi::copper, juce::Justification::centredRight);
                    area.removeFromRight(6);
                }
                hifi::screenLabel(g, item.address, area, 13, hifi::muted);
                hifi::screenText(g, juce::String::fromUTF8(item.currentEditor ? "当前" : item.opens ? "打开 ›" : "定位 ›"), action, 13,
                                 item.currentEditor ? hifi::copper : selected ? hifi::accent : hifi::muted, juce::Justification::centredRight);
                return;
            }
            hifi::screenText(g, getNameForRow(row), {8, 1, width - 16, height - 2}, 13.f, hifi::ink);
        }
        void listBoxItemClicked(int row, const juce::MouseEvent&) override { choose(row); }
        void returnKeyPressed(int row) override { choose(row); }
        bool canReturnToTopic() const
        { return refinedQuery.isNotEmpty() && field.getText() == refinedQuery; }
        void setQuery(juce::String query)
        {
            field.setText(query, false);
            filter();
            if (field.isShowing()) focusQuery();
        }
        static juce::String namedRequest(const Entry& item, const juce::String& query)
        {
            // Accept a full strip name at a word boundary, never a substring
            // of a machine name, address, bypass flag or slot number.
            const auto& name = item.channelName;
            if (item.channelNumber <= 0 || name.isEmpty() || query.length() <= name.length() + 1
                || !query.startsWithIgnoreCase(name) || query[name.length()] != ' ') return {};
            const auto prefix = name.toLowerCase();
            static const auto negations = juce::StringArray::fromTokens(
                juce::String::fromUTF8("not no never don't dont without 不 别 不要 不想 无 没 没有"), " ", {});
            for (const auto& word : juce::StringArray::fromTokens(prefix, " ", {}))
                if (negations.contains(word)) return {};
            const auto request = query.substring(name.length() + 1);
            return listeningRequest(request) ? request : juce::String();
        }
        void filter()
        {
            auto terms = juce::StringArray::fromTokens(field.getText(), " \t\r\n"+juce::String::charToString(0x3000), {});
            terms.removeEmptyStrings();
            // A channel number must not accidentally match an insert number
            // or a prefix of another channel (e.g. channel 1 vs channel 10).
            int channel = 0;
            channelPrefix.clear();
            bool updateLayout = false;
            if (rack)
            {
                const auto prefix = juce::String::fromUTF8("通道");
                for (int i = 0; i < terms.size(); ++i)
                {
                    const auto& term = terms[i];
                    const int length = term.startsWith(prefix) ? prefix.length() : term.startsWithIgnoreCase("channel") ? 7 : 0;
                    if (!length) continue;
                    const bool separate = term.length() == length;
                    if (separate && i + 1 >= terms.size()) continue;
                    const auto number = separate ? terms[i + 1] : term.substring(length);
                    if (number.isEmpty() || number.length() > 6 || !number.containsOnly("0123456789") || number.getIntValue() <= 0) continue;
                    channel = number.getIntValue();
                    channelPrefix = terms.joinIntoString(" ", i, separate ? 2 : 1) + " ";
                    terms.removeRange(i, separate ? 2 : 1);
                    break;
                }
                const bool showClear = field.getTotalNumChars() > 0 && getWidth() >= 220;
                if (!canReturnToTopic()) { refinedQuery.clear(); parentQuery.clear(); }
                const bool goBack = refinedQuery.isNotEmpty();
                const auto caption = juce::String::fromUTF8(goBack ? "返回" : "×");
                updateLayout = showClear != clearQuery.isVisible() || caption != clearQuery.getButtonText();
                if (updateLayout)
                {
                    clearQuery.setVisible(showClear);
                    clearQuery.setButtonText(caption);
                    clearQuery.setTitle(juce::String::fromUTF8(goBack ? "返回上次搜索（Esc）" : "清空搜索"));
                    clearQuery.setTooltip(clearQuery.getTitle());
                }
            }
            matches.clear();
            std::vector<Row> faders;
            // Never infer direction by deleting partial matches against
            // effect names. A channel can qualify a complete request.
            const auto query = terms.joinIntoString(" ");
            const bool wholeRequest = listeningRequest(query) != nullptr;
            const auto* topic = rack && !delayFilter.getToggleState() && (hasControls || openLibrary)
                ? listeningTopic(query) : nullptr;
            const bool libraryAllowed = openLibrary && (!channel || channel == libraryChannel)
                && !delayFilter.getToggleState() && maxHeight >= 128 && getWidth() >= 250;
            std::array<bool, 3> available{};
            if (libraryAllowed) available.fill(true);
            std::map<juce::String, ListeningTopicMatch> related;
            std::map<std::pair<juce::String, juce::String>, ListeningControlMatch> resolved;
            for (size_t i = 0; i < machines.size(); ++i)
            {
                const auto& item = machines[i];
                if (channel && item.channelNumber != channel) continue;
                if (delayFilter.getToggleState() && !item.delayFrames) continue;
                // Search the address and the controls together. For example
                // "OUTPUT air" resolves Air only on machines in the output.
                juce::StringArray remaining;
                for (const auto& term : terms)
                    if (!item.label.containsIgnoreCase(term) && !item.address.containsIgnoreCase(term)
                        && !item.original.containsIgnoreCase(term))
                        remaining.add(term);
                if (remaining.isEmpty()) matches.push_back({i, {}});
                if (topic && hasControls && item.opens && item.controlFamily.isNotEmpty())
                {
                    auto [hit, fresh] = related.try_emplace(item.controlFamily);
                    if (fresh) hit->second = matchListeningTopic(*topic, item.controlFamily, false);
                    if (channel || !localOnly || item.onSelectedStrip)
                        for (size_t j = 0; j < available.size(); ++j)
                            available[j] |= hit->second.available[j];
                    const auto& options = hit->second.controls.options;
                    for (const auto& option : options) faders.push_back({i, option});
                    if (!options.empty()) continue;
                }
                if (hasControls && item.opens && item.controlFamily.isNotEmpty())
                {
                    const auto named = !wholeRequest && !channel ? namedRequest(item, query) : juce::String();
                    const bool directed = wholeRequest || named.isNotEmpty();
                    if (!directed && remaining.isEmpty()) continue;
                    const auto& words = wholeRequest ? terms : remaining;
                    auto [hit, fresh] = resolved.try_emplace(std::make_pair(item.controlFamily,
                        named.isNotEmpty() ? named : words.joinIntoString(" ")));
                    if (fresh) hit->second = named.isEmpty() ? matchListeningControls(item.controlFamily, words)
                        : matchListeningControls(item.controlFamily, juce::StringArray::fromTokens(named, " ", {}));
                    for (const auto& option : hit->second.options)
                        if (directed || option.request.isEmpty()) faders.push_back({i, option});
                }
            }
            // Typed names retain priority. A listener who pressed a specific
            // hearing key meant the fader, even if a plug-in shares its name.
            matches.insert(canReturnToTopic() ? matches.begin() : matches.end(), faders.begin(), faders.end());
            // A typed channel number already specifies the scope. Do not
            // intersect it with an earlier click on a different strip.
            const bool scopes = stripLabel.isNotEmpty() && !channel;
            if (channel) localOnly = false;
            const bool showTiming = timingButton.snapshot.devices && delayFilter.getToggleState();
            const bool relayout = scopes != allStrips.isVisible() || showTiming != timingButton.isVisible();
            timingButton.setVisible(showTiming);
            trialButton.setVisible(showTiming && trialButton.getParentComponent() != nullptr);
            allStrips.setVisible(scopes);
            thisStrip.setVisible(scopes);
            if (scopes)
            {
                const auto local = [this](const Row& row) { return machines[row.machine].onSelectedStrip; };
                const auto update = [](juce::TextButton& button, const juce::String& label, int count, bool active)
                {
                    const auto caption = label + juce::String::fromUTF8("  ·  ") + juce::String(count) + juce::String::fromUTF8(" 项");
                    button.setButtonText(caption);
                    button.setTitle(caption);
                    button.setToggleState(active, juce::dontSendNotification);
                };
                update(allStrips, juce::String::fromUTF8("整个机架"), getNumRows(), !localOnly);
                update(thisStrip, stripLabel, int(std::count_if(matches.begin(), matches.end(), local)), localOnly);
                if (localOnly)
                    matches.erase(std::remove_if(matches.begin(), matches.end(), [&](const Row& r) { return !local(r); }), matches.end());
            }
            // One prepared rack shares an internal clock. Sort on the raw
            // frame count, preserving rack order for ties and sub-ms values.
            if (delayFilter.getToggleState())
                std::stable_sort(matches.begin(), matches.end(), [this](const Row& a, const Row& b)
                { return machines[a.machine].delayFrames > machines[b.machine].delayFrames; });
            channelScoped = channel > 0 || localOnly;
            libraryQuery.clear();
            // An explicit channel can narrow a lookup, never redirect a new
            // insert. Only its listening phrase belongs in the picker.
            if (libraryAllowed && matches.empty())
            {
                const auto phrase = channel ? terms.joinIntoString(" ") : field.getText().trim();
                if (listeningRequest(phrase))
                {
                    libraryQuery = phrase;
                    librarySource = field.getText();
                }
            }
            browse.setVisible(libraryQuery.isNotEmpty());
            if (rack)
            {
                int extra = showTiming ? timingHeight() + 6 + (trialButton.isVisible() ? 36 : 0) : scopes ? 34 : 0;
                const bool room = getWidth() >= 300 && maxHeight >= 136 + extra;
                topicSource = topic && room ? field.getText() : juce::String();
                questionCount = 0;
                for (size_t i = 0; i < questions.size(); ++i)
                {
                    auto& key = questions[i];
                    const bool show = topic && room && available[i];
                    updateLayout |= key.isVisible() != show;
                    key.setVisible(show);
                    if (!show) continue;
                    ++questionCount;
                    const auto text = juce::String::fromUTF8(topic->questions[i]);
                    if (text != key.getButtonText())
                    {
                        key.setButtonText(text);
                        key.setTitle(juce::String::fromUTF8("细化搜索 · ") + text);
                    }
                }
                if (questionCount) extra += 34;
                const int rows = showTiming ? juce::jlimit(1, 3, (maxHeight - 52 - extra) / 50) : scopes ? 4 : 5;
                const int height = browse.isVisible() ? 128 : 52 + 50 * juce::jlimit(1, rows, getNumRows());
                setSize(getWidth(), juce::jmin(maxHeight, height + extra));
                if (relayout || updateLayout) resized();
            }
            results.updateContent();
            if (!matches.empty())
            {
                // Leave inserts in signal order. When there are two copies of
                // the same effect, Enter stays on the open one by default.
                // Don't turn a typed literal plug-in name into a listening
                // suggestion, or vice versa, just because a panel is open.
                const auto current = std::find_if(matches.begin(), matches.end(),
                    [this](const Row& r) { return machines[r.machine].currentEditor
                        && r.control.id.isEmpty() == matches.front().control.id.isEmpty(); });
                const int row = current == matches.end() || delayFilter.getToggleState() ? 0 : int(current - matches.begin());
                results.selectRow(row);
                results.scrollToEnsureRowIsOnscreen(row);
            }
            else results.deselectAllRows();
            repaint();
        }
        int timingHeight() const
        {
            const int minHeight = 52 + TimingButton::fullHeight + 6 + (trialButton.isVisible() ? 36 : 0) + 50;
            return timingOnly || maxHeight >= minHeight ? TimingButton::fullHeight : TimingButton::compactHeight;
        }
        void browseLibrary()
        {
            if (choosing || !openLibrary || libraryQuery.isEmpty() || field.getText() != librarySource) return;
            if (auto* box = findParentComponentOfClass<juce::CallOutBox>())
            {
                choosing = true;
                box->dismiss();
                juce::MessageManager::callAsync([open = openLibrary, query = libraryQuery] { open(query); });
            }
        }
        void choose(int row, bool locateOnly = false)
        {
            if (choosing || !juce::isPositiveAndBelow(row, getNumRows())) return;
            const auto& match = matches[size_t(row)];
            const auto item = machines[match.machine];
            const auto target = match.control;
            auto select = selectMachine;
            if (auto* box = findParentComponentOfClass<juce::CallOutBox>())
            {
                choosing = true;
                box->dismiss();
                juce::MessageManager::callAsync([select = std::move(select), item, target, locateOnly] { select(item, target, locateOnly); });
            }
        }
        std::vector<Entry> machines;
        bool rack = false, choosing = false, channelScoped = false, timingOnly = false;
        int maxHeight = 0;
        std::vector<Row> matches;
        Selection selectMachine;
        Library openLibrary;
        const int libraryChannel;
        juce::String libraryQuery, librarySource;
        juce::String topicSource, parentQuery, refinedQuery, channelPrefix;
        std::array<juce::TextButton, 3> questions;
        int questionCount = 0;
        juce::String stripLabel;
        bool localOnly = false;
        bool hasControls = false;
        juce::TextEditor field;
        juce::ListBox results{"", this};
        juce::TextButton clearQuery, delayFilter, browse, allStrips, thisStrip, trialButton;
        TimingButton timingButton;
    };
private:
    static bool isSearchableEffect(const Endpoint& state)
    {
        return state.kind == PatchGraph::Kind::processor && state.slot >= 0 && state.confirmed;
    }
    static bool hasDelayReport(const Endpoint& state)
    {
        return !state.offlineExcluded && !state.repairable && state.reportedDelayFrames > 0
            && state.reportedLatency.isNotEmpty();
    }
    // Insert ownership comes from real edges, not from the processor storage
    // lane. The latter can be different after a reroute or a parallel edit.
    std::vector<MachineSearch::Entry> rackSearchEntries() const
    {
        std::vector<MachineSearch::Entry> entries;
        const auto add = [&](const auto& ids, const juce::String& group, const juce::String& channel, int channelNumber = 0,
                             bool onSelectedStrip = false, Card* channelOwner = nullptr)
        {
            for (size_t i = 0; i < ids.size(); ++i)
            {
                auto* c = card(ids[i]);
                if (!c || !isSearchableEffect(c->state)) continue;
                const auto& s = c->state;
                auto address = group;
                address += "  /  " + juce::String(int(i + 1)).paddedLeft('0', 2);
                if (s.offlineExcluded || s.repairable) address += juce::String::fromUTF8("  ·  已停用");
                else if (s.bypass) address += juce::String::fromUTF8("  ·  旁通");
                const auto name = s.name.replaceCharacters("\r\n\t", "   ").trim();
                const bool opens = s.editable && !s.repairable && !s.offlineExcluded && !s.editorOpen && actions.edit;
                entries.push_back({s.id, name.isEmpty() ? juce::String::fromUTF8("未命名效果") : name,
                    c, entries.size(), address, s.originalName + " " + channel, opens, channelNumber, s.controlFamily});
                auto& entry = entries.back();
                if (channelNumber > 0) entry.channelName = channel;
                entry.onSelectedStrip = onSelectedStrip;
                entry.channelOwner = channelOwner;
                if (s.offlineExcluded || s.repairable) entry.original += juce::String::fromUTF8(" 停用 离线 offline");
                else
                {
                    if (s.bypass) entry.original += juce::String::fromUTF8(" 旁路 已关闭 bypass");
                    if (hasDelayReport(s))
                    {
                        entry.delay = s.reportedLatency;
                        entry.delayFrames = s.reportedDelayFrames;
                    }
                }
            }
        };
        const auto addStrip = [&](const DeskProjection::Strip& strip)
        {
            auto* owner = card(strip.id);
            if (!owner) return;
            const auto label = owner->state.name.replaceCharacters("\r\n\t", "   ").trim();
            const auto number = juce::String(owner->state.lane + 1);
            const auto group = strip.id == "OUTPUT" ? juce::String::fromUTF8("主输出  OUTPUT")
                : owner->deskFaceName() == juce::String::fromUTF8("通道 ") + number ? juce::String::fromUTF8("通道 ") + number
                : juce::String::fromUTF8("通道 ") + number + "  " + label;
            add(strip.inserts, group, label, strip.id == "OUTPUT" ? 0 : owner->state.lane + 1, strip.id == deskChannelId,
                strip.id == "OUTPUT" ? nullptr : owner);
        };
        if (const auto* selected = projection.strip(deskChannelId)) addStrip(*selected);
        for (const auto& strip : projection.strips) if (strip.id != deskChannelId) addStrip(strip);
        if (projection.output.id != deskChannelId) addStrip(projection.output);
        add(projection.external, juce::String::fromUTF8("自定义接线"), {});
        add(projection.waiting, juce::String::fromUTF8("未连接"), {});
        return entries;
    }
    bool canSearchInsert() const
    {
        return mixerView && isShowing() && isEnabled() && connectionsKnown && !machineEditingContext && !insertDrag.active
            && actions.searchInsert && hasGuidedRackInsertionTarget() && !guidedRouteNeedsReview()
            && insertAdd.isShowing() && insertAdd.isEnabled() && (!actions.searchInsertReady || actions.searchInsertReady());
    }
    bool showMachineSearch(juce::Component* delayAnchor = nullptr)
    {
        if (machineEditingContext || moving || cameraPanning || insertDrag.active || !isEnabled()
            || juce::Component::getCurrentlyModalComponent()) return false;
        std::vector<MachineSearch::Entry> entries;
        juce::StringArray labels;
        // Patching keeps its camera and selection. Only the mixer offers a
        // delay-sorted list of inserts alongside the common timing controls.
        if (delayAnchor && !hasRackDelay() && supportsLiveTiming())
        {
            auto* host = delayAnchor->getParentComponent();
            return host && MachineSearch::launch({}, {}, *host, *delayAnchor, false, true, {}, {}, 0, actions.readDelays());
        }
        if (mixerView)
        {
            if (!connectionsKnown || !findEffect.isEnabled()) return false;
            entries = rackSearchEntries();
        }
        else for (size_t cardIndex = 0; cardIndex < cards.size(); ++cardIndex)
        {
            const auto& machine = cards[cardIndex];
            if (machine->isVisible() && machine->isEnabled())
            {
                const auto label = locatorMachineName(machine->state);
                entries.push_back({machine->state.id, label, machine.get(), cardIndex});
                labels.add(label);
            }
        }
        if (entries.empty()) return false;
        labels.removeDuplicates(true);
        if (!mixerView && size_t(labels.size()) != entries.size())
        {
            // Use the same numbered addresses as the locator menu when rack
            // context alone cannot distinguish every visible machine.
            for (auto& entry : entries)
                entry.label = locatorAddress(entry.cardIndex) + entry.label;
        }
        // The footer is outside the cabinet. Host its callout on the shared
        // mixer so the arrow and the bottom row remain inside the clip.
        auto* host = delayAnchor ? delayAnchor->getParentComponent() : cabinetPopupHost.getComponent();
        if (!host) host = this;
        if (host->getWidth() < 160 || host->getHeight() < 144) return false;
        const auto revision = wiringRevision;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        const auto select = [safe, revision, rack = mixerView, focus = actions.focusControl]
                            (const MachineSearch::Entry& entry, const ListeningControlMatch::Option& target, bool locateOnly)
        {
            if (!safe || safe->mixerView != rack || safe->machineEditingContext || safe->wiringRevision != revision
                || !entry.card || safe->card(entry.id) != entry.card.getComponent() || !safe->isEnabled()) return;
            if (rack)
            {
                if (!safe->isShowing() || !safe->connectionsKnown || safe->insertDrag.active
                    || juce::Component::getCurrentlyModalComponent()) return;
                const auto current = safe->rackSearchEntries();
                if (std::none_of(current.begin(), current.end(), [&](const auto& item)
                    { return item.id == entry.id && item.label == entry.label && item.address == entry.address
                        && item.original == entry.original && item.opens == entry.opens
                        && item.controlFamily == entry.controlFamily; })) return;
                if (!safe->revealDeskEndpoint(entry.id) || !entry.card || !entry.card->isShowing()
                    || !entry.card->isEnabled()) return;
                if (entry.opens && !locateOnly)
                {
                    if (entry.card->activateEdit() && focus && target.id.isNotEmpty()) focus(entry.id, entry.controlFamily, target);
                }
                else entry.card->grabKeyboardFocus();
                return;
            }
            if (!entry.card->isVisible() || !entry.card->isEnabled()) return;
            if (safe->focusCard(entry.id) && entry.card) entry.card->grabKeyboardFocus();
        };
        juce::Component* anchor = !mixerView ? static_cast<juce::Component*>(&viewTools)
            : findEffect.isVisible() ? static_cast<juce::Component*>(&findEffect) : &channelSelect;
        MachineSearch::Library library;
        if (!delayAnchor && canSearchInsert())
            library = [safe, revision, id = deskChannelId](const juce::String& query)
            {
                if (!safe || safe->wiringRevision != revision || safe->deskChannelId != id
                    || juce::Component::getCurrentlyModalComponent() || !safe->canSearchInsert()) return;
                safe->actions.searchInsert(id, query);
            };
        const auto* owner = card(deskChannelId);
        const int channel = owner && deskChannelId != "OUTPUT" ? owner->state.lane + 1 : 0;
        auto destination = juce::String::fromUTF8("主输出");
        if (!mixerView || !owner || (deskChannelId != "OUTPUT" && (channel <= 0 || !projection.strip(deskChannelId)))) destination.clear();
        else if (channel > 0)
        {
            const auto number = juce::String(channel);
            destination = juce::String::fromUTF8("通道 ") + number;
            const auto label = owner->deskFaceName().replaceCharacters("\r\n\t", "   ").trim();
            if (label.isNotEmpty() && label != destination)
                destination += "  " + (label.length() > 12 ? label.substring(0, 11) + "…" : label);
        }
        auto timing = delayAnchor && actions.readDelays ? actions.readDelays() : DelaySnapshot{};
        return MachineSearch::launch(std::move(entries), select, *host, delayAnchor ? *delayAnchor : *anchor,
                                     bool(actions.focusControl), delayAnchor != nullptr, std::move(library), destination, channel,
                                     std::move(timing));
    }
    void showViewTools()
    {
        if (mixerView || moving || cameraPanning || !isEnabled()) return;
        juce::PopupMenu view;
        view.addItem(1, juce::String::fromUTF8("原尺寸 · 100%    1"));
        auto* selected = card(selectedId);
        view.addItem(2, juce::String::fromUTF8("定位所选机器") + (selected ? juce::String::fromUTF8(" · ") + locatorMachineName(selected->state) : juce::String()), selected != nullptr);
        const bool hasMachines = hasRackMachines();
        if (hasMachines)
        {
            view.addSeparator();
            view.addItem(3, arrange.getButtonText(), arrange.isEnabled());
        }
        view.addSeparator();
        view.addItem(5, juce::String::fromUTF8("机器信息    I"), true, nodeInformationOpen);
        view.addItem(4, juce::String::fromUTF8("减少动态效果"), true, reduceCameraMotion);
        juce::Component::SafePointer<SignalCabinet> safe(this);
        juce::Component::SafePointer<Card> target(selected);
        std::vector<juce::Component::SafePointer<Card>> expected;
        std::vector<juce::String> ids,names;
        for (const auto& machine : cards)
        {
            expected.emplace_back(machine.get());ids.push_back(machine->state.id);
            names.push_back(locatorMachineName(machine->state));
        }
        const bool preview=machineEditingContext;const auto places=positions;
        juce::PopupMenu menu;
        if (preview || !hasMachines) menu = view;
        else
        {
            menu.addSectionHeader(juce::String::fromUTF8("定位机器"));
            menu.addItem(6, juce::String::fromUTF8("搜索机器…      Ctrl+F"));
            const auto add=[&](size_t index)
            {
                auto* machine=expected[index].getComponent();if(!machine || !machine->isVisible())return;
                // A fixed item address stays unique even when a real user name
                // happens to equal another machine's generated suffix.
                const auto label=locatorAddress(index)+names[index];
                menu.addItem(100+int(index),label,machine->isEnabled(),ids[index]==selectedId);
            };
            for(size_t i=0;i<cards.size();++i)if(cards[i]->state.kind==PatchGraph::Kind::source)add(i);
            for(size_t i=0;i<cards.size();++i)if(!isTerminal(cards[i]->state))add(i);
            for(size_t i=0;i<cards.size();++i)if(cards[i]->state.kind==PatchGraph::Kind::sink)add(i);
            menu.addSeparator();menu.addSubMenu(juce::String::fromUTF8("视图"),view);
        }
        const auto cables = leads;
        menu.showMenuAsync(cabinetMenuOptions(&viewTools),
            [safe, target, expected, ids, places, preview, cables](int choice)
        {
            if (!safe || !safe->isEnabled() || safe->mixerView || safe->moving || safe->cameraPanning || choice <= 0
                || safe->machineEditingContext!=preview || safe->positions!=places || safe->leads != cables || safe->cards.size() != expected.size()) return;
            for (size_t i = 0; i < expected.size(); ++i)
                if (!expected[i] || safe->cards[i].get() != expected[i].getComponent() || expected[i]->state.id!=ids[i]) return;
            if(choice>=100)
            {
                const auto index=size_t(choice-100);
                if(preview || index>=expected.size() || !expected[index]->isVisible() || !expected[index]->isEnabled())return;
                if(safe->focusCard(ids[index]) && expected[index])expected[index]->grabKeyboardFocus();
                return;
            }
            if (choice == 1) safe->setNodeOverview(false, true);
            else if (choice == 2 && target) safe->focusCard(target->state.id);
            else if (choice == 3 && safe->arrange.isEnabled()) safe->arrangeMachines();
            else if (choice == 4) safe->setReducedCameraMotion(!safe->reduceCameraMotion);
            else if (choice == 5) safe->setNodeInspectorVisible(!safe->nodeInspectorVisible());
            else if (choice == 6 && !preview) safe->showMachineSearch();
        });
    }
    void layoutToolbar()
    {
        const bool simple = mixerView && !mixerWiringVisible;
        if (!simple || machineEditingContext)
        {
            bankRail.setVisible(false);
            for (auto* key : bankKeys) key->setVisible(false);
        }
        const bool localTabs = !workspaceNavigationExternal && !simple;
        nodes.setVisible(localTabs); mixer.setVisible(localTabs);
        nodes.setBounds(12, 8, 76, 29); mixer.setBounds(90, 8, 79, 29);
        int next = workspaceNavigationExternal ? 12 : 187;
        // Only editing owners provide structural actions. Keep their busy
        // slots in place; running owners expose their single edit entry.
        addMachine.setVisible(!mixerView && bool(actions.addInsert) && bool(actions.canInsert));
        addMachineOptions.setVisible(!mixerView && bool(actions.addMachine));
        addMachine.setBounds(next, 8, 160, 29); if (addMachine.isVisible()) next += 162;
        addMachineOptions.setBounds(next, 8, 28, 29); if (addMachineOptions.isVisible()) next += 34;
        addChannel.setVisible(!simple && bool(actions.addChannel));
        addChannel.setBounds(next, 8, 117, 29); if (addChannel.isVisible()) next += 123;
        if (!simple || machineEditingContext) parallelEffect.setVisible(false);
        if (!listeningStack()) parallelEffect.setBounds(getWidth() - 148, 8, 136, 29);
        remove.setVisible(false); duplicate.setVisible(false); replace.setVisible(false);
        overviewButton.setVisible(!mixerView); arrange.setVisible(false);
        overviewButton.setBounds(getWidth() - 230, 8, 100, 29);
        const auto resetBounds = overviewButton.getBounds().translated(-106, 0);
        originalSize.setBounds(!mixerView && resetBounds.getX() - next >= 208 ? resetBounds : juce::Rectangle<int>());
        cameraHint.setBounds(next + 4, 8, juce::jmax(0, getWidth() - (mixerView ? 400 : 242) - next), 29);
        cameraHint.setVisible(!simple);
        refreshAddHint();
        if (!mixerView || !mixerWiringVisible) viewTools.setBounds(getWidth() - 124, 8, 112, 29);
        viewTools.setVisible(!mixerView || (canToggleRackWiring() && (!workspaceNavigationExternal || mixerWiringVisible)));
        viewTools.setEnabled(!moving);
        const auto others = int(projection.external.size() + projection.waiting.size());
        patchTab.setButtonText(juce::String::fromUTF8("其他机器 · ") + juce::String(others));
        patchTab.setVisible(mixerView && mixerWiringVisible && others > 0);
        patchTab.setBounds(juce::jmax(next, getWidth() - 393), 8, 149, 29);
    }
    bool replaceSelection()
    {
        if (auto* c = card(selectedId); creationEnabled && c && (!mixerView || c->isVisible()) && c->state.confirmed && c->state.replaceable && actions.replace)
        { const auto id = selectedId; const auto callback = actions.replace; callback(id); return true; }
        return false;
    }
    bool duplicateSelection()
    {
        if (auto* c = card(selectedId); creationEnabled && c && (!mixerView || c->isVisible()) && c->state.confirmed && c->state.duplicable && actions.duplicate)
        { const auto id = selectedId; const auto callback = actions.duplicate; callback(id); return true; }
        return false;
    }
    bool canRemoveSerialNode(const Card& c) const
    {
        return !mixerView && c.face == Card::Face::node && c.state.removable
            && actions.removeAndReconnect && actions.canRemoveAndReconnect && actions.canRemoveAndReconnect(c.state.id);
    }
    bool nodeHasCables(const Card& c) const
    {
        return c.face == Card::Face::node && std::any_of(leads.begin(), leads.end(), [&](const auto& lead)
        { return lead.source == c.state.id || lead.destination == c.state.id; });
    }
    void removeSelection(bool reconnectSerial = true)
    {
        auto* c = card(selectedId);
        if (!c || (mixerView && !c->isVisible()) || !c->state.confirmed || !c->state.removable) return;
        if (c->face == Card::Face::insert && guidedRouteNeedsReview()) return;
        const auto id = selectedId;
        if (reconnectSerial && canRemoveSerialNode(*c))
        {
            const auto callback = actions.removeAndReconnect;
            callback(id); return;
        }
        if (reconnectSerial && nodeHasCables(*c))
        {
            if (!juce::Component::getCurrentlyModalComponent()) showCardMenu(id, c);
            return;
        }
        // Removing an INSERT closes its unique series chain, just like its X.
        // Hidden cards can retain an old face after changing the rack bank.
        if (mixerView && rackMode == 0 && c->isVisible() && c->getParentComponent() == &rackBoard
            && c->face == Card::Face::insert && actions.removeInsert)
        {
            const auto anchor = deskChannelId; const auto callback = actions.removeInsert;
            callback(anchor, id); return;
        }
        if (actions.remove) { const auto callback = actions.remove; callback(id); }
    }
    void visitControls(const std::function<void(juce::Rectangle<int>)>& visit) const
    {
        for (const auto& c : cards)
        {
            if (!c->isVisible() || c->getParentComponent() == &workspace) continue;
            for (auto* child : c->getChildren())
                if (child->isVisible() && (dynamic_cast<juce::Button*>(child) || dynamic_cast<juce::Slider*>(child) || dynamic_cast<juce::Label*>(child)))
                {
                    auto box = patchPanel.getLocalArea(child, child->getLocalBounds());
                    if (!box.isEmpty()) visit(box);
                }
        }
    }
    void visitPatchOcclusions(const std::function<void(juce::Rectangle<int>)>& visit) const
    {
        if (!inspector.isEmpty()) visit(inspector);
        visitControls([&](juce::Rectangle<int> box) { visit(box.expanded(1)); });
        for (const auto& machine : cards)
        {
            if (!machine->isVisible()) continue;
            if (isTerminal(machine->state))
                visit(machine->state.kind == PatchGraph::Kind::source
                    ? machine->getBounds().withTrimmedRight(30) : machine->getBounds().withTrimmedLeft(30));
        }
    }
    void projectNodeChassisLayers()
    {
        nodeChassisMask.clear();
        nodeJackRails.clear();
        for (auto& entry : nodeSocketCovers) entry.second.clear();
        auto& inFront = nodeChassisFrontScratch;
        inFront.clear();
        const auto clip = viewport.getBounds();
        // JUCE paints siblings from back to front. A rear machine's metal
        // cannot mask the front machine's own jack rail.
        for (int index = workspace.getNumChildComponents() - 1; index >= 0; --index)
        {
            auto* machine = dynamic_cast<Card*>(workspace.getChildComponent(index));
            if (!machine || !machine->isVisible()) continue;
            const auto bounds = patchPanel.getLocalArea(machine, machine->getLocalBounds()).getIntersection(clip);
            if (bounds.isEmpty()) continue;
            auto& rail = machine->projectedJackRail;
            rail.clear();
            rail.addWithoutMerging(patchPanel.getLocalArea(machine,
                machine->getLocalBounds().withTrimmedTop(machine->getHeight() - 26)).getIntersection(clip));
            auto& face = nodeChassisFaceScratch;
            face.clear();
            face.addWithoutMerging(patchPanel.getLocalArea(machine,
                machine->getLocalBounds().withTrimmedBottom(26)).getIntersection(clip));
            const auto socketArea = bounds.expanded(32);
            for (auto cover : inFront)
            {
                if (!socketArea.intersects(cover)) continue;
                nodeSocketCovers[machine->state.id].add(cover);
                if (bounds.intersects(cover))
                {
                    face.subtract(cover);
                    rail.subtract(cover);
                }
            }
            // Subtracting the full bounds of all front cards above already
            // made these face fragments disjoint from the accumulated mask.
            for (const auto fragment : face) nodeChassisMask.addWithoutMerging(fragment);
            if (!rail.isEmpty()) nodeJackRails.push_back(machine);
            inFront.push_back(bounds);
        }
    }
    void refreshNodeInputPresentation()
    {
        if (!nodeInputPresentationDirty) return;
        nodeInputPresentationDirty = false;
        for (auto& c : cards)
        {
            const auto& endpoint = c->state;
            std::vector<bool> presented(size_t(juce::jmax(0, endpoint.inputPorts)), true);
            int unused = 0;
            if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.inputPorts > 1)
            {
                std::fill(presented.begin(), presented.end(), false);
                for (const auto& edge : leads)
                    if (edge.destination == endpoint.id && edge.inputPort >= 0 && edge.inputPort < endpoint.inputPorts) presented[size_t(edge.inputPort)] = true;
                unused = int(std::count(presented.begin(), presented.end(), false));
                const auto spare = std::find(presented.begin(), presented.end(), false);
                if (spare != presented.end()) *spare = true;
                for (int port = 0; port < endpoint.inputPorts; ++port)
                    if (patchPanel.holdsInputPresentation(endpoint.id, port)) presented[size_t(port)] = true;
            }
            if (c->nodeInputPresentation != presented || c->nodeUnusedInputs != unused)
            { c->nodeInputPresentation = std::move(presented); c->nodeUnusedInputs = unused; c->repaint(); }
        }
    }
    void projectNodeSockets(bool cameraProjection = false, juce::Rectangle<int> chassisDamage = {}, bool followingPointer = false)
    {
        if (mixerView || layingOut || nodeSocketProjectionBusy || viewport.getWidth() <= 0) return;
        if (nodeMap.isVisible()) nodeMap.repaint();
        const juce::ScopedValueSetter<bool> projecting(nodeSocketProjectionBusy, true);
        refreshNodeInputPresentation();
        projectNodeChassisLayers();
        // At map scale several stereo legends would occupy the same few
        // pixels. Keep split L/R paths, physical plugs and their hits intact.
        patchPanel.setCompactLegends(nodeScale < locatorScale);
        patchPanel.setPaintDamageBounds(nodePresentationBody());
        auto& sockets = nodeSocketScratch;
        sockets.clear();
        for (const auto& c : cards)
        {
            const auto& endpoint = c->state;
            const bool terminal = isTerminal(endpoint);
            const auto clip = terminal ? c->getBounds().toFloat() : viewport.getBounds().toFloat();
            const bool standardTransform = !c->isTransformed() && (terminal || c->getParentComponent() == &workspace);
            const auto origin = standardTransform ? patchPanel.getLocalPoint(c.get(), juce::Point<float>{}) : juce::Point<float>{};
            const float scale = terminal ? 1.f : nodeScale;
            const auto append = [&](bool output, int channel, int port)
            {
                const auto socket = c->socket(output, channel, port);
                auto point = standardTransform ? origin + socket * scale : patchPanel.getLocalPoint(c.get(), socket);
                const bool visible = c->isVisible() && clip.contains(juce::Rectangle<float>(point.x - 14, point.y - 14, 28, 37));
                // An offscreen jack is a reveal marker, never a target under
                // a fixed upright or behind the machine-information panel.
                if (!visible && !clip.isEmpty()) point = {juce::jlimit(clip.getX() + 2, clip.getRight() - 2, point.x),
                    juce::jlimit(clip.getY() + 2, clip.getBottom() - 2, point.y)};
                auto hit = juce::Rectangle<float>(point.x - 14, point.y - 14, 28, 37).getIntersection(clip);
                sockets.push_back({endpoint.id, c->patchDisplayName, output, channel, port, point, visible, hit, output || c->nodeInputPresented(port)});
            };
            for (int port = 0; port < endpoint.inputPorts; ++port) for (int channel = 0; channel < 2; ++channel) append(false, channel, port);
            if (endpoint.kind != PatchGraph::Kind::sink) for (int channel = 0; channel < 2; ++channel) append(true, channel, 0);
        }
        if (patchPanel.connections() == leads) patchPanel.updateGeometryReusing(sockets, cameraProjection, chassisDamage, followingPointer);
        else patchPanel.configure(std::move(sockets), leads);
        layoutOverviewKeys();
    }
    float overviewScaleFor(int extentX, int extentY) const
    {
        // The reversible arrange action keeps its original candidate scoring.
        const auto scale = juce::jmin(1.f, float(juce::jmax(1, viewport.getWidth() - 12)) / juce::jmax(1, extentX),
            float(juce::jmax(1, viewport.getHeight() - 12)) / juce::jmax(1, extentY));
        return juce::jlimit(.5f, 1.f, std::floor(scale * 8.f) / 8.f);
    }
    float overviewScaleFor() const
    {
        const auto content = nodeCameraContent();
        // 152px maximum resting slack (including a separate R lead), plug
        // offset and ink room stay physical at every camera density.
        return juce::jlimit(.01f, 1.f, juce::jmin(float(juce::jmax(1, viewport.getWidth() - 32)) / juce::jmax(1.f, content.getWidth()),
            juce::jmax(1.f, viewport.getHeight() - 32.f - frameCableRoom()) / juce::jmax(1.f, content.getHeight())));
    }
    juce::Rectangle<int> nodePresentationBody() const
    {
        // A context shield owns the toolbar too. Its visible 64px must not
        // lose 46px to the ordinary NODE toolbar reservation.
        return nodeVisibleContext.isEmpty() ? nodeBody : getLocalBounds().getIntersection(nodeVisibleContext);
    }
    juce::Rectangle<int> nodeMiddleBounds(juce::Rectangle<int> body) const
    {
        const auto normal = nodeBody.withTrimmedLeft(inputBounds.getWidth() + 8).withTrimmedRight(outputBounds.getWidth() + 8);
        return juce::Rectangle<int>(normal.getX(), body.getY(), normal.getWidth(), body.getHeight()).getIntersection(body);
    }
    void reflowNodeViewport(bool preserveCentre)
    {
        if (mixerView) return;
        const auto old = viewport.getBounds(), middle = nodeMiddleBounds(nodePresentationBody());
        const auto next = middle.withTrimmedRight(nodeInformationOpen ? 228 : 0);
        const auto pan = nodeCameraPan;
        const auto world = (pan + cameraCentre()) / nodeScale;
        const bool sizeChanged = old.getWidth() != next.getWidth() || old.getHeight() != next.getHeight();
        if (preserveCentre && sizeChanged) { stopNodeCamera(); endCameraPan(false); }
        if (sizeChanged) cancelCardRefinement(false);
        juce::ScopedValueSetter<bool> applying(applyingNodeCamera, true);
        inspector = nodeInformationOpen ? middle.withLeft(juce::jmax(middle.getX(), middle.getRight() - 220)) : juce::Rectangle<int>();
        viewport.setBounds(next);
        nodeCameraLayer.setBounds(0, 0, next.getWidth(), next.getHeight());
        viewport.setViewPosition(0, 0);
        nodeCameraPan = preserveCentre && sizeChanged ? world * nodeScale - cameraCentre() : pan;
        updateNodeTransform();
        updateCameraCaption();
    }
    void layoutNodeTerminals()
    {
        if (mixerView) return;
        const auto visible = nodePresentationBody();
        patchPanel.setCableDropLimit(shortCableDrop());
        for (auto& c : cards) if (isTerminal(c->state))
        {
            const auto column = c->state.kind == PatchGraph::Kind::source ? inputBounds : outputBounds;
            const auto bounds = juce::Rectangle<int>(column.getX(), visible.getY(), column.getWidth(), visible.getHeight()).getIntersection(visible);
            const bool compact = bounds.getHeight() < minimumNodeBody || (!nodeVisibleContext.isEmpty() && bounds.getHeight() < 300);
            const bool faceChanged = c->face != Card::Face::terminal || c->contextTerminalCompact != compact;
            const bool sizeChanged = c->getWidth() != bounds.getWidth() || c->getHeight() != bounds.getHeight();
            if (c->getParentComponent() != this) addAndMakeVisible(*c);
            c->face = Card::Face::terminal; c->contextTerminalCompact = compact;
            c->setBounds(bounds); c->setVisible(!bounds.isEmpty());
            if (faceChanged && !sizeChanged) c->resized();
            else if (!sizeChanged && !compact) c->layoutOutputConnection();
            if (faceChanged) c->repaint();
        }
    }
    void rememberNodeLayers()
    {
        nodeReturnLayers.clear();
        for (auto* child : workspace.getChildren())
            if (auto* machine = dynamic_cast<Card*>(child)) nodeReturnLayers.push_back(machine->state.id);
    }
    void resizeNodeWorkspace(juce::Rectangle<float> content)
    {
        const auto logicalView = nodeMiddleBounds(nodeBody).withTrimmedRight(nodeInformationOpen ? 228 : 0);
        int width = juce::jmax(logicalView.getWidth() - 12, int(std::ceil(content.getRight())) + 24);
        int height = juce::jmax(logicalView.getHeight() - 12, int(std::ceil(content.getBottom())) + 24);
        for (const auto& card : cards)
            if (card->getParentComponent() == &workspace)
            {
                width = juce::jmax(width, card->getRight() + 40);
                height = juce::jmax(height, card->getBottom() + 65);
            }
        workspace.setSize(juce::jmax(1, width), juce::jmax(1, height));
    }
    void layoutCards()
    {
        if (layingOut || (!mixerView && viewport.getWidth() <= 0)) return;
        if (mixerView) { layoutMixer(); return; }
        if (nodeVisibleContext.isEmpty()) stopNodeCamera();
        cancelCardRefinement(false);
        ++nodeLayouts;
        const auto presentedPan = nodeCameraPan;
        const juce::Point<int> viewportSize{viewport.getWidth(), viewport.getHeight()};
        const bool fullView = nodeVisibleContext.isEmpty();
        const bool viewportChanged = fullView && nodeCameraViewportSize != viewportSize;
        if (fullView) nodeCameraViewportSize = viewportSize;
        {
        juce::ScopedValueSetter<bool> guard(layingOut, true);
        patchPanel.setVisible(true);
        layoutNodeTerminals();
        for (auto& c : cards)
        {
            if (isTerminal(c->state))
                continue;
            if (c->getParentComponent() != &workspace) workspace.addAndMakeVisible(*c); else c->setVisible(true);
            c->face = Card::Face::node;
            const int width = c->state.inputPorts > 1 ? 310 : 228;
            const int height = 234;
            const auto p = position(c->state.id);
            const bool sizeChanged = c->getWidth() != width || c->getHeight() != height;
            c->setBounds(p.x, p.y, width, height);
            if (!sizeChanged) c->resized(); // Equal-size cards still need to adopt their new face.
        }
        // Reparenting and rebuilding append cards to the front of the workspace.
        // Restore the existing node stack while leaving new machines in front.
        for (auto it = nodeReturnLayers.rbegin(); it != nodeReturnLayers.rend(); ++it)
            if (auto* machine = card(*it); machine && machine->getParentComponent() == &workspace)
                machine->toBack();
        nodeReturnLayers.clear();
        updateNodeTransform();
        patchPanel.setViewScale(1.f);
        patchPanel.setBounds(getLocalBounds()); patchPanel.toFront(false);
        const auto content = nodeCameraContent();
        // Logical extents describe the machines only; they never constrain
        // the signed NODE camera or require padding/rebasing during a gesture.
        resizeNodeWorkspace(content);
        bool firstFraming = false;
        if (fullView && !moving && firstViewPending && (firstViewEligible || viewportChanged)
            && !content.isEmpty() && viewport.getWidth() > 48 && viewport.getHeight() > 48)
        {
            // Defer framing until the real viewport needs it. For dense graphs,
            // start at a readable machine and leave the full patch to View All.
            if (content.getWidth() > viewport.getWidth() - 32 || content.getHeight() > viewport.getHeight() - 32 - frameCableRoom())
            {
                firstViewPending = firstViewEligible = false;
                firstFraming = true;
                nodeOverview = true;
                if (overviewScaleFor() < locatorScale)
                {
                    auto* machine = card(selectedId);
                    if (!machine || isTerminal(machine->state))
                    {
                        const auto firstEffect = std::find_if(cards.begin(), cards.end(), [](const auto& candidate)
                        { return candidate->state.kind == PatchGraph::Kind::processor; });
                        machine = firstEffect == cards.end() ? nullptr : firstEffect->get();
                    }
                    if (machine)
                    {
                        // A provisional host can still resize before the listener
                        // navigates. Keep this machine in view at its final size.
                        firstViewPending = true;
                        nodeOverview = false;
                        const auto bounds = machine->getBounds().toFloat();
                        const auto scale = juce::jmin(1.f, (viewport.getWidth() - 24.f) / bounds.getWidth(),
                            (viewport.getHeight() - 24.f) / bounds.getHeight());
                        applyNodeCamera(scale, bounds.getCentre(), cameraCentre());
                    }
                }
            }
            else if (!juce::Rectangle<float>(16.f, 16.f, viewport.getWidth() - 32.f,
                         viewport.getHeight() - 32.f - frameCableRoom()).contains(content.transformedBy(workspace.getTransform())))
            { applyNodeCamera(1.f, content.getCentre(), frameCameraCentre()); firstFraming = true; }
        }
        // View All is a camera choice. Unchanged control/graph rebuilds must
        // not frame again; only first embedding or an actual viewport resize.
        if (fullView && nodeOverview && !moving && (viewportChanged || firstFraming))
            applyNodeCamera(overviewScaleFor(), content.getCentre(), frameCameraCentre());
        else if (!firstFraming)
        { presentNodeCamera(nodeScale, presentedPan); }
        }
        projectNodeSockets();
    }
    bool layoutMixer()
    {
        if (!mixerView || layingOut || getWidth() <= 0 || getHeight() <= 0) return false;
        ++mixerLayouts;
        if (!validSendReturn()) clearSendReturn();
        juce::ScopedValueSetter<bool> guard(layingOut, true);
        // A shared viewport must not carry one channel's chain-tail position
        // into another channel. Ordinary refresh/fader layouts keep their
        // position; explicit endpoint reveal scrolls to its row afterwards.
        const auto rackOwner = rackMode == 0 || rackMode == 3 ? deskChannelId : juce::String();
        const bool changedRack = rackMode != laidOutRackMode || rackOwner != laidOutRackOwner;
        laidOutRackMode = rackMode; laidOutRackOwner = rackOwner;
        patchPanel.setVisible(false);
        composeDesk();
        layoutToolbar();
        rackIds.clear();
        if (rackMode == 0) { if (const auto* strip = projection.strip(deskChannelId)) rackIds = strip->inserts; }
        else if (rackMode == 3) { for (const auto& send : projection.sends) if (send.source == deskChannelId) rackIds.push_back(send.id); }
        else rackIds = rackMode == 1 ? projection.external : projection.waiting;
        std::vector<int> rackOffsets, rackHeights; int rackHeight=0;
        const auto rackFace = rackMode == 0 ? Card::Face::insert : rackMode == 3 ? Card::Face::send : Card::Face::patch;
        const bool shortPreview = shortMixerPreview();
        for(const auto& id:rackIds)
        {
            auto* c=card(id);
            const int height = shortPreview ? previewRow : c ? c->rackFaceHeightFor(rackFace, rackViewport.getWidth()-12) : 112;
            rackOffsets.push_back(rackHeight); rackHeights.push_back(height); rackHeight+=height+2;
        }
        int x = 0;
        const auto mount = [](Card& c, juce::Component& parent, Card::Face face, juce::Rectangle<int> bounds)
        {
            c.face = face;
            if (c.getParentComponent() != &parent) parent.addAndMakeVisible(c); else c.setVisible(true);
            const bool sizeChanged = c.getWidth() != bounds.getWidth() || c.getHeight() != bounds.getHeight();
            c.setBounds(bounds);
            // JUCE already calls resized when setBounds changes the size.
            // At equal size, still adopt the current face and control state.
            if (!sizeChanged) c.resized();
        };
        for (auto& c : cards)
        {
            if (c->state.kind == PatchGraph::Kind::source)
                mount(*c, *this, Card::Face::input, inputBounds);
            else if (c->state.kind == PatchGraph::Kind::sink)
                mount(*c, *this, Card::Face::output, outputBounds);
            else if (c->state.kind == PatchGraph::Kind::mixer && c->state.lane >= 0)
            {
                mount(*c, workspace, Card::Face::strip, {x, 0, deskStripWidth, deskBounds.getHeight()});
                x += deskStripWidth;
            }
            else
            {
                const auto found = std::find(rackIds.begin(), rackIds.end(), c->state.id);
                if (found != rackIds.end())
                {
                    const auto index=size_t(found-rackIds.begin());
                    mount(*c, rackBoard, rackFace, {0, rackOffsets[index], rackViewport.getWidth()-12, rackHeights[index]});
                }
                else c->setVisible(false);
            }
        }
        workspace.setSize(juce::jmax(viewport.getWidth(), x), deskBounds.getHeight());
        layoutBankKeys(x);
        if (shortPreview && !rackIds.empty()) rackHeight -= previewPitch - previewRow;
        rackBoard.setSize(juce::jmax(1, rackViewport.getWidth() - 12), juce::jmax(rackViewport.getHeight(),rackHeight));
        if (changedRack) { rackViewport.setViewPosition(0, 0); rackWarmTimer.stopTimer(); rackWarmArea = {}; }
        rackChainOwner = deskChannelId;
        rackChainIds = rackMode == 0 && mixerWiringVisible ? projection.insertPathIds(deskChannelId, model, leads) : std::vector<juce::String>{};
        refreshDeskControls();
        refreshSelection(); layoutDeskApron();
        // Desk/rack presentation changes belong here, not to a local apron refresh.
        repaint();
        if (insertDrag.active) updateInsertDrop(); // Equal-layout metadata refresh must not drop the user's grab.
        return true;
    }
    // The output rack may start at an insert instead of MIX. Only the
    // proven, exclusive stereo chain above OUTPUT represents that jack.
    bool feedsOutputInserts(const DeskProjection::Strip& strip) const noexcept
    {
        const auto& master = projection.output;
        return master.id == "OUTPUT" && !master.complex && master.channels == 3
            && master.inputEndpoint.isEmpty() && !master.inserts.empty() && master.inputSourceId == strip.id;
    }
    juce::String mainDestinationCaption(const DeskProjection::Strip& strip) const
    {
        if (feedsOutputInserts(strip)) return juce::String::fromUTF8("输出");
        using Target = DeskProjection::MainTarget;
        switch (projection.mainTarget(strip))
        {
            case Target::output: return juce::String::fromUTF8("输出");
            case Target::mix: return juce::String::fromUTF8("主混音");
            case Target::none: return {};
        }
        return {};
    }
    juce::String stripInputCaption(const DeskProjection::Strip& strip) const
    {
        if (strip.complex) return juce::String::fromUTF8("自定义输入");
        if (strip.inputSourceId == "INPUT") return juce::String::fromUTF8("系统输入");
        // A downstream strip may be created before its source's card.
        // Use the projected source ID, never the spelling alone.
        if (strip.input.startsWith("CHANNEL ") && strip.inputSourceId.isNotEmpty())
            for (const auto& endpoint : model)
                if (endpoint.id == strip.inputSourceId && endpoint.kind == PatchGraph::Kind::mixer)
                    return Card::faderCaption(strip.input, endpoint.lane);
        return strip.input;
    }
    juce::String stripDestinationCaption(const DeskProjection::Strip& strip) const
    {
        const auto target = projection.mainTarget(strip);
        const auto main = mainDestinationCaption(strip);
        const bool throughInserts = feedsOutputInserts(strip);
        bool hasOutgoing = false;
        for (const auto& edge : leads)
        {
            if (edge.source != strip.id) continue;
            hasOutgoing = true;
            if (throughInserts && edge.destination == projection.output.inserts.front()
                && edge.inputPort == 0 && edge.sourceChannel == edge.destinationChannel) continue;
            if (target != DeskProjection::MainTarget::none && (edge.destination == "OUTPUT" || edge.destination == "MIX")
                && edge.sourceChannel == edge.destinationChannel) continue;
            const bool send = std::any_of(projection.sends.begin(), projection.sends.end(), [&](const auto& route)
                { return route.source == strip.id && route.id == edge.destination; });
            if (!send) return juce::String::fromUTF8("自定义接线");
        }
        if (main.isNotEmpty())
        {
            if (strip.hasInput && !strip.complex) return juce::String::fromUTF8("→ ") + main;
            return juce::String::fromUTF8(throughInserts || target == DeskProjection::MainTarget::output ? "已接输出" : "已接主混音");
        }
        return juce::String::fromUTF8(hasOutgoing ? "仅发送" : "未接输出");
    }
    // Search can only address the same empty, editable slot as the six keys.
    // A live draft, send or ambiguous connection still uses its own workflow.
    bool firstSearchTarget() const
    {
        if (!actions.addListening || !actions.searchInsert || !connectionsKnown || showsRackDraftSlot()) return false;
        return deskChannelId == "OUTPUT" ? listeningStack() && isStereoPassThrough() : showsChannelStarters();
    }
    using StarterKeys = std::array<Card::FocusButton, ListeningBanks::slots>;
    struct ExtraChoices
    {
        ListeningBanks sections;
        std::array<StarterKeys, ListeningBanks::count - 1> pages;
    };
    void setupStarter(Card::FocusButton& key, const StarterEffect& effect)
    {
        key.setComponentID(juce::String("starterEffect-") + effect.id);
        key.setButtonText(juce::String::fromUTF8(effect.title));
        key.starterID = effect.id;
        key.screenSubtitle = juce::String::fromUTF8(effect.shortPurpose);
        key.setTooltip(juce::String::fromUTF8(effect.purpose));
        key.setDescription(key.getTooltip());
        key.setWantsKeyboardFocus(true);
        key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        key.captureOpeningPointer = key.screenGlyph = true;
        key.setBufferedToImage(true);
    }
    StarterKeys& shownStarters()
    {
        const auto page = extraChoices && extraChoices->sections.isVisible() ? extraChoices->sections.active() : 0;
        return page ? extraChoices->pages[page - 1] : starterKeys;
    }
    void showStarters(bool visible)
    {
        const bool expanded = visible && extraChoices && firstSearch && firstSearch->isVisible();
        if (extraChoices)
        {
            extraChoices->sections.setVisible(expanded);
            for (size_t p = 0; p < extraChoices->pages.size(); ++p)
                for (auto& key : extraChoices->pages[p])
                    key.setVisible(expanded && p + 1 == extraChoices->sections.active());
        }
        const auto common = visible && (!expanded || !extraChoices->sections.active());
        for (auto& key : starterKeys) key.setVisible(common);
    }
    void createExtraChoices()
    {
        // Match the lifetime of the search. A queued click must never
        // land on a different channel that inherited the same coordinates.
        extraChoices = std::make_unique<ExtraChoices>();
        auto& selector = extraChoices->sections;
        selector.onChange = [this] { if (firstSearchReady() && !firstSearch->viewingResults()) showStarters(true); };
        selector.onUp = [this] { if (firstSearchReady()) shownStarters().back().grabKeyboardFocus(); };
        addChildComponent(selector);
        for (size_t p = 0; p < extraChoices->pages.size(); ++p)
            for (size_t i = 0; i < starterKeys.size(); ++i)
            {
                auto& key = extraChoices->pages[p][i];
                const auto* effect = ListeningBanks::effect(p + 1, i);
                if (!effect) continue;
                setupStarter(key, *effect);
                if (!p && !i) key.setComponentID(key.getComponentID() + "-eq");
                key.onClick = [this, &key, effect]
                {
                    if (key.isShowing() && key.isEnabled() && firstSearchReady() && !firstSearch->viewingResults())
                        chooseStarter(effect->id, key.pointerRelease);
                };
                addChildComponent(key);
            }
        arrangeExtraChoices();
    }
    void arrangeExtraChoices()
    {
        if (!extraChoices || !firstSearchFits()) return;
        for (auto& bank : extraChoices->pages)
            for (size_t i = 0; i < starterKeys.size(); ++i)
                bank[i].setBounds(starterKeys[i].getBounds());
        insertAdd.setBounds(extraChoices->sections.fit(starterFooter));
    }
    bool firstSearchFits() const
    {
        return rackBayBounds.getHeight() >= 306 && rackBayBounds.getWidth() >= (deskChannelId == "OUTPUT" ? 532 : 340)
            && firstSearchTarget();
    }
    bool firstSearchReady() const
    {
        return firstSearch && firstSearch->isShowing() && firstSearch->isEnabled()
            && firstSearchOwner == deskChannelId && firstSearchRevision == wiringRevision
            && firstSearchFits() && !juce::Component::getCurrentlyModalComponent();
    }
    void hideFirstSearch(bool reset)
    {
        if (!firstSearch) return;
        firstSearch->setVisible(false);
        if (reset) firstSearch->resetRackQuery();
    }
    void arrangeFirstSearch()
    {
        firstSearch->setBounds(rackBayBounds.reduced(6, 0).withHeight(firstSearch->viewingResults() ? 306 : 50));
    }
    bool refreshFirstSearch()
    {
        if (!firstSearchFits())
        {
            hideFirstSearch(!firstSearchTarget());
            return false;
        }
        // Retire the old buttons as well as their text. JUCE may still have
        // a Return / Invoke queued against the previous strip's confirmation.
        if (!firstSearch || firstSearchOwner != deskChannelId
            || (deskChannelId != "OUTPUT" && firstSearchRevision != wiringRevision))
        {
            extraChoices.reset();
            firstSearch.reset();
            firstSearchOwner = deskChannelId;
            firstSearch = std::make_unique<ListeningStart>([this](const ListeningStart::Option& target)
            {
                if (!firstSearchReady()) return;
                const auto owner = firstSearchOwner;
                const auto accept = actions.addListening;
                accept(owner, target);
            }, ListeningStart::Destination::emptyRack, [this](bool results)
            {
                if (!firstSearch || !firstSearch->isVisible()) return;
                arrangeFirstSearch();
                showStarters(!results);
                insertAdd.setVisible(!results && showsInsertAddSlot());
            }, [this](const StarterEffect& effect)
            {
                if (firstSearchReady()) chooseStarter(effect.id, {});
            }, [this](const juce::String& text)
            {
                if (!firstSearchReady()) return;
                const auto owner = firstSearchOwner;
                const auto open = actions.searchInsert;
                open(owner, text);
            });
            firstSearch->focusEffects = [this](bool forward)
            {
                auto& key = forward ? shownStarters().front() : shownStarters().back();
                if (key.isShowing() && key.isEnabled()) key.grabKeyboardFocus();
            };
            addChildComponent(*firstSearch);
            createExtraChoices();
        }
        firstSearchRevision = wiringRevision;
        if (const auto* lane = card(deskChannelId); lane && deskChannelId != "OUTPUT")
        {
            juce::String source;
            int port = -1;
            const auto pair = DeskProjection::inputChannels(leads, deskChannelId, source, port);
            const auto* before = pair == 3 && source != "INPUT" ? card(source) : nullptr;
            firstSearch->setRackRoute(before ? before->deskFaceName() : juce::String(), lane->deskFaceName());
        }
        arrangeFirstSearch();
        firstSearch->setVisible(true);
        return firstSearch->viewingResults();
    }
    void refreshDeskControls()
    {
        const bool offerParallel = workspaceNavigationExternal && isGuidedEffectsRack() && !joinedFaders()
            && (!listeningStack() || (stackTools && inspector.getWidth() >= 450))
            && actions.addParallelEffect && actions.parallelEffectBlockReason;
        parallelEffect.setVisible(offerParallel);
        if (offerParallel)
        {
            const auto reason = actions.parallelEffectBlockReason();
            parallelEffect.setEnabled(reason.isEmpty());
            parallelEffect.setTooltip(reason.isEmpty()
                ? juce::String::fromUTF8("选一个效果，自动接到新并联通道。支路初始静音。") : reason);
        }
        const auto* selected = card(deskChannelId); legacyClear.setVisible(!machineEditingContext && selected && selected->state.solo);
        const bool source = selected && selected->state.kind == PatchGraph::Kind::source;
        const bool sendChannel = selected && selected->state.kind == PatchGraph::Kind::mixer && selected->state.lane >= 0;
        const bool showSend = sendChannel && (mixerWiringVisible || rackMode == 3
            || (actions.send && projection.strips.size() > 1)
            || std::any_of(projection.sends.begin(), projection.sends.end(),
                [this](const auto& send) { return send.source == deskChannelId; }));
        fxTab.setVisible(!machineEditingContext && (rackMode != 0 || showSend));
        fxTab.setButtonText(juce::String::fromUTF8("插入效果"));
        sendTab.setVisible(!machineEditingContext && showSend && (rackMode == 0 || rackMode == 3));
        const bool reviewRoute = guidedRouteNeedsReview(), returnToOutput = guidedInputSelected();
        const auto* selectedStrip = projection.strip(deskChannelId);
        const auto* sidechainOnly = reviewRoute && selectedStrip ? card(selectedStrip->sidechainOnlyInsert) : nullptr;
        const bool inlineStarters = hasInlineEffectChoices();
        const bool openDraft = showsRackDraftSlot();
        const bool draftReady = openDraft && actions.rackDraftReady();
        const bool quickSlot = openDraft && quickOutputAppend && deskChannelId == "OUTPUT" && !inlineStarters;
        rackViewport.setDescription(juce::String::fromUTF8(showsDirectSignalPath()
            ? "输入经过效果列表，从上到下处理后送往输出。添加效果会自动连接。"
            : "在效果架内滚动可上下浏览。"));
        const bool searchResults = refreshFirstSearch();
        insertAdd.setVisible(!searchResults && showsInsertAddSlot());
        insertAdd.firstEffect = !inlineStarters && !reviewRoute && !mixerWiringVisible && rackIds.empty();
        insertAdd.ordinal = !inlineStarters && !reviewRoute && !returnToOutput && isGuidedEffectsRack() ? int(rackIds.size()) + 1 : 0;
        insertAdd.reorderInset = isGuidedEffectsRack() && rackIds.size() > 1 && card(rackIds.front())
            && canDragInsert(*card(rackIds.front())) ? 22 : 0;
        const bool chooseInput = vacantChannelJack(false).isNotEmpty();
        const bool offerOutput = insertAdd.isVisible() && !inlineStarters && !openDraft
            && !reviewRoute && !chooseInput && vacantChannelJack(true).isNotEmpty();
        chooseOutput.setVisible(offerOutput);
        if (insertAdd.isVisible() && !inlineStarters)
        {
            auto area = addSlotBounds;
            if (offerOutput)
            {
                chooseOutput.setBounds(area.removeFromLeft(area.getWidth() / 2));
                insertAdd.firstEffect = false;
            }
            insertAdd.setBounds(area);
        }
        if (chooseInput || offerOutput) insertAdd.ordinal = 0;
        insertAdd.setButtonText(juce::String::fromUTF8(chooseInput ? "选择输入来源…" : returnToOutput ? "主输出效果 ›" : sidechainOnly ? "查看侧链接线 ›" : reviewRoute ? "查看完整声路 ›"
            : inlineStarters && firstSearchFits() && rackBayBounds.getWidth() < 442 ? "效果库  ›"
                : inlineStarters ? (listeningStack() || showsChannelStarters() ? "全部效果和插件  ›" : "浏览全部效果") : quickSlot ? "+ 添加效果"
            : openDraft && listeningStack() ? "+ 添加效果 · 先编辑再应用" : openDraft ? "+ 添加效果到草稿"
            : insertAdd.firstEffect ? "+ 添加第一个效果" : "+ 添加效果"));
        insertAdd.setTitle(insertAdd.getButtonText());
        sendAdd.setVisible(!machineEditingContext && rackMode == 3 && sendChannel && bool(actions.send));
        juce::String inputSource; int inputCount = 0, inputMask = 0, inputPort = -1; bool stereo = true;
        for (const auto& edge : leads) if (edge.destination == deskChannelId)
        {
            ++inputCount; stereo &= edge.sourceChannel == edge.destinationChannel && (inputSource.isEmpty() || inputSource == edge.source) && (inputPort < 0 || inputPort == edge.inputPort);
            inputSource = edge.source; inputPort = edge.inputPort; inputMask |= 1 << edge.sourceChannel;
        }
        const bool canAdd = !returnToOutput && creationEnabled && actions.addInsert
            && stereo && inputCount == 2 && inputMask == 3
            && (!actions.canInsert || actions.canInsert(deskChannelId, -1));
        insertBlockReason = openDraft ? juce::String::fromUTF8(draftReady ? "" : "等待当前操作确认")
            : returnToOutput ? juce::String() : !creationEnabled ? juce::String::fromUTF8("当前不可编辑")
            : inputCount == 0 ? juce::String::fromUTF8("先连接此通道的输入")
            : !stereo || inputCount != 2 || inputMask != 3 ? juce::String::fromUTF8("请在节点视图编辑此接线")
            : !canAdd && actions.addInsert ? juce::String::fromUTF8("此处没有可用的效果插槽") : juce::String();
        insertAdd.setEnabled(chooseInput || returnToOutput || reviewRoute || (openDraft ? draftReady : canAdd));
        for (auto& key : starterKeys)
            key.setEnabled(openDraft ? draftReady && firstEffectBlock.isEmpty() : canAdd);
        if (firstSearch && firstSearch->isVisible())
        {
            firstSearch->setEnabled(canAdd);
            extraChoices->sections.setEnabled(canAdd);
            for (auto& bank : extraChoices->pages)
                for (auto& key : bank) key.setEnabled(canAdd);
        }
        showStarters(inlineStarters && !searchResults);
        insertAdd.setTooltip(chooseInput ? juce::String::fromUTF8("只连接选中的立体声输入，保留原有输出。取消不会改动接线。")
            : returnToOutput ? juce::String::fromUTF8("回到主输出效果架")
            : sidechainOnly ? juce::String::fromUTF8("定位「") + sidechainOnly->state.name
                + juce::String::fromUTF8("」。这台效果器只接了侧链，主输入未接。")
            : reviewRoute ? juce::String::fromUTF8("打开节点视图并显示整条声路。")
            : insertBlockReason.isNotEmpty() ? insertBlockReason
            : inlineStarters && !openDraft ? juce::String::fromUTF8("搜索全部内置效果和已扫描的插件，添加到当前效果架。")
            : quickSlot ? juce::String::fromUTF8("点选常用效果即可串联试听。要查找其他效果，选「搜索与全部效果」。")
            : openDraft && listeningStack() ? juce::String::fromUTF8("打开草稿选择效果。点「应用修改」后才会切换当前机架。")
            : openDraft ? juce::String::fromUTF8("在草稿中选择效果。打开草稿不会切换声音。")
            : offerOutput ? juce::String::fromUTF8("效果会加入此通道。要送出声音，还需选择输出去向。")
            : juce::String::fromUTF8("添加到所选通道的效果列表末尾，自动连接。"));
        insertAdd.setDescription(insertAdd.getTooltip());
        sendAdd.setEnabled(creationEnabled && bool(actions.send) && sendChannel && projection.strips.size() > 1);
        sendAdd.setTooltip(!creationEnabled ? juce::String::fromUTF8("当前不可编辑接线")
            : projection.strips.size() <= 1 ? juce::String::fromUTF8("先添加另一个通道作为发送目标")
            : juce::String::fromUTF8("将此通道的推子后信号发送到另一个通道。"));
        legacyClear.setEnabled(selected && selected->state.confirmed);
        const bool compactFooter = hasSimpleMixerPresentation();
        legacyClear.setBounds(inspector.getRight() - 101, inspector.getBottom() - (compactFooter ? 23 : 47),
            95, compactFooter ? 20 : 25);
        sendReturn.setVisible(!machineEditingContext && validSendReturn());
        const bool shortReturn = sendReturn.isVisible() && inspector.getWidth() < 416;
        const int returnWidth = shortReturn ? 84 : 144;
        if (sendReturn.isVisible())
        {
            const auto* origin = card(sendNavigationSource);
            const auto label = juce::String::fromUTF8("返回发送 · ") + (origin ? origin->deskFaceName() : sendNavigationSource);
            sendReturn.setTitle(label);
            sendReturn.setTooltip(label);
            sendReturn.setBounds(inspector.getRight() - 8 - returnWidth, inspector.getY() + 3, returnWidth, 25);
        }
        const bool singleChannel = usesSingleChannelFace();
        channelSelect.setVisible(!singleChannel && !shortMixerPreview() && (rackMode == 0 || rackMode == 3));
        viewTools.setVisible(canToggleRackWiring() && (!workspaceNavigationExternal || mixerWiringVisible));
        channelSelect.setButtonText(selected ? selected->state.name : juce::String::fromUTF8("选择通道"));
        juce::String guidedChannel;
        if (selected && (selected->face == Card::Face::strip
            || (rackMode == 0 && (hasSimpleMixerPresentation() || usesRackLabels()))))
        {
            guidedChannel = selected->deskFaceName();
            if (source) guidedChannel = juce::String::fromUTF8("输入");
            if (selected->state.kind == PatchGraph::Kind::sink) guidedChannel = juce::String::fromUTF8("主输出");
        }
        auto channelContext = juce::String::fromUTF8(source ? "输入电平" : rackMode == 3 ? "推子后发送" : "效果架")
            + (!source && rackMode == 0 && selectedStrip && !selectedStrip->inserts.empty()
                ? juce::String::fromUTF8(" · ") + juce::String(int(selectedStrip->inserts.size())) : juce::String());
        juce::String routeSummary;
        if (isGuidedEffectsRack() && rackMode == 0 && selected && selected->state.lane >= 0 && selectedStrip)
        {
            const auto sends = std::count_if(projection.sends.begin(), projection.sends.end(),
                [selectedStrip](const auto& send) { return send.source == selectedStrip->id; });
            routeSummary = channelContext;
            const auto destination = mainDestinationCaption(*selectedStrip);
            channelContext = chooseInput ? juce::String::fromUTF8("未接输入")
                : offerOutput ? juce::String::fromUTF8("未接输出")
                : destination.isNotEmpty() ? juce::String::fromUTF8("→ ") + destination
                : juce::String::fromUTF8(selectedStrip->complex ? "自定义接线" : "未直连主混音");
            routeSummary += juce::String::fromUTF8(" · 输入：") + stripInputCaption(*selectedStrip)
                + juce::String::fromUTF8(" · ") + channelContext;
            if (sends > 0)
                routeSummary += juce::String::fromUTF8(" · 发送 ") + juce::String(int(sends)) + juce::String::fromUTF8(" 路");
        }
        channelSelect.setPresentation(std::move(guidedChannel), std::move(channelContext), machineEditingContext);
        channelSelect.setDescription(juce::String::fromUTF8("当前通道：")
            + (channelSelect.guidedChannel.isNotEmpty() ? channelSelect.guidedChannel : channelSelect.getButtonText())
            + juce::String::fromUTF8(" · ") + (routeSummary.isEmpty() ? channelSelect.context : routeSummary));
        channelSelect.setWantsKeyboardFocus(!machineEditingContext);
        channelSelect.setTitle(juce::String::fromUTF8(machineEditingContext ? "当前混音通道" : "选择混音通道"));
        const auto channelHelp = juce::String::fromUTF8(isGuidedEffectsRack() && actions.addParallelChannel
            ? "选择通道或新建一条自动接线的并联通道。"
            : "选择输入、输出或通道，查看其插入效果与发送。");
        channelSelect.setTooltip((channelSelect.guidedChannel.isNotEmpty() ? channelSelect.guidedChannel + "\n" : juce::String())
            + (routeSummary.isNotEmpty() ? routeSummary + "\n" : juce::String()) + channelHelp);
        channelSelect.setMouseCursor(machineEditingContext ? juce::MouseCursor::NormalCursor : juce::MouseCursor::PointingHandCursor);
        channelSelect.setEnabled(!machineEditingContext && isEnabled() && selected && isDeskChannel(deskChannelId));
        int selectorWidth = juce::jmax(1, inspector.getWidth() - 16 - (sendReturn.isVisible() ? returnWidth + 8 : 0));
        const bool canFind = !machineEditingContext && connectionsKnown && std::any_of(cards.begin(), cards.end(),
            [](const auto& c) { return isSearchableEffect(c->state); });
        // Without a channel menu there is no secondary pointer entry point.
        // Fall back to a short title in place of the full signal diagram.
        const int minWidth = !channelSelect.isVisible() ? 100 : fitsDirectSignalDisplay(inspector.getWidth()) ? 468 : 156;
        // Keep search one tap away on a send destination. The channel menu
        // remains the fallback when even the short key would cover the name.
        const bool shortFind = shortReturn && selectorWidth < minWidth + 92 && selectorWidth >= 112 + 60;
        const int findWidth = shortFind ? 52 : 84;
        findEffect.setEnabled(canFind);
        findEffect.setButtonText(juce::String::fromUTF8(shortFind ? "查找" : "架内查找"));
        findEffect.setVisible(canFind && (shortFind || selectorWidth >= minWidth + 92));
        if (findEffect.isVisible())
        {
            findEffect.setBounds(inspector.getX() + 8 + selectorWidth - findWidth, inspector.getY() + 3, findWidth, 25);
            selectorWidth -= findWidth + 8;
        }
        if (offerParallel && listeningStack())
            parallelEffect.setBounds(inspector.getX() + 8 + selectorWidth - 114, inspector.getY() + 3, 114, 25);
        channelSelect.setBounds(inspector.getX()+8, inspector.getY()+4,
            isGuidedEffectsRack() ? juce::jmin(236, selectorWidth) : selectorWidth, 23);
        if (compactFooter)
        {
            rackChainLCD.setVisible(false);
            rackChainLCD.setBounds({});
            return;
        }
        const auto footer = inspector.reduced(8).withY(inspector.getBottom() - 43).withHeight(36);
        const bool blocked = insertAdd.isVisible() && !insertAdd.isEnabled() && insertBlockReason.isNotEmpty();
        bool safe = mixerView && rackMode == 0 && !source && selected && rackChainOwner == deskChannelId
            && selected->state.confirmed && !selected->state.repairable && !selected->state.offlineExcluded
            && !selected->state.solo && selected->state.statusTone == 0 && !blocked && !legacyClear.isVisible()
            && inspector.contains(footer) && !footer.intersects(rackViewport.getBounds());
        std::vector<RackChainLCD::Step> steps; juce::StringArray names;
        for (const auto& id : rackChainIds)
        {
            const auto* item = card(id);
            if (!item || !item->state.confirmed || item->state.repairable || item->state.offlineExcluded || item->state.statusTone != 0)
            { safe = false; break; }
            const bool sum = item->state.kind == PatchGraph::Kind::mixer && item->state.lane < 0;
            const auto name = item->state.name.isEmpty() ? id : item->state.name;
            steps.push_back({name, item->state.bypass, sum});
            names.add((sum ? "SUM (" + name + ")" : name) + (item->state.bypass ? juce::String::fromUTF8(" [旁通]") : juce::String()));
        }
        const auto path = rackChainIds.empty() ? juce::String::fromUTF8(chooseInput ? "未接输入"
                : offerOutput ? "未接输出" : "自定义接线 · 串联路径未确认")
            : names.joinIntoString(juce::String::fromUTF8(" → "));
        const auto caption = juce::String::fromUTF8(rackChainIds.empty() ? "本架接线"
                : chooseInput ? "本架串联 · 未接输入" : offerOutput ? "本架串联 · 未接输出" : "本架串联")
            + (selectedStrip && selectedStrip->channels == 1 ? " · L" : selectedStrip && selectedStrip->channels == 2 ? " · R" : "");
        rackChainLCD.setBounds(footer);
        rackChainLCD.setPath(safe ? std::move(steps) : std::vector<RackChainLCD::Step>{}, safe ? path : juce::String(), safe ? caption : juce::String());
        rackChainLCD.setVisible(safe);
    }
    void showChannelMenu()
    {
        if (!mixerView || (rackMode != 0 && rackMode != 3) || !channelSelect.isVisible() || !channelSelect.isEnabled()) return;
        struct Target { juce::String id; juce::Component::SafePointer<Card> expected; };
        std::vector<Target> targets; juce::PopupMenu menu;
        const auto append = [&](Card& c, int ordinal)
        {
            targets.push_back({c.state.id,&c});
            const auto label = c.deskFaceName();
            const auto numbered = ordinal > 0 && label == c.state.name;
            menu.addItem(int(targets.size()), (numbered ? juce::String(ordinal).paddedLeft('0',2)
                + juce::String::fromUTF8(" · ") : juce::String()) + label, c.isEnabled(), c.state.id == deskChannelId);
        };
        if (!isGuidedEffectsRack())
            for (const auto& c : cards) if (c->state.kind == PatchGraph::Kind::source) append(*c,0);
        int ordinal = 0;
        for (const auto& c : cards) if (c->state.kind == PatchGraph::Kind::mixer && c->state.lane >= 0) append(*c,++ordinal);
        for (const auto& c : cards) if (c->state.kind == PatchGraph::Kind::sink) append(*c,0);
        if (targets.empty()) return;
        const int createParallel = int(targets.size()) + 1;
        const int searchExisting = createParallel + 1;
        bool parallelOffered = false;
        if (isGuidedEffectsRack() && actions.addParallelChannel && actions.parallelChannelBlockReason)
        {
            const auto reason = actions.parallelChannelBlockReason();
            parallelOffered = reason.isEmpty();
            menu.addSeparator();
            menu.addItem(createParallel, juce::String::fromUTF8("新建并联通道 · ")
                + (parallelOffered ? juce::String::fromUTF8("初始静音") : reason), parallelOffered);
        }
        if (findEffect.isEnabled() && !findEffect.isVisible())
        {
            menu.addSeparator();
            menu.addItem(searchExisting, juce::String::fromUTF8("架内查找…    Ctrl+F"));
        }
        const auto version = wiringRevision; const auto owner = deskChannelId; const int bank = rackMode;
        juce::Component::SafePointer<SignalCabinet> safe(this);
        menu.showMenuAsync(cabinetMenuOptions(&channelSelect),
            [safe,targets,version,owner,bank,createParallel,parallelOffered,searchExisting](int choice)
        {
            if (!safe || !safe->mixerView || !safe->isEnabled() || safe->wiringRevision != version
                || safe->deskChannelId != owner || safe->rackMode != bank || choice <= 0) return;
            if (choice == searchExisting) { safe->showMachineSearch(); return; }
            if (choice == createParallel)
            {
                if (parallelOffered && safe->isGuidedEffectsRack() && safe->actions.addParallelChannel && safe->actions.parallelChannelBlockReason
                    && safe->actions.parallelChannelBlockReason().isEmpty())
                {
                    const auto create = safe->actions.addParallelChannel;
                    create();
                }
                return;
            }
            if (size_t(choice) > targets.size()) return;
            const auto& target = targets[size_t(choice-1)];
            if (!target.expected || safe->card(target.id) != target.expected.getComponent() || !safe->isDeskChannel(target.id)) return;
            safe->select(target.id);
            if (target.expected->getParentComponent() == &safe->workspace)
                revealMixerItem(safe->viewport, target.expected->getBounds(), false);
            safe->layoutDeskApron(); safe->channelSelect.grabKeyboardFocus();
        });
    }
    // One console bank, followed by its selected-channel inspector. SOURCE
    // and MASTER are adjacent when there are no real mixer lanes; the bank
    // scrolls only for actual lanes. Composition never creates an audio node.
    bool showsInsertAddSlot() const
    {
        const auto* selected = card(deskChannelId);
        return showsRackDraftSlot() || guidedInputSelected() || (!machineEditingContext && rackMode == 0
            && !(selected && selected->state.kind == PatchGraph::Kind::source) && (actions.addInsert || guidedRouteNeedsReview()));
    }
    int insertRowsHeight(const DeskProjection::Strip& strip, int rowWidth) const
    {
        int height = 0;
        for (const auto& id : strip.inserts)
        {
            const auto* machine = card(id);
            height += (machine ? machine->rackFaceHeightFor(Card::Face::insert, rowWidth) : 112) + 2;
        }
        return height;
    }
    static constexpr int previewRow = 44, previewPitch = previewRow + 2;
    bool shortMixerPreview() const
    {
        if (!machineEditingContext || !mixerView || mixerWiringVisible || rackMode != 0
            || nodeVisibleContext.isEmpty() || inspector.isEmpty() || nodeVisibleContext.getY() > inspector.getY()) return false;
        const auto* strip = projection.strip(deskChannelId);
        // Drop the duplicate owner heading only if it would cost a full
        // slot. The actual channel and both fixed nameplates stay mounted.
        const int room = nodeVisibleContext.getBottom() - inspector.getY();
        return strip && !strip->inserts.empty() && room >= previewRow && room < 34 + previewPitch + previewRow;
    }
    void layoutMixerRackViewport()
    {
        if (inspector.isEmpty()) return;
        // Keep a second header row only when it carries tabs or a caption.
        const bool guidedPreview = machineEditingContext && !mixerWiringVisible && rackMode == 0;
        const int top = inspector.getY() + ((guidedPreview || usesSingleChannelFace()
            || fitsDirectSignalDisplay(inspector.getWidth())) ? 34 : 61);
        const int footerHeight = hasSimpleMixerPresentation() ? 26 : 51;
        const int normalHeight = juce::jmax(1, inspector.getBottom() - footerHeight - top);
        // The console and its faders keep their natural height. Only the
        // insert list's viewport follows the actual exposed drawer band, so
        // its tail can scroll beside the fixed physical nameplates.
        const int height=machineEditingContext && !nodeVisibleContext.isEmpty()
            ? juce::jlimit(1,normalHeight,nodeVisibleContext.getBottom()-top) : normalHeight;
        rackBayBounds = {inspector.getX()+6, top, juce::jmax(1, inspector.getWidth()-12), height};
        if (shortMixerPreview())
        {
            const int room = nodeVisibleContext.getBottom() - inspector.getY();
            const int rows = room >= previewRow + previewPitch && projection.strip(deskChannelId)->inserts.size() > 1 ? 2 : 1;
            const int full = previewRow + (rows - 1) * previewPitch;
            const int y = inspector.getY() + (room - full) / 2;
            rackBayBounds = rackBayBounds.withY(y).withHeight(full);
        }
        const int width = rackBayBounds.getWidth();
        const auto* strip = projection.strip(deskChannelId);
        int listHeight = rackBayBounds.getHeight();
        if (hasInlineEffectChoices())
        {
            auto area = rackBayBounds.reduced(6, 0);
            if (firstSearchFits()) area.removeFromTop(56);
            const int slots = static_cast<int>(starterKeys.size());
            // The library is a destination, separate from the bank of effects.
            // Even a 340 x 152 bay fits three rows and the entire library key.
            const bool fitsOneColumn = area.getHeight() >= slots * 52 + 36;
            // Keep each choice in the same place as the home tray, even on a wide display.
            const bool likeHome = listeningStack() && area.getHeight() >= 192;
            const int columns = area.getWidth() >= 720 && !likeHome ? 3 : area.getWidth() < 420 && fitsOneColumn ? 1 : 2;
            const int rows = (slots + columns - 1) / columns;
            const bool tight = area.getHeight() < rows * 52 + 36;
            const int gap = tight ? 2 : 6, libraryHeight = tight ? 32 : 36;
            const int rowHeight = juce::jmin(72, (area.getHeight() - libraryHeight) / rows - gap);
            const int available = area.getWidth() - (columns - 1) * gap;
            for (int i = 0; i < slots; ++i)
            {
                const int col = i % columns;
                const int left = col * available / columns;
                const int right = (col + 1) * available / columns;
                const juce::Rectangle<int> bounds(area.getX() + left + col * gap,
                    area.getY() + (i / columns) * (rowHeight + gap), right - left, rowHeight);
                starterKeys[static_cast<size_t>(i)].setBounds(bounds);
            }
            starterFooter = {area.getX(), area.getY() + rows * (rowHeight + gap), area.getWidth(), libraryHeight};
            if (extraChoices && firstSearchFits()) arrangeExtraChoices();
            else insertAdd.setBounds(starterFooter);
            listHeight = 0;
        }
        else if (showsInsertAddSlot())
        {
            const int tail = strip ? insertRowsHeight(*strip, width - 12) : 0;
            const int slotHeight = juce::jmin(40, juce::jmax(1, height-1));
            const int gap = juce::jmin(4, juce::jmax(0, height-slotHeight-1));
            const bool pinned = tail + slotHeight > height;
            listHeight = pinned ? juce::jmax(1, height-slotHeight-gap) : tail;
            // The empty slot and the scrolling rows own separate hit areas.
            // The full backplate still shows through behind both.
            const int addTop = top + (pinned ? height - slotHeight : tail);
            addSlotBounds = {inspector.getX()+6, addTop, juce::jmax(1, width-12), slotHeight};
        }
        else insertAdd.setBounds({});
        // Compute the final viewport once: stable refresh must retain scroll,
        // focus and an existing reorder gesture without transient resizing.
        rackViewport.setBounds(rackBayBounds.withHeight(listHeight));
        if (shortMixerPreview())
        {
            const int y = rackViewport.getViewPositionY();
            if (y % previewPitch) rackViewport.setViewPosition(0, (y + previewPitch / 2) / previewPitch * previewPitch);
        }
    }
    // The index moves its underline on every scroll tick. All its keys
    // share one glass finish. Keep the four possible horizontal subpixel
    // origins at quarter-step Windows scales, without caching text or LEDs.
    struct BankGlass
    {
        struct Pane
        {
            juce::Image image;
            juce::Rectangle<int> bounds;
            juce::Point<float> phase;
            float scale = 0;
            hifi::Skin skin{};
        };
        std::array<Pane,4> panes;
        void paint(juce::Graphics& g, juce::Component& key)
        {
            auto& context = g.getInternalContext();
            const auto box = key.getLocalBounds();
            const auto direct = [&] { hifi::lacquerGlass(g, box.toFloat(), 2); };
            const float scale = context.getPhysicalPixelScaleFactor();
            if (context.isVectorDevice() || !(scale >= 1.f && scale <= 2.f)
                || scale*4 != std::floor(scale*4) || box.isEmpty() || box.getWidth()>102 || box.getHeight()>32)
            { direct(); return; }
            juce::Point<int> origin;
            for (auto* c = &key; c; c = c->getParentComponent())
            {
                if (c->isTransformed()) { direct(); return; }
                if (c->getParentComponent()) origin += c->getPosition();
            }
            const auto pixel = origin.toFloat() * scale;
            const juce::Point<float> phase(pixel.x-std::floor(pixel.x), pixel.y-std::floor(pixel.y));
            auto& pane = panes[size_t(phase.x*4)];
            const auto skin = hifi::currentSkin();
            if (pane.image.isNull() || pane.bounds != box || pane.phase != phase || pane.scale != scale || pane.skin != skin)
            {
                const auto extent = box.getBottomRight().toFloat()*scale + phase;
                juce::Image glass(juce::Image::ARGB, int(std::ceil(extent.x)), int(std::ceil(extent.y)),
                    true, juce::SoftwareImageType{});
                if (!glass.isValid()) { direct(); return; }
                {
                    juce::Graphics ink(glass);
                    ink.addTransform(juce::AffineTransform::scale(scale).translated(phase));
                    hifi::lacquerGlass(ink, box.toFloat(), 2);
                }
                pane = {std::move(glass), box, phase, scale, skin};
            }
            juce::Graphics::ScopedSaveState saved(g);
            g.setOpacity(1.f);
            g.drawImageTransformed(pane.image, juce::AffineTransform::scale(1.f/scale)
                .translated(-phase.x/scale,-phase.y/scale));
        }
    } bankGlass;
    // Only a scrolling bank needs a channel index. Each cell follows the
    // real strip order, including reorders, not the audio lane number.
    struct BankKey final : juce::TextButton
    {
        BankKey(SignalCabinet& c, int position) : panel(c), number(position) {}
        SignalCabinet& panel;
        const juce::String number;
        juce::Component::SafePointer<Card> strip, pressedStrip;
        juce::Rectangle<int> pressedBounds;
        int startX = 0, stripWidth = 0, bankWidth = 0;
        bool browsing = false;
        bool canBrowse() const
        {
            return isShowing() && isEnabled() && strip && panel.mixerView && !panel.mixerWiringVisible
                && !panel.machineEditingContext && !panel.moving && !panel.insertDrag.active
                && !panel.cameraPanning && !juce::Component::getCurrentlyModalComponent();
        }
        void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
        {
            if (canBrowse() && !e.mods.isAnyMouseButtonDown() && !pressedStrip)
                panel.wheelCameraAt(e.getEventRelativeTo(&panel.viewport).position, wheel);
        }
        void mouseDown(const juce::MouseEvent& e) override
        {
            browsing = false;
            pressedStrip = nullptr;
            if (e.mods.isLeftButtonDown() && !e.mods.isPopupMenu() && canBrowse())
            {
                panel.viewport.stopWheelMotion();
                startX = panel.viewport.getViewPositionX();
                stripWidth = panel.deskStripWidth;
                bankWidth = panel.viewport.getWidth();
                pressedBounds = getBounds();
                pressedStrip = strip.getComponent();
            }
            juce::TextButton::mouseDown(e);
        }
        void trackBank(const juce::MouseEvent& e)
        {
            if (!pressedStrip || pressedStrip.getComponent() != strip.getComponent() || !canBrowse()
                || pressedBounds != getBounds() || panel.deskStripWidth != stripWidth || panel.viewport.getWidth() != bankWidth)
            {
                pressedStrip = nullptr;
                return;
            }
            const int dx = e.getDistanceFromDragStartX();
            if (!browsing && std::abs(dx) < 4) return;
            if (!browsing) setMouseCursor(juce::MouseCursor::DraggingHandCursor);
            browsing = true;
            // The lit window moves with the hand. One key pitch spans one
            // strip, including the gap between adjacent buttons.
            auto& bank = panel.viewport;
            auto* contents = bank.getViewedComponent();
            if (!contents) return;
            const int limit = juce::jmax(0, contents->getWidth() - bank.getViewWidth());
            int x = juce::jlimit(0, limit, startX + juce::roundToInt(double(dx) * stripWidth / (getWidth() + 2)));
            // Help the last sliver of a strip into view. Only ease towards
            // the far edge, so pulling away from a stop responds immediately.
            const int remaining = dx > 0 ? limit - x : x;
            const int reach = dx > 0 ? limit - startX : startX;
            const int snap = juce::jmin(10, stripWidth / 10, reach / 4);
            if (snap > 0 && remaining < 3 * snap)
            {
                // Hermite curve joins the stop at zero slope and the
                // ordinary drag at unit slope, without any animation timer.
                const double t = juce::jmax(0.0, (remaining - snap) / (2.0 * snap));
                const int offset = juce::roundToInt(snap * t * t * (7.0 - 4.0 * t));
                x = dx > 0 ? limit - offset : offset;
            }
            bank.setViewPosition(x, 0);
        }
        void mouseDrag(const juce::MouseEvent& e) override
        {
            trackBank(e);
            juce::TextButton::mouseDrag(e);
        }
        void mouseUp(const juce::MouseEvent& e) override
        {
            trackBank(e);
            const bool click = pressedStrip && !browsing && getLocalBounds().contains(e.getPosition());
            pressedStrip = nullptr;
            browsing = false;
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
            // A drag ending on the original key must not also open its rack.
            if (!click) setState(juce::Button::buttonNormal);
            juce::TextButton::mouseUp(e);
        }
        bool inView = false;
        hifi::MeterLadderCells cells;
        bool muted = false, auditioning = false, factoryName = false;
        juce::String shortNumber;
        juce::Rectangle<int> well() const { return {6, 3, 5, 20}; }
        void refreshSignal()
        {
            if (!strip) return;
            const auto& s = strip->state;
            const bool mute = s.confirmed && s.muteAvailable && s.mute;
            const bool listening = s.confirmed && s.audition;
            const auto next = hifi::meterLadderCells(well(), s.peak, !mute && s.confirmed && s.meterAvailable);
            if (muted == mute && auditioning == listening && cells == next) return;
            const bool layoutChanged = muted != mute || auditioning != listening || cells.available != next.available;
            cells = next;
            if (layoutChanged)
            {
                muted = mute;
                auditioning = listening;
                const auto signal = juce::String::fromUTF8(muted ? "通道已静音" : cells.available ? "通道电平" : "暂无通道电平");
                setDescription(auditioning ? juce::String::fromUTF8("独听中 · ") + signal : signal);
                repaint();
            }
            else repaint(well());
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto box = getLocalBounds();
            const bool selected = getToggleState();
            panel.bankGlass.paint(g, *this);
            if (selected || over || down || hasKeyboardFocus(false))
            {
                // Reserve copper for the owner. Keyboard focus or a fading
                // button press can still be on the previously visited lane.
                const auto tint = selected ? hifi::copper : juce::Colour(0xffbfcad0);
                g.setColour(tint.withAlpha(selected ? .23f : down ? .16f : .07f));
                g.fillRoundedRectangle(box.toFloat().reduced(1), 2);
                g.setColour(tint.withAlpha(selected || hasKeyboardFocus(false) ? .84f : .45f));
                g.drawRoundedRectangle(box.toFloat().reduced(1), 2, 1);
            }
            if (muted)
            {
                const auto red = juce::Colour(0xfff19a7e);
                juce::Path speaker;
                speaker.startNewSubPath(4.f, 11.f); speaker.lineTo(7.f, 11.f);
                speaker.lineTo(11.f, 7.f); speaker.lineTo(11.f, 20.f);
                speaker.lineTo(7.f, 16.f); speaker.lineTo(4.f, 16.f); speaker.closeSubPath();
                g.setColour(red); g.fillPath(speaker);
                g.drawLine(13.f, 11.f, 18.f, 16.f, 1.5f);
                g.drawLine(18.f, 11.f, 13.f, 16.f, 1.5f);
            }
            else if (strip && cells.available && g.clipRegionIntersects(well()))
                hifi::meterLadder(g, well(), strip->state.peak, true);
            auto label = box.reduced(4, 2).translated(0, -1).withTrimmedLeft(muted ? 16 : cells.available ? 10 : 0);
            // The listening channel can be off screen while another rack owns the copper outline.
            if (auditioning)
            {
                const auto phones = label.removeFromRight(getWidth() < 68 ? 15 : 22);
                if (g.clipRegionIntersects(phones))
                {
                    juce::Graphics::ScopedSaveState save(g);
                    g.addTransform(juce::AffineTransform::scale(float(phones.getWidth()) / 22.f)
                        .translated(float(phones.getX()), float(phones.getCentreY()) - .5f * phones.getWidth()));
                    paintMachineSymbol(g, {0, 0, 22, 22}, MachineSymbol::phones, true, true);
                }
            }
            if (g.clipRegionIntersects(label))
            {
                const bool narrow = (auditioning && label.getWidth() < 26) || (factoryName && label.getWidth() < 39);
                hifi::screenText(g, narrow ? shortNumber : getButtonText(), label, 12.f,
                    selected ? hifi::copper : (over || inView) ? hifi::ink : hifi::muted,
                    juce::Justification::centred, 1);
            }
        }
    };
    juce::OwnedArray<BankKey> bankKeys;
    void refreshBankSignal(Card& strip)
    {
        // A clipped strip still drives its key. No graph scan or extra timer.
        if (bankKeys.isEmpty() || !mixerView || mixerWiringVisible || layingOut) return;
        auto* key = bankKeys[strip.getX() / deskStripWidth];
        if (key && key->isVisible() && key->strip.getComponent() == &strip) key->refreshSignal();
    }
    // The light-grey range is the actual scroll position, including
    // partial strips. Only the copper marker eases to the selected owner.
    // Keep movement within this thin non-interactive part of the header.
    struct BankRail final : juce::Component
    {
        BankRail()
        {
            setComponentID("cabinet-bank-window");
            setInterceptsMouseClicks(false, false);
            setAccessible(false);
        }
        juce::Range<float> exposed;
        int owner = -1, count = 0;
        bool snap = true, reduced = false;
        void update(juce::Range<float> now, int next, int slots, bool noMotion)
        {
            if (now == exposed && owner == next && count == slots && reduced == noMotion) return;
            snap |= slots != count || owner < 0;
            exposed = now; owner = next; count = slots; reduced = noMotion;
            repaint();
        }
        void visibilityChanged() override { snap = true; }
        void resized() override { snap = true; }
        void paint(juce::Graphics& g) override
        {
            if (count <= 0) return;
            const float width = float(getWidth());
            g.setColour(juce::Colours::black.withAlpha(.74f));
            g.fillRoundedRectangle(0.f, 1.f, width, 3.f, 1.5f);
            g.setColour(hifi::ink.withAlpha(.63f));
            g.fillRoundedRectangle(exposed.getStart(), 1.5f, exposed.getLength(), 2.f, 1.f);

            const float target = float(owner);
            hifi::ControlMotion::Pose cue{0.f,0.f,target};
            if (auto* theme = dynamic_cast<hifi::LookAndFeel*>(&getLookAndFeel()))
                cue = theme->motion.read(*this, false, false, target, snap || reduced);
            snap = false;
            if (owner < 0) return;
            const auto centre = [this, width](float position) { return width * (position + .5f) / float(count); };
            const float head = centre(cue.position), tail = centre(cue.trailing);
            const float extension = juce::jlimit(-22.f,22.f,tail - head);
            const auto beam = juce::Rectangle<float>(head + juce::jmin(0.f,extension) - 9.f, 1.f,
                                                      18.f + std::abs(extension), 3.f);
            g.setColour(hifi::copper.withAlpha(.32f));
            g.fillRoundedRectangle(beam.expanded(3.f,1.f), 2.f);
            g.setColour(hifi::copper);
            g.fillRoundedRectangle(beam, 1.5f);
        }
    } bankRail;
    void updateBankWindow()
    {
        if (!bankRail.isVisible()) return;
        const auto visible = viewport.getViewArea();
        int selected = -1, slots = 0;
        for (auto* key : bankKeys)
        {
            if (!key->isVisible() || !key->strip) continue;
            const bool inView = visible.intersects(key->strip->getBounds());
            if (key->inView != inView)
            {
                key->inView = inView;
                key->repaint();
            }
            if (key->getToggleState()) selected = slots;
            ++slots;
        }
        if (slots <= 0 || deskStripWidth <= 0) return;
        const auto x = [&](int p)
        {
            const int span = slots * deskStripWidth;
            return float(juce::jlimit(0, span, p)) * float(bankRail.getWidth()) / float(span);
        };
        bankRail.update({x(visible.getX()), x(visible.getRight())}, selected, slots, reduceCameraMotion);
    }
    void layoutBankKeys(int contentWidth)
    {
        const int count = contentWidth / deskStripWidth;
        const int left = 120, space = getWidth() - left - 158;
        const int width = count ? juce::jmin(102, space / count) : 0;
        int used = 0;
        if (!mixerWiringVisible && !machineEditingContext && width >= 46 && contentWidth > viewport.getWidth())
            for (auto& c : cards)
            {
                if (c->state.kind != PatchGraph::Kind::mixer || c->state.lane < 0) continue;
                if (used == bankKeys.size())
                {
                    auto* key = bankKeys.add(new BankKey(*this, used + 1));
                    key->setComponentID("cabinet-bank-" + key->number);
                    key->setMouseCursor(juce::MouseCursor::PointingHandCursor);
                    key->setWantsKeyboardFocus(true);
                    key->onClick = [this, key]
                    {
                        auto* target = key->strip.getComponent();
                        if (!key->isShowing() || !key->isEnabled() || !target || !target->isEnabled()
                            || !mixerView || mixerWiringVisible || machineEditingContext || moving || insertDrag.active
                            || target->getParentComponent() != &workspace || card(target->state.id) != target) return;
                        const auto id = target->state.id;
                        revealDeskEndpoint(id);
                    };
                    addChildComponent(key);
                }
                auto& key = *bankKeys[used];
                key.strip = c.get();
                key.refreshSignal();
            const auto name = c->deskFaceName();
            key.shortNumber = juce::String(c->state.lane + 1);
            key.factoryName = name != c->state.name;
            key.setButtonText(name);
            const auto index = juce::String::fromUTF8("定位通道 ") + key.shortNumber;
            const auto title = key.factoryName ? index : index + " · " + name;
            key.setTitle(title);
                key.setTooltip(title + juce::String::fromUTF8(" · 拖动或滚轮浏览其他通道"));
                key.setToggleState(deskChannelId == c->state.id, juce::dontSendNotification);
                key.setBounds(left + used * width, 8, width - 2, 29);
                key.setVisible(true);
                ++used;
            }
        for (int i = used; i < bankKeys.size(); ++i) bankKeys[i]->setVisible(false);
        bankRail.setVisible(used > 0);
        if (used)
        {
            bankRail.setBounds(left, 37, used * width - 2, 5);
            updateBankWindow();
        }
    }
    void composeDesk()
    {
        int strips = 0;
        for (const auto& c : cards) strips += int(c->state.kind == PatchGraph::Kind::mixer && c->state.lane >= 0);
        const int available = juce::jmax(1, getWidth() - 16);
        const int preferredDock = juce::jmin(juce::jlimit(280, 360, getWidth() / 3), juce::jmax(1, available - 2 * mixerStripWidth - 16));
        // Yield only preferred rack width when that is enough to show every
        // real channel. Keep full-size controls and the existing readable rack
        // minimum; genuinely crowded banks still scroll as before.
        const int fitDock = available - (strips + 2) * mixerStripWidth - 12;
        const int baseDock = fitDock >= juce::jmin(280, preferredDock) ? juce::jmin(preferredDock, fitDock) : preferredDock;
        // Spend only width the original bank left unused. Crowded desks keep
        // their original 104px strips and horizontal access to the same lanes.
        const int count = strips + 2;
        // On a daily mixer, keep a usable stereo insert bay before spending
        // spare width on the faders. Its footprint must not change when an
        // effect is inserted, when the search is cleared or as selection moves.
        constexpr int searchDock = 340 + 12;
        const bool daily = workspaceNavigationExternal && listeningStackRequested && !stackTools
            && actions.addChannelStarter && !mixerWiringVisible && strips > 0;
        const int reserve = daily && fitDock >= searchDock
            ? juce::jmax(baseDock, juce::jmin(380, fitDock)) : baseDock;
        const int spare = juce::jmax(0, available - (count * mixerStripWidth + reserve + 12));
        // Reserve the wider strips for a real mixer bank. With just INPUT
        // and OUTPUT, the effect slots are the main working surface.
        const int extra = strips == 0 ? 0
            : juce::jmin(160 - mixerStripWidth, spare / count);
        deskStripWidth = mixerStripWidth + extra;
        // Land on whole strips at either end. Use the remainder for the
        // insert rack and retain free pixel scrolling between those stops.
        const int maximumBank = juce::jmax(0, available - 2 * deskStripWidth - juce::jmin(280, baseDock) - 12);
        const int bank = juce::jmin(strips * deskStripWidth, maximumBank < deskStripWidth
            ? maximumBank : maximumBank / deskStripWidth * deskStripWidth);
        const int dock = juce::jmax(1, available - 2 * deskStripWidth - bank - 12);
        const int width = available;
        bankFits = strips > 0 && bank == strips * deskStripWidth;
        const int deskTop = insideDesk() ? 4 : 46;
        const int availableHeight = juce::jmax(1, getHeight() - deskTop - 6
            - (mixerWiringVisible ? mixerApronAllowance + wiringFooterHeight() : 0));
        // In the normal cabinet the fixed end strips and the slot bay
        // share one continuous chassis. Only an editor preview or the
        // cable apron needs the old natural height and its reserved band.
        int preferredHeight = isGuidedDesk() ? availableHeight : 560;
        if (availableHeight > preferredHeight && !mixerWiringVisible && showsDirectSignalPath())
        {
            const int rowWidth = juce::jmax(1, dock - 12) - 12;
            const int header = usesSingleChannelFace() || fitsDirectSignalDisplay(dock) ? 34 : 61;
            const int addSlot = showsInsertAddSlot() ? 40 : 0;
            preferredHeight = juce::jmax(preferredHeight,
                header + insertRowsHeight(projection.output, rowWidth) + addSlot + 26);
        }
        const int height = juce::jmin(preferredHeight, availableHeight);
        const int top = deskTop + (hasSimpleMixerPresentation() ? 0 : (availableHeight - height) / 2);
        deskBounds = {8, top, width, height};
        inputBounds = {deskBounds.getX(), deskBounds.getY(), deskStripWidth, deskBounds.getHeight()};
        outputBounds = {deskBounds.getRight() - deskStripWidth, deskBounds.getY(), deskStripWidth, deskBounds.getHeight()};
        inspector = {outputBounds.getX() - dock, deskBounds.getY(), dock, deskBounds.getHeight()};
        const int bankWidth = juce::jmin(strips * deskStripWidth, juce::jmax(0, inspector.getX() - inputBounds.getRight() - 12));
        viewport.setBounds(inputBounds.getRight(), deskBounds.getY(), bankWidth, deskBounds.getHeight());
        patchViewport.setBounds(deskBounds.getX(), deskBounds.getBottom() + 6, deskBounds.getWidth(), 58);
        if (mixerWiringVisible)
        {
            // The embedded toolbar already reserves its right end after patchTab.
            // Keep the controls below the jacks if the header could scroll away.
            auto controls = wiringToolsInHeader ? juce::Rectangle<int>(getWidth()-233,8,221,29)
                : mixerWiringBounds().withTop(patchViewport.getBottom()).reduced(4, 3);
            viewTools.setBounds(controls.removeFromRight(112));
            controls.removeFromRight(8);
            hiddenRoutes.setBounds(controls.removeFromRight(101));
        }
        fxTab.setBounds(inspector.getX() + 8, inspector.getY() + 29, 96, 25);
        sendTab.setBounds(inspector.getX() + 108, inspector.getY() + 29, 64, 25);
        layoutMixerRackViewport();
        sendAdd.setBounds(inspector.getRight() - 88, inspector.getY() + 29, 80, 25);
    }
    std::vector<juce::String> visibleApronRack(int limit) const
    {
        std::vector<juce::String> visible;
        const auto view = rackViewport.getViewArea();
        for (const auto& id : rackIds)
            if (const auto* c = card(id); c && c->getParentComponent() == &rackBoard && c->isVisible() && c->getBounds().intersects(view))
            {
                if (int(visible.size()) < limit) visible.push_back(id);
                else if (id == selectedId) { visible.back() = id; break; }
            }
        return visible;
    }
    void layoutDeskApron(bool rackScrolled = false)
    {
        if (!mixerView || apronLayingOut || patchViewport.getWidth() <= 0) return;
        // Fixed serial inlets do not move with the list. In other banks only
        // a change to the represented rows can change the apron geometry.
        if (rackScrolled && !apronFollowsRack) return;
        const int limit = juce::jmax(1, int(float(inspector.getWidth()) / 76.f));
        auto visibleRack = rackScrolled ? visibleApronRack(limit) : std::vector<juce::String>{};
        if (rackScrolled && visibleRack == apronRackIds) return;
        juce::ScopedValueSetter<bool> guard(apronLayingOut, true);
        const float origin = float(patchViewport.getX()), height = float(patchViewport.getHeight());
        const auto zone = [&](juce::Rectangle<int> box) { return juce::Rectangle<float>(float(box.getX())-origin,0,float(box.getWidth()),height); };
        const auto inputZone = zone(inputBounds), outputZone = zone(outputBounds), bankZone = zone(viewport.getBounds()), rackZone = zone(inspector);
        // Projection ownership alone does not prove main-port routing: a
        // sidechain-only head can otherwise resemble an ordinary insert chain.
        const auto safeFold = [&](const DeskProjection::Strip* strip)
        {
            if (!strip || strip->complex) return false;
            for (const auto& id : strip->inserts)
            {
                bool incoming = false;
                for (const auto& edge : leads) if (edge.destination == id)
                { incoming = true; if (edge.inputPort != 0) return false; }
                if (!incoming) return false;
            }
            for (const auto& edge : leads)
                if (edge.destination == strip->id && edge.inputPort != 0) return false;
            return true;
        };
        const auto inletFor = [&](const DeskProjection::Strip* strip) -> juce::String
        {
            if (!strip) return {};
            if (strip->inputEndpoint.isNotEmpty()) return strip->inputEndpoint;
            return safeFold(strip) && !strip->inserts.empty() ? strip->inserts.front() : juce::String();
        };
        std::vector<DeskApronLayout::Plate> plates;
        for (const auto& c : cards)
        {
            if (c->state.kind == PatchGraph::Kind::source) plates.push_back({c->state.id,inputZone,inputZone});
            else if (c->state.kind == PatchGraph::Kind::sink)
            {
                const auto inlet = inletFor(projection.strip(c->state.id));
                if (inlet.isNotEmpty())
                    plates.push_back({inlet,outputZone,outputZone,true,true,
                        safeFold(projection.strip(c->state.id)) && !projection.output.inserts.empty() ? "OUTPUT FX IN" : "OUTPUT IN"});
                else plates.push_back({c->state.id,outputZone,outputZone});
            }
            else if (c->state.kind == PatchGraph::Kind::mixer && c->state.lane >= 0)
            {
                const juce::Rectangle<float> bounds{bankZone.getX()+float(c->getX()-viewport.getViewPositionX()),0,float(c->getWidth()),height};
                const auto* strip = projection.strip(c->state.id);
                const auto inlet = inletFor(strip);
                if (inlet.isNotEmpty())
                {
                    plates.push_back({inlet,bounds,bounds.withWidth(68.f).getIntersection(bankZone),false});
                    plates.push_back({c->state.id,bounds,bounds.withTrimmedLeft(68.f).getIntersection(bankZone),false});
                }
                else plates.push_back({c->state.id,bounds,bankZone,true,false,c->deskFaceName()});
            }
        }
        if (!rackScrolled)
        {
            apronFollowsRack = rackMode != 0 || !safeFold(projection.strip(deskChannelId));
            if (apronFollowsRack) visibleRack = visibleApronRack(limit);
        }
        if (!visibleRack.empty())
        {
            const float width = rackZone.getWidth()/float(visibleRack.size());
            for (size_t i = 0; i < visibleRack.size(); ++i) plates.push_back({visibleRack[i],{rackZone.getX()+float(i)*width,0,width,height},rackZone});
        }
        auto nextApron = DeskApronLayout::derive(model,leads,plates,rackZone);
        const bool artworkChanged = nextApron.plates != apron.plates || nextApron.legends != apron.legends;
        apron = std::move(nextApron);
        apronRackIds = std::move(visibleRack);
        patchBoard.setSize(patchViewport.getWidth(),patchViewport.getHeight()); deskPatchPanel.setBounds(patchBoard.getLocalBounds());
        if (deskPatchPanel.connections() != leads) deskPatchPanel.configure(apron.sockets,leads);
        else if (deskPatchPanel.ports() != apron.sockets) deskPatchPanel.updateGeometry(apron.sockets);
        deskPatchPanel.setCaptionBounds(patchBoard.getLocalBounds());
        for (const auto& item : apron.disclosures)
        {
            auto& b = portDisclosures[item.id];
            if (!b)
            {
                b = std::make_unique<juce::TextButton>(); patchBoard.addAndMakeVisible(*b);
                b->setComponentID("cabinet-ports-"+item.id);
                juce::Component::SafePointer<SignalCabinet> safe(this); const auto id = item.id;
                b->onClick = [safe,id] { if (safe) safe->revealNode(id); };
            }
            b->setButtonText("+"+juce::String(item.ports));
            const auto* machine = card(item.id);
            const auto label = (machine ? machine->deskFaceName() + " · " : juce::String())
                + juce::String(item.ports) + juce::String::fromUTF8(" 个未显示的输入插孔");
            b->setTitle(label);
            b->setTooltip(label + juce::String::fromUTF8("，点击在高级接线中查看。"));
            b->setBounds(item.bounds); b->setVisible(true);
        }
        // Keep still-present controls visible: hiding them during every
        // geometry update drops keyboard focus and emits false accessibility
        // transitions even when the same physical input remains on screen.
        for (auto& entry : portDisclosures)
            if (std::none_of(apron.disclosures.begin(), apron.disclosures.end(),
                [&](const auto& item) { return item.id == entry.first; })) entry.second->setVisible(false);
        for (auto it = portDisclosures.begin(); it != portDisclosures.end();) if (!card(it->first)) it = portDisclosures.erase(it); else ++it;
        // Preserve the original panel-then-disclosures top suffix, without
        // repeatedly raising each sibling past the others during every move.
        const int overlayStart=patchBoard.getNumChildComponents()-1-int(apron.disclosures.size());
        bool restack=patchBoard.getChildComponent(overlayStart)!=&deskPatchPanel;
        for(size_t i=0;!restack && i<apron.disclosures.size();++i)
            restack=patchBoard.getChildComponent(overlayStart+1+int(i))!=portDisclosures.at(apron.disclosures[i].id).get();
        if(restack)
        {
            deskPatchPanel.toFront(false);
            for(const auto& item:apron.disclosures)portDisclosures.at(item.id)->toFront(false);
        }
        hiddenRoutes.setButtonText(juce::String::fromUTF8(wiringToolsInHeader ? "接线列表 ▾" : "接线"));
        hiddenRoutes.setTooltip(juce::String::fromUTF8("查看通道内和画面外的接线。选择一根线可定位。"));
        hiddenRoutes.setVisible(mixerWiringVisible && !apron.hiddenRoutes.empty());
        hiddenRoutes.toFront(false);
        if (artworkChanged) patchBoard.repaint();
    }
    enum class NodeFraming { keepZoom, nearest, nearestImmediate, centre };
    bool revealNode(const juce::String& id, NodeFraming framing = NodeFraming::keepZoom)
    {
        if (!card(id)) return false;
        setMixerView(false);
        const auto previousOrigin = nodeCameraPan;
        if (framing == NodeFraming::keepZoom) stopNodeCamera();
        select(id);
        if (auto* c = card(id))
        {
            if (isTerminal(c->state)) { stopNodeCamera(); return true; }
            if (framing != NodeFraming::keepZoom)
            {
                nodeOverview = firstViewEligible = firstViewPending = false;
                const auto centre = cameraCentre();
                const float width = juce::jmax(1.f, viewport.getWidth() - 16.f), height = juce::jmax(1.f, viewport.getHeight() - 16.f);
                const auto fits = [&](float scale)
                { const auto ink = nodeMachineInkBounds(*c, scale); return ink.getWidth() <= width && ink.getHeight() <= height; };
                // Locate from a tiny overview at working size. New machines
                // still favour the smallest shift that exposes their plugs.
                float scale = framing == NodeFraming::centre ? 1.f : juce::jlimit(.01f, 2.f, juce::jmax(nodeScale, .75f));
                if (!fits(scale))
                {
                    float low = .01f, high = scale;
                    for (int step = 0; step < 16; ++step)
                    { const auto middle = (low + high) * .5f; if (fits(middle)) low = middle; else high = middle; }
                    scale = low;
                }
                const auto box = nodeMachineInkBounds(*c, scale).expanded(8.f);
                if (framing == NodeFraming::centre)
                {
                    requestNodeCamera(scale, box.getCentre() / scale, centre, true);
                    return true;
                }
                auto origin = scale == nodeScale ? previousOrigin : ((previousOrigin + centre) / nodeScale) * scale - centre;
                if (framing == NodeFraming::nearestImmediate)
                {
                    const auto oldView = nodeVisibleWorldBounds();
                    const bool lost = std::none_of(cards.begin(), cards.end(), [&](const auto& other)
                    {
                        return !isTerminal(other->state) && oldView.intersects(other->getBounds().toFloat());
                    });
                    if (lost)
                    {
                        // No existing machine is in sight to anchor the return.
                        // Show the actual upstream connection when both fit.
                        auto group = box;
                        for (const auto& wire : leads)
                        {
                            if (wire.destination != id || wire.inputPort != 0) continue;
                            if (const auto* upstream = card(wire.source); upstream && !isTerminal(upstream->state))
                            {
                                const auto pair = box.getUnion(nodeMachineInkBounds(*upstream, scale).expanded(8.f));
                                if (pair.getWidth() <= viewport.getWidth() && pair.getHeight() <= viewport.getHeight())
                                    group = pair;
                            }
                            break;
                        }
                        origin = group.getCentre() - centre;
                        const auto extra = juce::jmax(0.f, viewport.getHeight() - group.getHeight());
                        origin.y += juce::jmin(36.f, extra * .15f);
                    }
                }
                const auto offset = [](float start, float end, float viewStart, float viewSize)
                {
                    if (start < viewStart) return start;
                    if (end > viewStart + viewSize) return end - viewSize;
                    return viewStart;
                };
                origin = {offset(box.getX(), box.getRight(), origin.x, float(viewport.getWidth())),
                    offset(box.getY(), box.getBottom(), origin.y, float(viewport.getHeight()))};
                const bool animate = framing != NodeFraming::nearestImmediate;
                if (animate && isTimerRunning() && std::abs(scale - cameraTargetScale) < .00001f
                    && origin.getDistanceFrom(cameraWorldAnchor * cameraTargetScale - cameraScreenTo) < .5f) return true;
                if (scale == nodeScale && origin == previousOrigin) { stopNodeCamera(); return true; }
                requestNodeCamera(scale, (origin + centre) / scale, centre, animate);
                return true;
            }
            const auto box = nodeMachineInkBounds(*c, nodeScale).expanded(8.f);
            // Locate retains the requested zoom while exposing physical plugs.
            presentNodeCamera(nodeScale, box.getPosition());
        }
        return true;
    }
    static void revealMixerItem(juce::Viewport& view, juce::Rectangle<int> item, bool vertical)
    {
        const auto visible = view.getViewArea();
        const int first = vertical ? item.getY() : item.getX();
        const int last = vertical ? item.getBottom() : item.getRight();
        const int start = vertical ? visible.getY() : visible.getX();
        const int length = vertical ? visible.getHeight() : visible.getWidth();
        if (length <= 0 || (first >= start && last <= start + length)) return;
        const int next = first < start || last - first > length ? first : last - length;
        auto position = view.getViewPosition();
        view.setViewPosition(vertical ? position.withY(next) : position.withX(next));
    }
    // A view switch can pass selectedId itself. Keep the destination stable
    // while updating deskChannelId and exchanging the previous selection.
    bool revealDeskEndpoint(const juce::String id, bool nearest = false)
    {
        viewport.stopWheelMotion();
        auto* c = card(id); if (!c) return false;
        if (!mixerView) return revealNode(id, nearest ? NodeFraming::nearest : NodeFraming::keepZoom);
        if (const auto owner = inputOwner(id); owner.isNotEmpty()) return revealDeskEndpoint(owner,nearest);
        if (c->state.kind == PatchGraph::Kind::source || c->state.kind == PatchGraph::Kind::sink) { select(id); return true; }
        if (c->state.kind == PatchGraph::Kind::mixer && c->state.lane >= 0)
        {
            select(id);
            revealMixerItem(viewport, c->getBounds(), false);
            layoutDeskApron();
            return true;
        }
        bool found = false;
        const auto in = [&](const auto& ids) { return std::find(ids.begin(),ids.end(),id) != ids.end(); };
        for (const auto& strip : projection.strips) if (in(strip.inserts)) { deskChannelId = strip.id; rackMode = 0; found = true; break; }
        if (!found && in(projection.output.inserts)) { deskChannelId = projection.output.id; rackMode = 0; found = true; }
        for (const auto& send : projection.sends) if (!found && send.id == id) { deskChannelId = send.source; rackMode = 3; found = true; }
        if (!found && in(projection.external)) { rackMode = 1; found = true; }
        if (!found && in(projection.waiting)) { rackMode = 2; found = true; }
        if (!found) return revealNode(id, nearest ? NodeFraming::nearest : NodeFraming::keepZoom);
        const bool sameInsertBank = machineEditingContext && editingMachineId == id
            && rackMode == 0 && laidOutRackMode == 0 && laidOutRackOwner == deskChannelId
            && !layingOut && !moving && !insertDrag.active && deskBounds.getHeight() > 0
            && c->face == Card::Face::insert && c->isVisible() && c->getParentComponent() == &rackBoard
            && sendNavigationId.isEmpty() && sendNavigationSource.isEmpty()
            && sendNavigationDestination.isEmpty() && !sendReturn.isVisible();
        const auto previous = std::exchange(selectedId, id);
        if (!sameInsertBank) layoutMixer();
        else if (previous != id)
        {
            // Keep every other mounted strip and its raster intact. We still
            // reveal the accepted slot below, including offscreen insert rows.
            if (auto* old = card(previous)) old->repaint();
            c->repaint();
        }
        if (rackMode == 0 || rackMode == 3) if (const auto* owner = card(deskChannelId); owner && owner->state.lane >= 0)
            revealMixerItem(viewport, owner->getBounds(), false);
        if (c->getParentComponent() == &rackBoard)
            revealMixerItem(rackViewport, c->getBounds(), true);
        layoutDeskApron(); refreshSelection(); return true;
    }
    bool revealSocket(const juce::String& id, bool output, int channel, int port)
    {
        if (!revealDeskEndpoint(id)) return false;
        if (mixerView)
        {
            bool visible = false;
            for (const auto& socket : deskPatchPanel.ports()) if (socket.machine == id && socket.output == output && socket.channel == channel && socket.port == port) visible = socket.visible;
            if (!visible) return revealNode(id);
        }
        return true;
    }
    void showHiddenRoutes()
    {
        struct Target
        {
            MonoPatchPanel::Cable edge;
            juce::Component::SafePointer<Card> from, to;
        };
        std::vector<Target> targets; juce::PopupMenu menu;
        const auto name = [&](const juce::String& id)
        {
            const auto* c = card(id); auto title = c ? c->deskFaceName() : id;
            return title;
        };
        const auto qualifiedName = [&](const juce::String& id)
        {
            const auto in = [&](const DeskProjection::Strip& strip) -> juce::String
            {
                if (strip.inputEndpoint == id) return name(strip.id)+juce::String::fromUTF8(" / 输入");
                const auto found = std::find(strip.inserts.begin(),strip.inserts.end(),id);
                return found == strip.inserts.end() ? juce::String()
                    : name(strip.id)+" / "+juce::String(int(found-strip.inserts.begin())+1)+". "+name(id);
            };
            if (const auto title = in(projection.output); title.isNotEmpty()) return title;
            for (const auto& strip : projection.strips) if (const auto title = in(strip); title.isNotEmpty()) return title;
            return name(id);
        };
        for (const bool internal : {false,true})
        {
            bool heading = false;
            for (const auto index : apron.hiddenRoutes)
            {
                if (index >= leads.size()) continue; const auto& edge = leads[index];
                if (projection.internalRouteOwner(edge).isNotEmpty() != internal) continue;
                // Apron projection already represents a stereo pair by its left lead.
                const bool stereo = edge.sourceChannel == 0 && edge.destinationChannel == 0
                    && std::any_of(leads.begin(), leads.end(), [&](const auto& other)
                    {
                        return other.source == edge.source && other.destination == edge.destination && other.inputPort == edge.inputPort
                            && other.sourceChannel == 1 && other.destinationChannel == 1;
                    });
                if (!heading)
                {
                    menu.addSectionHeader(juce::String::fromUTF8(internal ? "通道内接线 · 在节点中查看" : "画面外接线 · 定位机器"));
                    heading = true;
                }
                const auto* destination = card(edge.destination);
                auto route = qualifiedName(edge.source)+juce::String::fromUTF8(" → ")+qualifiedName(edge.destination)
                    +" / "+(destination && destination->state.kind == PatchGraph::Kind::processor && edge.inputPort > 0
                        ? juce::String("SC") : "IN"+juce::String(edge.inputPort+1));
                if (stereo) route += juce::String::fromUTF8(" · 立体声");
                else route += juce::String::fromUTF8(" · ")+juce::String(edge.sourceChannel ? "R" : "L")
                    +juce::String::fromUTF8("→")+juce::String(edge.destinationChannel ? "R" : "L");
                targets.push_back({edge,card(edge.source),card(edge.destination)});
                menu.addItem(int(targets.size()),route);
            }
        }
        juce::Component::SafePointer<SignalCabinet> safe(this);
        const auto version = wiringRevision;
        const auto owner = deskChannelId, selection = selectedId;
        menu.showMenuAsync(cabinetMenuOptions(&hiddenRoutes), [safe, targets, version, owner, selection](int choice)
        {
            if (!safe || !safe->mixerView || !safe->hiddenRoutes.isShowing() || !safe->isEnabled()
                || safe->deskChannelId != owner || safe->selectedId != selection || safe->wiringRevision != version
                || choice <= 0 || size_t(choice) > targets.size()) return;
            const auto& target = targets[size_t(choice-1)];
            if (!target.from || !target.to || safe->card(target.edge.source) != target.from.getComponent()
                || safe->card(target.edge.destination) != target.to.getComponent()) return;
            const auto found = std::find(safe->leads.begin(),safe->leads.end(),target.edge);
            if (found == safe->leads.end()) return;
            const auto index = size_t(found-safe->leads.begin());
            if (std::find(safe->apron.hiddenRoutes.begin(),safe->apron.hiddenRoutes.end(),index) == safe->apron.hiddenRoutes.end()) return;
            safe->revealHiddenDeskRoute(int(index));
        });
    }
    void showSendMenu()
    {
        const auto* from = card(deskChannelId);
        if (!actions.send || !from || !projection.strip(deskChannelId) || deskChannelId == projection.output.id) return;
        juce::PopupMenu menu;
        menu.addSectionHeader(from->deskFaceName() + juce::String::fromUTF8(" · 发送到"));
        struct Target { juce::String id; juce::Component::SafePointer<Card> expected; };
        std::vector<Target> destinations;
        for (const auto& strip : projection.strips) if (strip.id != deskChannelId)
        {
            auto* c = card(strip.id); if (!c) continue;
            bool exists = false; for (const auto& send : projection.sends) exists |= send.source == deskChannelId && send.destination == strip.id;
            destinations.push_back({strip.id,c});
            menu.addItem(int(destinations.size()), c->deskFaceName() + (exists ? juce::String::fromUTF8(" · 调整已有发送") : juce::String()), true, exists);
        }
        if (destinations.empty()) return;
        juce::Component::SafePointer<SignalCabinet> safe(this); const auto source = deskChannelId;
        juce::Component::SafePointer<Card> expectedSource(card(source));
        const auto version = wiringRevision;
        menu.showMenuAsync(cabinetMenuOptions(&sendAdd), [safe, source, expectedSource, destinations, version](int choice)
        {
            if (!safe || safe->wiringRevision != version || choice <= 0 || size_t(choice) > destinations.size() || !safe->mixerView || safe->rackMode != 3
                || safe->deskChannelId != source || !safe->sendAdd.isVisible() || !safe->sendAdd.isEnabled()
                || !expectedSource || safe->card(source) != expectedSource.getComponent() || !expectedSource->state.confirmed) return;
            const auto& target = destinations[size_t(choice-1)];
            if (!target.expected || safe->card(target.id) != target.expected.getComponent() || !target.expected->state.confirmed) return;
            for (const auto& send : safe->projection.sends) if (send.source == source && send.destination == target.id)
            { const auto id = send.id; safe->revealSendLevel(id); return; }
            if (safe->actions.send) safe->actions.send(source,target.id);
        });
    }
    bool validSendReturn() const
    {
        if (!mixerView || deskChannelId != sendNavigationDestination || !isDeskChannel(sendNavigationSource)) return false;
        for (const auto& send : projection.sends)
            if (send.id == sendNavigationId && send.source == sendNavigationSource && send.destination == sendNavigationDestination) return true;
        return false;
    }
    juce::String inputOwner(const juce::String& id) const
    {
        if (id.isEmpty()) return {};
        if (projection.output.inputEndpoint == id) return projection.output.id;
        for (const auto& strip : projection.strips) if (strip.inputEndpoint == id) return strip.id;
        return {};
    }
    void clearSendReturn()
    { sendNavigationId.clear(); sendNavigationSource.clear(); sendNavigationDestination.clear(); sendReturn.setVisible(false); }
    void visitSendTarget(const juce::String& id)
    {
        const auto* c = card(id);
        if (!mixerView || rackMode != 3 || !c || !c->isVisible() || c->getParentComponent() != &rackBoard || c->face != Card::Face::send) return;
        for (const auto& send : projection.sends) if (send.id == id && send.source == deskChannelId)
        {
            // Own IDs before selection lays out and possibly refreshes cards.
            const auto sendId = send.id, source = send.source, destination = send.destination;
            const juce::Point<int> offsets{viewport.getViewPositionX(), rackViewport.getViewPositionY()};
            if (!revealDeskEndpoint(destination)) return;
            rackMode = 0; // Explicit visit opens destination FX, not its SEND bank.
            sendNavigationId = sendId; sendNavigationSource = source; sendNavigationDestination = destination;
            sendReturnOffsets = offsets;
            layoutMixer(); repaint(); return;
        }
    }
    struct PaintedBoard final : juce::Component
    {
        std::function<void(juce::Graphics&)> draw;
        void paint(juce::Graphics& g) override { if (draw) draw(g); }
        void lookAndFeelChanged() override { stamps.clear(); repaint(); }
        void drawLegends(juce::Graphics& g, const std::vector<DeskApronLayout::Legend>& legends)
        {
            auto& context = g.getInternalContext();
            const float scale = context.getPhysicalPixelScaleFactor();
            const auto quarterScale = scale * 4.f;
            bool cacheable = !context.isVectorDevice() && scale >= 1.f && scale <= 2.f
                && quarterScale == std::floor(quarterScale);
            for (auto* component = static_cast<juce::Component*>(this); cacheable && component; component = component->getParentComponent())
                cacheable = component->getTransform().isIdentity();
            const auto offset = getTopLevelComponent()->getLocalPoint(this, juce::Point<int>{});
            if (cacheable && scale != stampScale)
            {
                stamps.clear();
                stampScale = scale;
            }
            constexpr int padding = 3;
            for (const auto& legend : legends)
            {
                if (legend.text.isEmpty() || !g.clipRegionIntersects(legend.bounds.expanded(padding))) continue;
                const auto size = juce::Point<int>{legend.bounds.getWidth(), legend.bounds.getHeight()};
                // A partially clipped heading can change its width on every
                // scroll step. Draw those transient widths directly.
                if (!cacheable || size.x > 192 || size.y > 12 || size.x <= 0 || size.y <= 0
                    || (size.y == 8 && size.x < 96))
                {
                    hifi::label(g, legend.text, legend.bounds, 8, hifi::muted);
                    continue;
                }
                const auto position = legend.bounds.getPosition().translated(-padding, -padding);
                const auto pixel = (position + offset).toFloat() * scale;
                const auto phase = juce::Point<float>{pixel.x - std::floor(pixel.x), pixel.y - std::floor(pixel.y)};
                auto found = std::find_if(stamps.begin(), stamps.end(), [&](const auto& stamp)
                { return stamp.text == legend.text && stamp.size == size && stamp.phase == phase; });
                if (found == stamps.end())
                {
                    const auto raster = (size + juce::Point<int>{padding * 2, padding * 2}).toFloat() * scale + phase;
                    juce::Image image(juce::Image::ARGB, int(std::ceil(raster.x)), int(std::ceil(raster.y)),
                        true, juce::SoftwareImageType{});
                    if (!image.isValid())
                    {
                        hifi::label(g, legend.text, legend.bounds, 8, hifi::muted);
                        continue;
                    }
                    {
                        juce::Graphics ink(image);
                        ink.addTransform(juce::AffineTransform::scale(scale).translated(phase));
                        hifi::label(ink, legend.text, {padding, padding, size.x, size.y}, 8, hifi::muted);
                    }
                    if (stamps.size() == 48) stamps.erase(stamps.begin());
                    stamps.push_back({legend.text, size, phase, std::move(image)});
                    found = std::prev(stamps.end());
                }
                g.setOpacity(1.f);
                g.drawImageTransformed(found->image, juce::AffineTransform::scale(1.f / scale)
                    .translated(position.toFloat() - phase / scale));
            }
        }
    private:
        struct LegendStamp { juce::String text; juce::Point<int> size; juce::Point<float> phase; juce::Image image; };
        std::vector<LegendStamp> stamps;
        float stampScale = 0.f;
    } patchBoard;
    // One opaque material plate per role and selection state. Meter, text
    // and control ink continue through the Card's ordinary damage path.
    struct StripSurfaceStamp
    {
        juce::Image image;
        juce::Rectangle<int> bounds;
        float scale = 0.f;
        hifi::Skin skin = hifi::Skin::analog;
        int backend = 0;
    };
    std::array<StripSurfaceStamp, 6> stripSurfaceStamps;
    void paintStripSurface(juce::Graphics& g, juce::Rectangle<int> bounds, hifi::StripRole role, bool selected)
    {
        // The locked bank under a moving editor repeatedly exposes the same
        // metal plates. Keep direct drawing for the ordinary live monitor.
        if (!actions.addInsert && !machineEditingContext)
        {
            hifi::consoleStripSurface(g, bounds, role, selected);
            return;
        }
        auto& context = g.getInternalContext();
        const float scale = context.getPhysicalPixelScaleFactor();
        if (context.isVectorDevice() || !std::isfinite(scale) || scale < 1.f || scale > 2.f)
        {
            hifi::consoleStripSurface(g, bounds, role, selected);
            return;
        }
        const auto pixels = bounds.toFloat() * scale;
        const auto raster = pixels.toNearestInt();
        if (pixels != raster.toFloat() || bounds.getWidth() < 8 || bounds.getHeight() < 8
            || raster.getWidth() > 384 || raster.getHeight() > 1800)
        {
            hifi::consoleStripSurface(g, bounds, role, selected);
            return;
        }
        auto type = context.getPreferredImageTypeForTemporaryImages();
        if (!type)
        {
            hifi::consoleStripSurface(g, bounds, role, selected);
            return;
        }
        auto& stamp = stripSurfaceStamps[size_t(role) * 2 + size_t(selected)];
        const auto skin = hifi::currentSkin();
        const int backend = type->getTypeID();
        if (!stamp.image.isValid() || stamp.bounds != bounds || stamp.scale != scale || stamp.skin != skin || stamp.backend != backend)
        {
            juce::Image image(juce::Image::RGB, raster.getWidth(), raster.getHeight(), true, *type);
            if (!image.isValid())
            {
                hifi::consoleStripSurface(g, bounds, role, selected);
                return;
            }
            {
                juce::Graphics material(image);
                material.addTransform(juce::AffineTransform::scale(scale));
                hifi::consoleStripSurface(material, bounds, role, selected);
            }
            stamp = {std::move(image), bounds, scale, skin, backend};
        }
        g.setOpacity(1.f);
        g.drawImageTransformed(stamp.image, juce::AffineTransform::scale(1.f / scale));
    }
    struct OverlayBoard final : juce::Component
    { std::function<void(juce::Graphics&)> overlay; void paintOverChildren(juce::Graphics& g) override { if (overlay) overlay(g); } } rackBoard;
    struct InsertDrag
    {
        bool active=false, moved=false, valid=false, fromName=false;
        juce::String id, anchor;
        juce::Component::SafePointer<Card> source;
        std::vector<juce::String> order;
        struct Row { juce::Component::SafePointer<Card> card; juce::Rectangle<int> bounds; };
        std::vector<Row> rows;
        juce::Rectangle<int> viewportBounds;
        juce::Rectangle<int> readout;
        InsertEdgeScroll scroll;
        int startY = 0;
        int boardWidth=0;
        std::function<void(const juce::String&,const juce::String&,int)> commit;
        juce::Point<float> press, pointer;
        int from=0,to=0;
        float line=0;
    } insertDrag;
    // NODE's native viewport owns this stationary clip surface, not the world.
    // It is intentionally unbuffered and never sized to the world extents.
    struct NodeCameraLayer final : juce::Component
    {
        std::function<void(juce::Graphics&)> overlay;
        void paintOverChildren(juce::Graphics& g) override { if (overlay) overlay(g); }
    } nodeCameraLayer;
    juce::Component overviewKeys;
    juce::String overviewHover;
    WorkspaceViewport rackViewport{true};
    struct RackBackgroundDrag { int screenY, scrollY; };
    std::optional<RackBackgroundDrag> rackBackgroundDrag;
    juce::Viewport patchViewport;
    juce::Component::SafePointer<juce::Component> cabinetPopupHost;
    juce::Rectangle<int> rackBayBounds;
    juce::String insertBlockReason, appendUnavailableHint;
    struct InsertAddSlot final : juce::TextButton
    {
        bool firstEffect = false;
        int ordinal = 0, reorderInset = 0;
        juce::String displayText()
        {
            // A disabled parent can also dim a normally available action.
            // Show only the specific reason supplied for this slot.
            if (isEnabled()) return getButtonText();
            const auto* desk = findParentComponentOfClass<SignalCabinet>();
            return desk && desk->insertBlockReason.isNotEmpty() && getTooltip() == desk->insertBlockReason
                ? desk->insertBlockReason : getButtonText();
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto bounds = getLocalBounds().reduced(2);
            if (bounds.isEmpty()) return;
            hifi::inset(g, bounds);
            const auto colour = isEnabled() ? hifi::copper : hifi::muted;
            const bool focus = hasKeyboardFocus(true);
            if (isEnabled())
            {
                g.setColour(colour.withAlpha(down ? .23f : over ? .18f : firstEffect ? .14f : .07f));
                g.fillRoundedRectangle(bounds.toFloat().reduced(1.f), 3.f);
            }
            g.setColour(colour.withAlpha(focus ? .8f : over || down ? .6f : .35f));
            g.drawRoundedRectangle(bounds.toFloat().reduced(.5f), 3.f, focus ? 1.5f : 1.f);
            // This short legend must not allocate a display canvas as wide
            // as an otherwise empty rack. Keep its original pixel density.
            auto textBox = bounds.reduced(8, 4).withTrimmedLeft(reorderInset);
            const auto text = displayText();
            const bool blocked = text != getButtonText();
            if (ordinal > 0)
            {
                const auto number = textBox.removeFromLeft(25);
                hifi::screenText(g, juce::String(ordinal).paddedLeft('0', 2), number, 12.f, hifi::muted);
            }
            const auto alignment = ordinal > 0 ? juce::Justification::centredLeft : juce::Justification::centred;
            if (ordinal > 0)
            {
                textBox.removeFromLeft(juce::jmin(6, textBox.getWidth()));
                textBox = textBox.withWidth(juce::jmin(178, textBox.getWidth()));
            }
            else textBox = textBox.withSizeKeepingCentre(juce::jmin(blocked ? 178 : 144, textBox.getWidth()), textBox.getHeight());
            hifi::screenText(g, text, textBox.translated(0, down ? 1 : 0),
                firstEffect && !blocked ? 15.f : 13.f, blocked ? hifi::muted : isEnabled() && firstEffect ? hifi::ink
                    : colour.withMultipliedAlpha(isEnabled() ? 1.f : .55f), alignment);
        }
    } insertAdd, chooseOutput;
    juce::Rectangle<int> addSlotBounds;
    bool listenOnFirstClick = false, quickOutputAppend = false, firstModeShown = false;
    juce::String firstEffectBlock;
    StarterKeys starterKeys;
    std::unique_ptr<ExtraChoices> extraChoices;
    juce::Rectangle<int> starterFooter;
    std::unique_ptr<ListeningStart> firstSearch;
    juce::String firstSearchOwner;
    uint64_t firstSearchRevision = 0;
    juce::TextButton fxTab, patchTab, sendTab, sendAdd, legacyClear, hiddenRoutes, sendReturn;
    struct RackChainLCD final : juce::Label
    {
        struct Step { juce::String name; bool bypass = false, sum = false; bool operator==(const Step&) const = default; };
        std::vector<Step> steps;
        juce::String caption;
        RackChainLCD()
        {
            setComponentID("cabinet-rack-chain-readonly"); setEditable(false, false, false);
            setWantsKeyboardFocus(false); setMouseClickGrabsKeyboardFocus(false);
            setInterceptsMouseClicks(true, false); setMouseCursor(juce::MouseCursor::NormalCursor);
        }
        void setPath(std::vector<Step> next, const juce::String& text, const juce::String& title)
        {
            if (steps == next && caption == title && getText() == text) return;
            steps = std::move(next); caption = title; setText(text, juce::dontSendNotification);
            const auto full = juce::String::fromUTF8("所选效果架的局部接线：") + text + juce::String::fromUTF8("。完整路由见节点。");
            setTitle(juce::String::fromUTF8("效果架只读串联路径")); setTooltip(full); setDescription(full); repaint();
        }
        static float textWidth(const juce::String& text)
        {
            const bool cjk = std::any_of(text.begin(), text.end(), [](juce::juce_wchar c) { return c >= 0x2e80; });
            const float rasterHeight = cjk ? 48.f : 32.f;
            const juce::Font font(juce::FontOptions(cjk ? juce::Font::getDefaultSansSerifFontName() : juce::Font::getDefaultMonospacedFontName(), rasterHeight, juce::Font::bold));
            return juce::GlyphArrangement::getStringWidth(font, text) * (11.f / rasterHeight);
        }
        std::vector<Step> fittedSteps(int width) const
        {
            auto result = steps;
            for (auto& item : result) if (item.sum) item.name = "SUM";
            const auto measure = [](const juce::String& text) { return textWidth(text); };
            const float gap = std::ceil(measure(juce::String::fromUTF8(" → "))) + 2;
            float total = gap * float(result.empty() ? 0 : result.size() - 1);
            for (const auto& item : result) total += std::ceil(measure(item.name)) + 2;
            if (total <= width || result.empty()) return result;
            if (result.size() > 2 && float(width) / float(result.size()) - gap < 18)
                result = {result.front(), {juce::String::fromUTF8("…"), false, false}, result.back()};
            const float share = (float(width) - gap * float(result.size() - 1) - 2 * float(result.size())) / float(result.size());
            const auto dots = juce::String::fromUTF8("…");
            if (share < measure(dots)) return {{dots, false, false}};
            for (auto& item : result) if (measure(item.name) > share)
            {
                int low = 0, high = item.name.length();
                while (low < high)
                {
                    const int middle = (low + high + 1) / 2;
                    if (measure(item.name.substring(0, middle) + dots) <= share) low = middle; else high = middle - 1;
                }
                item.name = item.name.substring(0, low) + dots;
            }
            return result;
        }
        void paint(juce::Graphics& g) override
        {
            hifi::lacquerGlass(g, getLocalBounds().toFloat(), 2);
            auto box = getLocalBounds().reduced(5, 3);
            hifi::screenText(g, caption, box.removeFromTop(10), 9, hifi::muted); box.removeFromTop(2);
            box.setHeight(juce::jmin(16, box.getHeight()));
            if (steps.empty()) { hifi::screenText(g, getText(), box, 10, hifi::muted); return; }
            const auto arrow = juce::String::fromUTF8(" → ");
            const int gap = int(std::ceil(textWidth(arrow))) + 2;
            const auto fitted = fittedSteps(box.getWidth());
            for (size_t i = 0; i < fitted.size(); ++i)
            {
                const auto& item = fitted[i];
                const int width = int(std::ceil(textWidth(item.name))) + 2;
                hifi::screenText(g, item.name, box.removeFromLeft(width), 11, item.bypass ? hifi::muted : hifi::ink);
                if (i + 1 < fitted.size()) hifi::screenText(g, arrow, box.removeFromLeft(gap), 11, hifi::muted);
            }
        }
    } rackChainLCD;
    // Cabinet-local graph proof changes only with full layout/owner changes.
    std::vector<juce::String> rackChainIds;
    juce::String rackChainOwner;
    struct ChannelSelect final : juce::TextButton
    {
        ChannelSelect() { setBufferedToImage(true); }

        void setPresentation(juce::String channel, juce::String detail, bool locked)
        {
            if (guidedChannel == channel && context == detail && readOnly == locked) return;
            guidedChannel = std::move(channel);
            context = std::move(detail);
            readOnly = locked;
            repaint();
        }

        juce::String context, guidedChannel;
        bool readOnly = false;
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto touch = hifi::controlPose(*this, !readOnly && over, !readOnly && down);
            const auto box = getLocalBounds().toFloat().reduced(1);
            hifi::lacquerGlass(g,box,2);
            // Match the selected strip's nameplate: both name windows refer
            // to this one channel. Keyboard focus keeps a separate outer ring.
            if (!readOnly)
            {
                g.setColour(hifi::copper.withAlpha(.20f + .08f * touch.light + .07f * touch.press));
                g.fillRoundedRectangle(box.reduced(1),2);
                g.setColour(hifi::copper.withAlpha(.85f));
                g.drawRoundedRectangle(box,2,1.25f);
            }
            if (!readOnly && hasKeyboardFocus(false))
            { g.setColour(hifi::accent); g.drawRoundedRectangle(box.expanded(.5f),2,1); }
            auto name = getLocalBounds().reduced(8,1).withTrimmedRight(readOnly ? 0 : 20)
                .translated(juce::roundToInt(2.f * touch.light), juce::roundToInt(touch.press));
            const auto text = readOnly ? hifi::ink : hifi::copper;
            if (getWidth() < 156)
            {
                // The selected channel takes priority over its secondary status.
                hifi::screenText(g, guidedChannel.isNotEmpty() ? guidedChannel : getButtonText(), name, 13, text);
            }
            else if (guidedChannel.isNotEmpty())
            {
                const auto count = name.removeFromRight(juce::jmin(86, name.getWidth() / 2));
                hifi::screenText(g, guidedChannel, name.withTrimmedRight(6), 13, text);
                hifi::screenText(g, context, count, 11, hifi::ink, juce::Justification::centredRight);
            }
            else
            {
                const auto role = name.removeFromRight(juce::jmin(100, name.getWidth()/2));
                hifi::screenText(g, getButtonText(), name.withTrimmedRight(6), 13, text);
                hifi::screenText(g, context, role, 12, text, juce::Justification::centredRight);
            }
            if (!readOnly)
                hifi::screenText(g, juce::String::fromUTF8("▾"),
                    getLocalBounds().removeFromRight(22).translated(0, juce::roundToInt(2.f * touch.light + touch.press)),
                    13, text, juce::Justification::centred);
        }
    } channelSelect;
    juce::TextButton findEffect;
    static bool nodePositionVacant(const Endpoint& added, const std::vector<Endpoint>& projected,
        const std::map<juce::String, juce::Point<int>>& reserved, juce::Point<int> point, bool fixedRails = false)
    {
        if (point.x < 0 || point.y < 0 || point.x > 16384 || point.y > 16384) return false;
        const juce::Rectangle<int> area(point.x, point.y, added.inputPorts > 1 ? 310 : 228, 234);
        for (const auto& other : projected)
        {
            if (other.id == added.id || (fixedRails && isTerminal(other))) continue;
            const auto found = reserved.find(other.id); if (found == reserved.end()) continue;
            const auto p = found->second;
            if (area.expanded(12).intersects(juce::Rectangle<int>{p.x, p.y, other.inputPorts > 1 ? 310 : 228, 234})) return false;
        }
        return true;
    }
    static std::optional<juce::Point<int>> vacantNodePosition(const Endpoint& added, const std::vector<Endpoint>& projected,
        const std::map<juce::String, juce::Point<int>>& reserved, bool preferredOnly = false)
    {
        if (added.positioned && nodePositionVacant(added, projected, reserved, added.position)) return added.position;
        if (preferredOnly) return {};
        constexpr int rows = 57;
        for (int slot = 0; slot < PatchGraph::maxNodes * 8; ++slot)
        {
            const juce::Point<int> point{36 + (slot % 3 + 3 * (slot / (3 * rows))) * 350, 300 + ((slot / 3) % rows) * 285};
            if (nodePositionVacant(added, projected, reserved, point)) return point;
        }
        return {};
    }
    juce::Rectangle<int> deskBounds, inputBounds, outputBounds, nodeBody, nodeVisibleContext;
    int deskStripWidth = mixerStripWidth;
    DeskProjection projection;
    juce::String deskChannelId;
    juce::String sendNavigationId, sendNavigationSource, sendNavigationDestination;
    juce::Point<int> sendReturnOffsets;
    uint64_t wiringRevision = 0;
    std::vector<juce::String> rackIds;
    std::vector<juce::String> apronRackIds;
    DeskApronLayout::Result apron;
    std::map<juce::String,std::unique_ptr<juce::TextButton>> portDisclosures;
    int rackMode = 0;
    int mixerReturnScrollX = 0;
    struct WiringScroll
    {
        juce::Component::SafePointer<juce::Viewport> viewport;
        int previousY = 0, revealedY = 0;
    } wiringScroll;
    bool mixerWiringVisible = false;
    bool wiringToolsInHeader = false;
    bool apronFollowsRack = false;
    int laidOutRackMode = -1;
    juce::String laidOutRackOwner;
    juce::var sendMetadata;
    std::vector<Endpoint> model;
    std::vector<MonoPatchPanel::Cable> leads;
    std::map<juce::String, juce::Point<int>> positions;
    juce::TextButton nodes, mixer, addMachine, addMachineOptions, addChannel, parallelEffect, remove, duplicate, replace, overviewButton, arrange, originalSize, viewTools;
    std::map<juce::String, juce::Point<int>> arrangementBefore;
    juce::Rectangle<int> inspector;
    juce::String selectedId, movingId;
    juce::Component::SafePointer<juce::Component> moveFrontSibling;
    juce::Point<int> moveOrigin, originalPosition;
    juce::Point<float> moveStartPan;
    struct ChassisPanTimer final : juce::Timer
    {
        explicit ChassisPanTimer(SignalCabinet& value) : owner(value) {}
        void timerCallback() override { owner.advanceChassisPan(juce::Time::getMillisecondCounterHiRes()); }
        SignalCabinet& owner;
        juce::Point<float> cursor;
        double lastFrame = 0.0;
    } chassisPan{*this};
    bool mixerView = false, layingOut = false, creationEnabled = false, apronLayingOut = false, applyingNodeCamera = false;
    bool configurationReady = false, configuredWiring = false, connectionsKnown = true;
    bool nodeInputPresentationDirty = true, nodeSocketProjectionBusy = false, configuringNodePresentation = false;
    bool machineEditingContext = false;
    juce::String editingMachineId; // GUI-only mounted machine; never part of Endpoint/session state.
    bool workspaceNavigationExternal = false, listeningStackRequested = false, stackTools = false, bankFits = false;
    bool nodeInformationOpen = false;
    juce::RectangleList<int> nodeChassisMask;
    juce::RectangleList<int> nodeChassisFaceScratch;
    std::vector<juce::Rectangle<int>> nodeChassisFrontScratch;
    std::vector<MonoPatchPanel::Socket> nodeSocketScratch;
    std::vector<const Card*> nodeJackRails;
    std::map<juce::String, juce::RectangleList<int>> nodeSocketCovers;
    bool nodeOverview = false, firstViewEligible = true, firstViewPending = false;
    bool nodeDetailReturnShown = false;
    std::optional<NodeDetailView> nodeDetailView;
    float nodeScale = 1.0f;
    float contextPreferredScale = 1.f;
    bool contextCameraAdjusted = false;
    int cameraHintPercent = -1;
    bool cameraHintTiny = false;
    juce::Label cameraHint;
    // A projection of the authored positions, independent of zoom and pan.
    // Never reconstruct a miniature rack or sample its rendered surfaces.
    struct NodeMap final : juce::Component, juce::SettableTooltipClient
    {
        explicit NodeMap(SignalCabinet& owner) : desk(owner) { setOpaque(true); }
        SignalCabinet& desk;
        juce::Rectangle<float> world, startView;
        juce::Point<float> origin;
        juce::String hoverId, hoverName;
        uint64_t paints = 0;
        bool dragging = false;
        juce::Rectangle<float> screen() const { return getLocalBounds().toFloat().reduced(6.f, 4.f); }
        juce::Rectangle<float> project(juce::Rectangle<float> bounds, juce::Rectangle<float> content) const
        {
            const auto area = screen();
            const float sx = area.getWidth() / content.getWidth(), sy = area.getHeight() / content.getHeight();
            return {area.getX() + (bounds.getX() - content.getX()) * sx,
                    area.getY() + (bounds.getY() - content.getY()) * sy,
                    bounds.getWidth() * sx, bounds.getHeight() * sy};
        }
        void paint(juce::Graphics& g) override
        {
            ++paints;
            g.fillAll(hifi::base);
            const auto content = desk.nodeCameraContent();
            if (content.isEmpty()) return;
            const auto area = screen();
            g.setColour(juce::Colour(0xff0c0d0d));
            g.fillRoundedRectangle(getLocalBounds().toFloat(), 4.f);
            g.setColour(hifi::muted.withAlpha(.36f));
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.5f), 4.f, 1.f);
            for (const auto& c : desk.cards)
            {
                if (isTerminal(c->state)) continue;
                auto plate = project(c->getBounds().toFloat(), content);
                plate = plate.withSizeKeepingCentre(juce::jlimit(3.f, 34.f, plate.getWidth() - 2.f),
                    juce::jlimit(2.f, 13.f, plate.getHeight() - 1.f));
                g.setColour(c->state.id == hoverId ? juce::Colours::white : c->state.id == desk.selectedId ? hifi::copper
                    : c->state.kind == PatchGraph::Kind::processor ? hifi::accent : hifi::muted.withAlpha(.66f));
                g.fillRoundedRectangle(plate, 1.f);
            }
            auto frame = project(desk.nodeVisibleWorldBounds(), content).getIntersection(area);
            if (!frame.isEmpty())
            {
                frame = frame.expanded(2.f);
                g.setColour(hifi::copper.withAlpha(.16f));
                g.fillRect(frame);
                g.setColour(isMouseOverOrDragging() ? hifi::ink : hifi::copper);
                g.drawRoundedRectangle(frame, 2.f, 1.4f);
            }
        }
        const Card* machineAt(juce::Point<float> p, juce::Rectangle<float> content) const
        {
            if (!content.isEmpty())
                for (const auto& c : desk.cards)
                    if (!isTerminal(c->state) && project(c->getBounds().toFloat(), content).contains(p))
                        return c.get();
            return nullptr;
        }
        void highlight(const Card* machine)
        {
            const auto id = machine ? machine->state.id : juce::String();
            if (hoverId == id) return;
            hoverId = id;
            hoverName = machine ? machine->state.name.replaceCharacters("\r\n\t", "   ").trim().substring(0, 26) : juce::String();
            desk.refreshAddHint();
            repaint();
        }
        void mouseMove(const juce::MouseEvent& e) override { highlight(machineAt(e.position, desk.nodeCameraContent())); }
        void mouseEnter(const juce::MouseEvent& e) override { mouseMove(e); repaint(); }
        void mouseExit(const juce::MouseEvent&) override { highlight(nullptr); repaint(); }
        bool ready() const
        {
            return isShowing() && isEnabled() && !desk.mixerView && !desk.machineEditingContext
                && !desk.moving && !desk.patchPanel.acceptsPointerDrag() && !isCurrentlyBlockedByAnotherModalComponent();
        }
        void mouseDown(const juce::MouseEvent& e) override
        {
            if (!ready() || desk.cameraPanning || !e.mods.isLeftButtonDown() || e.mods.isPopupMenu()) return;
            desk.stopNodeCamera();
            world = desk.nodeCameraContent();
            startView = desk.nodeVisibleWorldBounds();
            origin = e.position;
        }
        juce::Point<float> position(juce::Point<float> p) const
        {
            const auto area = screen();
            const auto offset = area.getConstrainedPoint(p) - area.getPosition();
            return world.getPosition() + juce::Point<float>(offset.x * world.getWidth() / area.getWidth(),
                offset.y * world.getHeight() / area.getHeight());
        }
        // Keep adjacent machines in view at the edges. Only the miniature
        // navigator is bounded; the canvas still supports free signed pans.
        juce::Point<float> framed(juce::Point<float> centre, float scale) const
        {
            const auto half = desk.cameraCentre() / scale;
            const auto room = world.expanded(22.f / scale);
            const auto bound = [](float value, float low, float high)
            { return low < high ? juce::jlimit(low, high, value) : (low + high) * .5f; };
            return {bound(centre.x, room.getX() + half.x, room.getRight() - half.x),
                    bound(centre.y, room.getY() + half.y, room.getBottom() + 18.f / scale - half.y)};
        }
        void mouseDrag(const juce::MouseEvent& e) override
        {
            if (world.isEmpty() || !ready() || !e.mouseWasDraggedSinceMouseDown()) return;
            if (!dragging) { highlight(nullptr); desk.beginCameraPan({}); dragging = true; }
            if (!desk.cameraPanning) return;
            const auto start = startView.contains(position(origin)) ? position(origin) : startView.getCentre();
            const auto next = framed(startView.getCentre() + position(e.position) - start, desk.nodeScale);
            desk.updateCameraPan((startView.getCentre() - next) * desk.nodeScale);
        }
        void mouseUp(const juce::MouseEvent& e) override
        {
            if (dragging)
            {
                mouseDrag(e);
                desk.endCameraPan();
            }
            else if (!world.isEmpty() && ready() && !e.mouseWasDraggedSinceMouseDown() && getLocalBounds().contains(e.getPosition()))
            {
                auto target = position(e.position);
                if (const auto* c = machineAt(e.position, world)) target = c->getBounds().toFloat().getCentre();
                desk.nodeOverview = desk.firstViewEligible = desk.firstViewPending = false;
                const float scale = juce::jmax(.75f, desk.nodeScale);
                desk.requestNodeCamera(scale, framed(target, scale), desk.cameraCentre(), true);
            }
            world = {}; dragging = false;
        }
        void visibilityChanged() override
        {
            if (isVisible()) return;
            if (dragging) desk.endCameraPan(false);
            hoverId.clear(); hoverName.clear();
            world = {}; dragging = false;
        }
    } nodeMap{*this};
    bool cameraPanning = false, reduceCameraMotion = false;
    juce::Point<float> cameraDragPointer, cameraWorldAnchor, cameraScreenFrom, cameraScreenTo;
    juce::Point<float> cameraDragView, nodeCameraPan;
    float cameraStartScale = 1.f, cameraTargetScale = 1.f;
    double preciseWheelScale = 1.0;
    uint64_t nodeLayouts = 0, mixerLayouts = 0;
    float nodeReturnScale = 1.f;
    juce::Point<float> nodeReturnView;
    std::vector<juce::String> nodeReturnLayers;
    juce::Point<int> nodeCameraViewportSize;
    double cameraStartedAt = 0, cameraDurationMs = nodeCameraEaseMs;
    std::unique_ptr<juce::VBlankAttachment> cameraVBlank;
    double cameraAdvancedAt = 0, cameraVBlankStampOrigin = 0, cameraVBlankLocalOrigin = 0;
    double cameraVBlankLastStamp = 0, cameraVBlankReceivedAt = 0;
    bool cameraVBlankClockValid = false, cameraVBlankDispatching = false, cameraVBlankDetachQueued = false;
    juce::TimedCallback wheelMaterialTimer { [this]
    {
        finishFineWheel();
        if (!isTimerRunning() && !cameraPanning && !moving) patchPanel.setNavigationPaintMode(false);
    } };
    CardRefinementTimer cardRefinementTimer{*this};
    BankWarmTimer bankWarmTimer{*this};
    juce::Rectangle<int> bankWarmArea;
    int bankWarmWidth = 0, bankWarmRemaining = 0, bankWarmCount = 0;
    double bankWarmMs = 0;
    RackWarmTimer rackWarmTimer{*this};
    juce::Rectangle<int> rackWarmArea;
    int rackWarmRemaining = 0, rackWarmCount = 0;
    double rackWarmMs = 0;
    std::vector<juce::Component::SafePointer<Card>> pendingCardRefinements;
    juce::Component::SafePointer<Card> refiningCard;
    double refinementDeadline = 0, refinementAckDeadline = 0;
};
}
