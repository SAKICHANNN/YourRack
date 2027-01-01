#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include "HifiLookAndFeel.h"

namespace aura
{
// Display ballistics only. Inputs are actual linear PCM peaks, never control
// positions. Positive dB values are retained for overload colour/indication;
// painters clamp their geometric extent to the -60..0 dBFS scale.
struct ControlLevelEnvelope
{
    static constexpr float floorDb = -60.0f;
    static constexpr double releaseDbPerSecond = 24.0, holdMilliseconds = 600.0;
    float levelDb = floorDb, holdDb = floorDb, targetDb = floorDb;
    double updatedAt = 0, holdUntil = 0;
    bool available = false, subscale = false;

    void clear() noexcept { *this = {}; }
    void advance(double now) noexcept
    {
        if (!available) return;
        const auto elapsed = std::max(0.0, now - updatedAt);
        levelDb = std::max(targetDb, levelDb - float(elapsed * releaseDbPerSecond / 1000.0));
        // Only the portion of this interval after the hold deadline releases.
        const auto holdElapsed = std::max(0.0, now - std::max(updatedAt, holdUntil));
        holdDb = std::max(levelDb, holdDb - float(holdElapsed * releaseDbPerSecond / 1000.0));
        updatedAt = now;
    }
    bool accept(float peak, double now, bool belowScale = false) noexcept
    {
        if (!std::isfinite(peak) || peak < 0) { clear(); return false; }
        advance(now);
        subscale = belowScale;
        targetDb = peak > 0 ? std::max(floorDb, float(20.0 * std::log10(double(peak)))) : floorDb;
        if (!available) { available = true; levelDb = holdDb = targetDb; updatedAt = now; }
        levelDb = std::max(levelDb, targetDb);
        if (targetDb >= holdDb) { holdDb = targetDb; holdUntil = now + holdMilliseconds; }
        return true;
    }
};

// Message-thread only, including source/painter callbacks. A provider belongs
// to the same graph/Slot lifetime as this editor and must be cleared before
// its owner is destroyed. An unavailable provider backs off to 10 Hz and stops while hidden.
// This class never changes a Slider value or sends an audio/control command.
class MeteredSlider : public juce::Slider, private juce::Timer, private juce::ComponentListener
{
public:
    class SharedPaintCache;
    // A reader with just a ballistics value can still drive the calibrated
    // scale. Only a fresh, separate sample peak may light the presence lamp.
    struct SignalReading
    {
        SignalReading(float displayPeak, float rawPeak = 0.f) noexcept : display(displayPeak), raw(rawPeak) {}
        float display, raw;
    };
    using SignalSource = std::function<SignalReading()>;
    using MeterPainter = std::function<void(juce::Graphics&, MeteredSlider&)>;
    MeteredSlider() = default;
    explicit MeteredSlider(const juce::String& name) : juce::Slider(name) {}
    MeteredSlider(SliderStyle style, TextEntryBoxPosition position) : juce::Slider(style, position) {}
    bool hasActivePrimaryDrag() const noexcept { return primaryPress != nullptr; }
    ~MeteredSlider() override
    {
        if (primaryPress && primaryPress->source.isUnboundedMouseMovementEnabled()) primaryPress->source.enableUnboundedMouseMovement(false);
        primaryPress.reset();
        juce::Timer::stopTimer();
        detachAncestors();
        source = {}; painter = {};
    }

    // Call only for a newly received snapshot, or pass available=false when
    // the existing owner/freshness guard fails. Restamping an old snapshot
    // would hide its age. A local provider, when installed, takes precedence.
    // The caller qualifies subscale from the fresh, unmuted raw block.
    // The display envelope may remain positive long after silence begins.
    void setSignalPeak(float peak, bool available, bool subscale = false)
    {
        const auto previous = visibleState();
        const auto now = clockNow();
        snapshotAt = now; snapshotPeak = peak;
        snapshotValid = available && std::isfinite(peak) && peak >= 0;
        snapshotSubscale = snapshotValid && subscale;
        if (source) return;
        const bool showing = meterIsShowing();
        if (snapshotValid && showing) envelope.accept(peak, now, snapshotSubscale); else envelope.clear();
        reconcileTimer(showing);
        repaintIfChanged(previous);
    }
    void setSignalSource(SignalSource reader)
    {
        const auto previous = visibleState();
        source = std::move(reader); providerPaused = false;
        snapshotValid = snapshotSubscale = false; envelope.clear();
        if (source && meterIsShowing()) readSource(clockNow());
        reconcileTimer(); repaintIfChanged(previous);
    }
    void clearSignalSource()
    {
        const auto previous = visibleState();
        source = {}; providerPaused = false; snapshotValid = snapshotSubscale = false;
        envelope.clear(); reconcileTimer(); repaintIfChanged(previous);
    }
    float signalDb() const noexcept { return envelope.levelDb; }
    float signalHoldDb() const noexcept { return envelope.holdDb; }
    bool signalAvailable() const noexcept { return envelope.available; }

    static constexpr int meterSegmentCount = 40;
    struct SegmentLights
    {
        int lit = 0, held = -1;
        bool available = false, over = false, subscale = false;
        bool operator==(const SegmentLights&) const = default;
    };
    SegmentLights segmentLights() const noexcept { return segmentLights(visibleState()); }

    // The callback is drawn after the cached dial or the track and moving cap.
    // LAF must keep its ordinary slider drawing meter-free.
    // TextBox/other Slider children retain JUCE's normal painting and editing.
    using DialDamage = juce::Rectangle<int> (*)(juce::Rectangle<int>, juce::Slider::RotaryParameters,
                                               SegmentLights, SegmentLights);
    void setMeterPainter(MeterPainter draw, bool usesSegmentLights = false, DialDamage damage = nullptr)
    {
        painter = std::move(draw);
        dialDamage = damage;
        compareSegmentLights = usesSegmentLights;
        repaint();
    }
    // Optional tighter damage/clip area in Slider coordinates (e.g. the track
    // or rotary annulus bounding box). Empty restores the LAF slider body.
    void setMeterRepaintBounds(juce::Rectangle<int> bounds)
    {
        const auto previous = meterBounds();
        customMeterBounds = bounds;
        repaint(previous.getUnion(meterBounds()));
    }
    // A cabinet may opt its known renderer into one bounded pool. Controls hold
    // only weak references; the pool never owns a Slider or live meter state.
    void setSharedPaintCache(const std::shared_ptr<SharedPaintCache>& cache)
    {
        sharedPaintCache = cache; sharedReuseAllowed = true;
        invalidateLocalStaticCache();
    }
    // Unknown per-control appearance is not safely interchangeable. Clear the
    // pool and keep this Slider local until its owner explicitly opts in again.
    void invalidateStaticCache()
    {
        if (auto cache = sharedPaintCache.lock()) cache->invalidate();
        sharedReuseAllowed = false; invalidateLocalStaticCache();
    }

    void paint(juce::Graphics& g) override
    {
        // Also rearm after a native top-level minimise/restore, for which no
        // ancestor visibility flag necessarily changes.
        if (!juce::Timer::isTimerRunning()) reconcileTimer();
        const auto key = cacheKey(g);
        auto shared = sharedPaintCache.lock();
        const bool useShared = sharedReuseAllowed && shared && shared->prepare(*key.theme);
        const auto revision = useShared ? shared->revision : 0;
        if (cacheDirty || !(key == cachedKey) || background.isNull()
            || (backgroundShared && (!useShared || cachedSharedRevision != revision)))
        {
            cachedKey = key; cacheDirty = false; cachedSharedRevision = revision;
            const bool wasShared = backgroundShared;
            backgroundShared = false;
            if (useShared)
            {
                background = shared->find(key);
                backgroundShared = background.isValid();
            }
            if (!backgroundShared)
            {
                const int w = int(std::ceil(double(getWidth()) * key.scale));
                const int h = int(std::ceil(double(getHeight()) * key.scale));
                if (w <= 0 || h <= 0 || w > 8192 || h > 8192) background = {};
                else
                {
                    // An Image copy aliases pixel data. Never clear or draw into
                    // a published raster, even after its pool entry was evicted.
                    if (useShared || wasShared || background.getWidth() != w || background.getHeight() != h)
                        background = juce::Image(juce::Image::ARGB, w, h, true);
                    else background.clear(background.getBounds());
                    {
                        juce::Graphics cached(background);
                        cached.addTransform(juce::AffineTransform::scale(key.scale));
                        if (key.separateVerticalFader)
                            hifi::LookAndFeel::drawVerticalFaderTrack(cached, key.sliderBounds, *this);
                        else if (key.separatePanelDial)
                            hifi::LookAndFeel::drawPanelDialBody(cached, key.sliderBounds, key.enabled);
                        else if (key.separateMasterDial)
                            hifi::drawAnalogMasterDial(cached, key.sliderBounds.toFloat(), 0,
                                key.rotaryStart, key.rotaryEnd, *this, hifi::MasterDialLayer::scale);
                        else
                            juce::Slider::paint(cached);
                    } // Finish Graphics before another Slider may read the image.
                    if (useShared) backgroundShared = shared->store(key, background);
                }
            }
        }
        if (background.isValid())
        {
            if (key.separatePanelDial)
            {
                // Keep the same layer order on moving and stationary frames.
                // Draw at the original raster scale, including fractional DPI.
                hifi::LookAndFeel::drawPanelDial(g, key.sliderBounds, float(valueToProportionOfLength(getValue())),
                                                 key.rotaryStart, key.rotaryEnd, *this, background, key.scale);
            }
            else g.drawImage(background, getLocalBounds().toFloat());
            if (key.separateVerticalFader)
            {
                const auto centreX = key.sliderBounds.toFloat().getCentreX();
                // splitsVerticalFader admits only this exact theme.
                auto& theme = static_cast<hifi::LookAndFeel&>(getLookAndFeel());
                theme.drawVerticalFaderCap(g, centreX, getPositionOfValue(getValue()), *this);
            }
            else if (key.separateMasterDial)
            {
                // The broadest moving mark is the skirt shadow (0.622 R).
                // The keyboard halo reaches the rim. A merged clip or any
                // interaction that reaches the cap still uses live vectors.
                const auto box = key.sliderBounds.toFloat();
                const auto clip = g.getClipBounds().toFloat();
                const auto centre = box.getCentre();
                const float reach = juce::jmin(box.getWidth(), box.getHeight()) * .311f + 2.f;
                if (hasKeyboardFocus(false) || centre.getDistanceFrom(clip.getConstrainedPoint(centre)) <= reach)
                    hifi::drawAnalogMasterDial(g, box, float(valueToProportionOfLength(getValue())),
                        key.rotaryStart, key.rotaryEnd, *this, hifi::MasterDialLayer::moving);
            }
        }
        else juce::Slider::paint(g);
        paintSignalLights(g);
    }
    void paintSignalLights(juce::Graphics& g)
    {
        if (painter)
        {
            juce::Graphics::ScopedSaveState saved(g);
            if (g.reduceClipRegion(meterBounds())) painter(g, *this);
        }
    }
    void resized() override { juce::Slider::resized(); invalidateLocalStaticCache(); }
    void lookAndFeelChanged() override
    {
        juce::Slider::lookAndFeelChanged();
        if (auto cache = sharedPaintCache.lock()) cache->invalidate();
        invalidateLocalStaticCache();
    }
    void colourChanged() override { juce::Slider::colourChanged(); invalidateLocalStaticCache(); }
    void enablementChanged() override
    { if (!isEnabled() && !finishPrimaryDrag()) return; juce::Slider::enablementChanged(); invalidateLocalStaticCache(); }
    void focusGained(FocusChangeType cause) override { juce::Slider::focusGained(cause); repaintInteraction(); }
    void focusLost(FocusChangeType cause) override
    { if (!finishPrimaryDrag()) return; juce::Slider::focusLost(cause); repaintInteraction(); }
    void mouseEnter(const juce::MouseEvent& e) override { juce::Slider::mouseEnter(e); repaintInteraction(); }
    void mouseExit(const juce::MouseEvent& e) override { juce::Slider::mouseExit(e); repaintInteraction(); }
    void mouseDown(const juce::MouseEvent& e) override
    {
        if (primaryPress && primaryPress->source != e.source) return;
        if (primaryDownInFlight) { finishPrimaryDrag(); return; }
        if (!finishPrimaryDrag() || primaryPress || !isEnabled() || !primaryButton(e.mods)) return;
        primaryPress = std::make_unique<juce::MouseEvent>(e);
        juce::Component::SafePointer<MeteredSlider> safe(this); primaryDownInFlight = true;
        juce::Slider::mouseDown(e);
        if (!safe) return;
        primaryDownInFlight = false;
        // onDragStart runs before JUCE installs its drag notification. A
        // cancellation there needs one release after base mouseDown returns.
        if (!primaryPress && !finishBaseDrag(e)) return;
        repaintInteraction();
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (!primaryPress || primaryPress->source != e.source) return;
        if (!isEnabled() || !primaryButton(e.mods)) { finishPrimaryDrag(); return; }
        juce::Component::SafePointer<MeteredSlider> safe(this);
        juce::Slider::mouseDrag(e);
        // Slider already repaints a moved cap. A stalled drag at either
        // stop, or sideways motion, changes no ink on the split fader.
        if (safe && !safe->splitsVerticalFader(safe->getLookAndFeel(), bool(safe->getProperties()["auraGainFader"])))
            safe->repaintInteraction();
    }
    void mouseUp(const juce::MouseEvent& e) override
    { if (primaryPress && primaryPress->source == e.source) finishPrimaryDrag(); }
    void mouseDoubleClick(const juce::MouseEvent& e) override
    {
        if (!primaryButton(e.mods) || (primaryPress && primaryPress->source != e.source)) return;
        juce::Component::SafePointer<MeteredSlider> safe(this);
        juce::Slider::mouseDoubleClick(e); if (safe) safe->repaintInteraction();
    }
    void visibilityChanged() override
    { if (!isShowing() && !finishPrimaryDrag()) return; juce::Slider::visibilityChanged(); refreshVisibility(); }
    void parentHierarchyChanged() override
    {
        if (!finishPrimaryDrag()) return;
        juce::Slider::parentHierarchyChanged();
        detachAncestors();
        for (auto* parent = getParentComponent(); parent; parent = parent->getParentComponent())
        { ancestors.push_back(parent); parent->addComponentListener(this); }
        refreshVisibility();
    }

protected:
    // Only the signal animation can bypass a cached face. Slider changes,
    // focus, edits and layout still use the normal component repaint path.
    virtual void repaintSignalLights(juce::Rectangle<int> area) { repaint(area); }

private:
    friend class RackView;
    void invalidateLocalStaticCache() { cacheDirty = true; repaint(); }
    bool splitsVerticalFader(const juce::LookAndFeel& theme, bool gainFader) const
    {
        return getSliderStyle() == LinearVertical && gainFader
            && typeid(theme) == typeid(hifi::LookAndFeel);
    }
    bool splitsMasterDial(const juce::LookAndFeel& theme) const
    {
        return isRotary() && getComponentID() == "monitor-master-gain"
            && typeid(theme) == typeid(hifi::LookAndFeel);
    }
    bool splitsPanelDial(const juce::LookAndFeel& theme) const
    {
        return isRotary() && getComponentID() != "monitor-master-gain" && !bool(getProperties()["auraNodeTrimDial"])
            && typeid(theme) == typeid(hifi::LookAndFeel);
    }
    void repaintInteraction()
    {
        // Known split instruments draw their pointer and focus outside the scale cache.
        const auto& theme = getLookAndFeel();
        if (!splitsVerticalFader(theme, bool(getProperties()["auraGainFader"]))
            && !splitsMasterDial(theme) && !splitsPanelDial(theme)) cacheDirty = true;
        repaint();
    }
    static bool primaryButton(juce::ModifierKeys mods) noexcept
    { return mods.isLeftButtonDown() && !mods.isMiddleButtonDown() && !mods.isPopupMenu(); }
    bool finishBaseDrag(const juce::MouseEvent& press)
    {
        // Disabled JUCE mouseUp skips cursor restoration. Do it for only the
        // accepted source before onDragEnd can reenter and start another drag.
        if (!isEnabled() && press.source.isUnboundedMouseMovementEnabled()) press.source.enableUnboundedMouseMovement(false);
        juce::Component::SafePointer<MeteredSlider> safe(this);
        juce::Slider::mouseUp(press); if (safe) safe->repaintInteraction();
        return safe != nullptr;
    }
    bool finishPrimaryDrag()
    {
        auto press = std::move(primaryPress); // Consume before synchronous callbacks.
        if (!press || primaryDownInFlight) return true;
        return finishBaseDrag(*press);
    }
    bool meterIsShowing() const
    {
        if (!juce::Slider::isShowing()) return false;
        auto visible = getLocalBounds();
        for (auto* component = static_cast<const juce::Component*>(this); component; component = component->getParentComponent())
        {
            // The ordinary rack uses integer translations. Clip as JUCE does
            // when repainting, without converting every ancestor to screen
            // coordinates. Retain screen bounds for transformed node views.
            if (component->isTransformed()) return meterScreenBoundsVisible();
            if (const auto* parent = component->getParentComponent(); parent && !visible.isEmpty())
                visible = visible.translated(component->getX(), component->getY()).getIntersection(parent->getLocalBounds());
        }
        return !visible.isEmpty();
    }
    bool meterScreenBoundsVisible() const
    {
        auto visible = getScreenBounds();
        for (auto* parent = getParentComponent(); parent && !visible.isEmpty(); parent = parent->getParentComponent())
            visible = visible.getIntersection(parent->getScreenBounds());
        return !visible.isEmpty();
    }
    static constexpr double snapshotExpiryMs = 350.0;
    struct VisibleState
    {
        float db, hold; bool available, subscale;
        bool operator==(const VisibleState&) const = default;
    };
    struct CacheKey
    {
        const juce::LookAndFeel* theme = nullptr;
        int width = 0, height = 0, style = 0;
        juce::Rectangle<int> sliderBounds;
        float scale = 1;
        float rotaryStart = 0, rotaryEnd = 0;
        double value = 0, minimum = 0, maximum = 0, interval = 0, skew = 1;
        double low = 0, high = 0;
        bool nodeDial=false, gainFader=false, scaleOnMetal=false, masterDial=false, separateVerticalFader=false;
        bool separateMasterDial = false, separatePanelDial = false, gainScaleRight = false;
        bool hovered = false, down = false, focused = false, focusedSelf = false, enabled = false, symmetric = false;
        std::array<juce::uint32, 7> colours{};
        bool operator==(const CacheKey&) const = default;
    };
public:
    // Only completed immutable fader tracks or full slider images are retained here. This
    // bounds pool ownership, independently of controls retaining an evicted image.
    class SharedPaintCache final
    {
    public:
        explicit SharedPaintCache(bool (*accepts)(const juce::LookAndFeel&)) : acceptsRenderer(accepts) {}
    private:
        friend class MeteredSlider;
        friend class RackView;
        struct Entry { CacheKey key; juce::Image image; size_t bytes; };
        static constexpr size_t maximumEntries = 8, maximumBytes = 4 * 1024 * 1024;
        bool prepare(const juce::LookAndFeel& theme)
        {
            if (!acceptsRenderer || !acceptsRenderer(theme)) return false;
            // Weak identity detects destroyed/recreated renderers even if an
            // allocator gives a new LookAndFeel the same address.
            if (renderer.get() != &theme)
            { invalidate(); renderer = const_cast<juce::LookAndFeel*>(&theme); }
            return true;
        }
        void invalidate() { entries.clear(); bytes = 0; ++revision; }
        juce::Image find(const CacheKey& key)
        {
            for (auto it = entries.begin(); it != entries.end(); ++it)
                if (it->key == key)
                {
                    auto image = it->image;
                    std::rotate(it, it + 1, entries.end()); // Most recently used last.
                    return image;
                }
            return {};
        }
        bool store(const CacheKey& key, const juce::Image& image)
        {
            if (!image.isValid()) return false;
            const auto amount = size_t(image.getWidth()) * size_t(image.getHeight()) * 4;
            if (amount > maximumBytes) return false;
            for (auto it = entries.begin(); it != entries.end();)
                if (it->key == key) { bytes -= it->bytes; it = entries.erase(it); }
                else ++it;
            while (!entries.empty() && (entries.size() >= maximumEntries || bytes + amount > maximumBytes))
            { bytes -= entries.front().bytes; entries.erase(entries.begin()); }
            entries.push_back({key, image, amount}); bytes += amount;
            return true;
        }
        bool (*acceptsRenderer)(const juce::LookAndFeel&);
        juce::WeakReference<juce::LookAndFeel> renderer;
        std::vector<Entry> entries;
        size_t bytes = 0;
        juce::uint64 revision = 1;
        JUCE_DECLARE_NON_COPYABLE(SharedPaintCache)
    };
private:
    static double clockNow() { return juce::Time::getMillisecondCounterHiRes(); }
    VisibleState visibleState() const
    {
        return {signalDb(), signalHoldDb(), signalAvailable(), envelope.subscale};
    }
    static SegmentLights segmentLights(const VisibleState& state) noexcept
    {
        if (!state.available) return {};
        constexpr float step = 60.f / float(meterSegmentCount);
        const float level = juce::jlimit(-60.f, 0.f, state.db);
        const float hold = juce::jlimit(-60.f, 0.f, state.hold);
        return {int((level + 60.f) / step),
            hold > -60.f ? juce::jlimit(0, meterSegmentCount - 1, juce::roundToInt((hold + 60.f) / step) - 1) : -1,
            true, state.db > 0.f || state.hold > 0.f, state.subscale};
    }
    juce::Rectangle<int> meterBounds()
    {
        if (!customMeterBounds.isEmpty()) return customMeterBounds.getIntersection(getLocalBounds());
        const auto body = getLookAndFeel().getSliderLayout(*this).sliderBounds;
        // Only the LED track changes. Preserve the static scale, cap and fascia
        // instead of damaging their full bounding box at every meter tick.
        if (isVertical()) return juce::Rectangle<int>(body.getCentreX() - 5, body.getY(), 10, body.getHeight())
            .getIntersection(getLocalBounds());
        if (isHorizontal()) return juce::Rectangle<int>(body.getX(), body.getCentreY() - 4, body.getWidth(), 8)
            .getIntersection(getLocalBounds());
        return body.getIntersection(getLocalBounds());
    }
    void repaintIfChanged(const VisibleState& before)
    {
        const auto after = visibleState();
        if (!compareSegmentLights)
        {
            if (before != after) repaintSignalLights(meterBounds());
            return;
        }
        const auto old = segmentLights(before), next = segmentLights(after);
        if (old == next) return;
        auto area = meterBounds();
        if (dialDamage && old.available && next.available && customMeterBounds.isEmpty()
            && !cacheDirty && cachedKey.separateMasterDial && splitsMasterDial(getLookAndFeel())
            && cachedKey.sliderBounds == area)
        {
            const auto angles = getRotaryParameters();
            if (cachedKey.rotaryStart == angles.startAngleRadians && cachedKey.rotaryEnd == angles.endAngleRadians)
            {
                auto dirty = dialDamage(area, angles, old, next);
                // JUCE's software image interpolator quantises each scanline
                // from its clipped X endpoints. Keep whole rows wherever a
                // resampled scale or turned aluminium cap could be touched.
                const float width = float(getWidth()) * cachedKey.scale;
                const float halfCap = .25f * float(juce::jmin(area.getWidth(), area.getHeight())) + 2.f;
                const auto cap = area.toFloat().withSizeKeepingCentre(2.f * halfCap, 2.f * halfCap);
                if (std::floor(width) != width || dirty.toFloat().intersects(cap))
                    dirty = area.withY(dirty.getY()).withHeight(dirty.getHeight());
                area = dirty;
            }
        }
        repaintSignalLights(area);
    }
    DialDamage dialDamage = nullptr;
    bool compareSegmentLights = false;
    void readSource(double now)
    {
        SignalReading value{-1.f};
        try { value = source(); } catch (...) { /* Treat failed observation as unavailable. */ }
        const bool waiting = providerPaused;
        providerPaused = !envelope.accept(value.display, now, hifi::subscaleSignal(value.raw));
        // An editor can appear just before its first block. Retry on the
        // next animation tick, then fall back to 10 Hz if it is still idle.
        earlyRetry = providerPaused && !waiting;
    }
    void reconcileTimer() { reconcileTimer(meterIsShowing()); }
    void reconcileTimer(bool showing)
    {
        if (!showing)
        {
            juce::Timer::stopTimer();
            providerPaused = earlyRetry = false;
            return;
        }
        const auto now = clockNow();
        if (source)
        {
            if (!providerPaused && !envelope.available) readSource(now);
        }
        else if (snapshotValid && now - snapshotAt <= snapshotExpiryMs)
        {
            if (!envelope.available) envelope.accept(snapshotPeak, now, snapshotSubscale);
        }
        else envelope.clear();
        if (envelope.available || source)
        {
            const int hz = envelope.available || (source && earlyRetry) ? 60 : 10;
            if (!juce::Timer::isTimerRunning() || juce::Timer::getTimerInterval()!=1000/hz) juce::Timer::startTimerHz(hz);
        }
        else juce::Timer::stopTimer();
    }
    void refreshVisibility()
    {
        bool showing = meterIsShowing();
        if (!showing && hasActivePrimaryDrag())
        {
            if (!finishPrimaryDrag()) return;
            showing = meterIsShowing();
        }
        const auto previous = visibleState();
        if (!showing) envelope.clear();
        reconcileTimer(showing); repaintIfChanged(previous);
    }
    void timerCallback() override
    {
        const auto previous = visibleState();
        const auto now = clockNow();
        const bool showing = meterIsShowing();
        if (!showing) envelope.clear();
        else if (source)
        {
            readSource(now);
            // An installed provider can synchronously affect the view; a
            // received peak snapshot below has no such callback.
            reconcileTimer();
            repaintIfChanged(previous);
            return;
        }
        else if (!snapshotValid || now - snapshotAt > snapshotExpiryMs) envelope.clear();
        else envelope.advance(now);
        reconcileTimer(showing); repaintIfChanged(previous);
    }
    CacheKey cacheKey(juce::Graphics& g)
    {
        CacheKey key;
        key.theme = &getLookAndFeel(); key.width = getWidth(); key.height = getHeight();
        key.style = int(getSliderStyle()); key.sliderBounds = getLookAndFeel().getSliderLayout(*this).sliderBounds;
        key.masterDial = getComponentID() == "monitor-master-gain";
        key.nodeDial=bool(getProperties()["auraNodeTrimDial"]); key.gainFader=bool(getProperties()["auraGainFader"]);
        key.scaleOnMetal=bool(getProperties()["auraGainScaleOnMetal"]);
        // Derived themes may override drawLinearSlider with different geometry.
        key.separateVerticalFader = splitsVerticalFader(*key.theme, key.gainFader);
        key.gainScaleRight = key.separateVerticalFader && bool(getProperties()["auraGainScaleRight"]);
        key.separateMasterDial = splitsMasterDial(*key.theme);
        key.separatePanelDial = splitsPanelDial(*key.theme);
        const auto scale = g.getInternalContext().getPhysicalPixelScaleFactor();
        key.scale = std::isfinite(scale) && scale > 0 ? scale : 1.0f;
        if (!key.separateVerticalFader && !key.separateMasterDial && !key.separatePanelDial)
        {
            key.value = getValue();
            key.hovered = isMouseOverOrDragging(); key.down = isMouseButtonDown();
            key.focused = hasKeyboardFocus(true); key.focusedSelf = hasKeyboardFocus(false);
        }
        key.minimum = getMinimum(); key.maximum = getMaximum();
        key.interval = getInterval(); key.skew = getSkewFactor(); key.symmetric = isSymmetricSkew();
        const auto rotary = getRotaryParameters();
        key.rotaryStart = rotary.startAngleRadians; key.rotaryEnd = rotary.endAngleRadians;
        if (isTwoValue() || isThreeValue()) { key.low = getMinValue(); key.high = getMaxValue(); }
        key.enabled = isEnabled();
        constexpr std::array<int, 7> ids{backgroundColourId, thumbColourId, trackColourId, rotarySliderFillColourId,
            rotarySliderOutlineColourId, textBoxTextColourId, textBoxBackgroundColourId};
        for (size_t i = 0; i < ids.size(); ++i) key.colours[i] = findColour(ids[i]).getARGB();
        return key;
    }
    void detachAncestors()
    {
        for (auto* parent : ancestors) parent->removeComponentListener(this);
        ancestors.clear();
    }
    void componentVisibilityChanged(juce::Component&) override { refreshVisibility(); }
    void componentMovedOrResized(juce::Component&, bool, bool) override { refreshVisibility(); }
    void componentParentHierarchyChanged(juce::Component&) override { parentHierarchyChanged(); }
    void componentBeingDeleted(juce::Component& component) override
    {
        ancestors.erase(std::remove(ancestors.begin(), ancestors.end(), &component), ancestors.end());
        juce::Timer::stopTimer(); envelope.clear();
    }
    std::unique_ptr<juce::MouseEvent> primaryPress;
    bool primaryDownInFlight = false;
    ControlLevelEnvelope envelope;
    SignalSource source;
    MeterPainter painter;
    std::vector<juce::Component*> ancestors;
    juce::Image background;
    std::weak_ptr<SharedPaintCache> sharedPaintCache;
    juce::uint64 cachedSharedRevision = 0;
    bool sharedReuseAllowed = false, backgroundShared = false;
    CacheKey cachedKey;
    juce::Rectangle<int> customMeterBounds;
    double snapshotAt = 0;
    float snapshotPeak = 0;
    bool snapshotValid = false, snapshotSubscale = false, providerPaused = false, earlyRetry = false, cacheDirty = true;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MeteredSlider)
};
}
