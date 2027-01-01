#pragma once
#include "HifiLookAndFeel.h"
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <utility>
namespace aura
{
// Keep finite out-of-range peaks distinct from digital silence. Round before
// applying the readout's range, so displayed zero has no spurious minus/plus.
inline juce::String monitorPeakText(float peak, bool current)
{
    if (!current || !std::isfinite(peak) || peak < 0) return "--";
    if (peak == 0) return "-inf";
    const double tenths = std::round(200.0 * std::log10(double(peak)));
    if (tenths < -999) return "<-99.9";
    if (tenths > 999) return ">99.9";
    return (tenths > 0 ? "+" : "") + juce::String(tenths == 0 ? 0.0 : tenths / 10, 1);
}

inline juce::Rectangle<float> monitorPeakRow(juce::Rectangle<int> box, bool output)
{
    const auto area = box.toFloat().reduced(8.0f, 6.0f);
    const auto gap = juce::jlimit(3.0f, 7.0f, area.getHeight() * .08f);
    const auto height = (area.getHeight() - gap) * .5f;
    return output ? area.withTop(area.getY() + height + gap) : area.withHeight(height);
}

struct MonitorPeakFace
{
    juce::Rectangle<float> window, screen;
};

inline MonitorPeakFace monitorPeakFace(juce::Rectangle<int> box, bool output)
{
    auto row = monitorPeakRow(box, output);
    const auto gap = juce::jlimit(3.0f, 7.0f, box.toFloat().reduced(8.0f, 6.0f).getHeight() * .08f);
    const auto screen = row.removeFromRight(juce::jlimit(56.0f, 68.0f, row.getWidth() * .12f));
    return {row.withTrimmedRight(gap), screen};
}

inline constexpr float monitorPeakScaleMin = -60.f, monitorPeakScaleMax = 3.f;

inline float monitorPeakNeedleTarget(float peak)
{
    // Let the mechanism settle below the first tick while the numeric
    // screen continues to report the full measured range.
    constexpr float rest = monitorPeakScaleMin - 6.f;
    return peak > 0 ? juce::jlimit(rest, monitorPeakScaleMax, 20.f * std::log10(peak)) : rest;
}

inline float monitorPeakScaleX(juce::Rectangle<float> scale, float db)
{
    const auto start = scale.getX() + 14.0f;
    const auto pixelsPerDb = (scale.getRight() - 8.0f - start) / (monitorPeakScaleMax - monitorPeakScaleMin);
    return start + (db - monitorPeakScaleMin) * pixelsPerDb;
}

struct MonitorPeakTrack
{
    explicit MonitorPeakTrack(juce::Rectangle<float> body)
        : numH(juce::jlimit(7.0f, 9.0f, body.getHeight() * .36f)), tickTop(body.getY() + numH),
          top(tickTop + tickH + 1.0f), bottom(body.getBottom()) {}
    static constexpr float tickH = 4.0f;
    float numH, tickTop, top, bottom;
};

// Build the artwork in software for consistent fine strokes. Direct2D
// otherwise converts the entire software bitmap on every draw (three
// times per glass pane, or once per meter on every needle update).
inline void retainMonitorArtwork(juce::Image& image)
{
   #if JUCE_WINDOWS
    if (auto native = juce::NativeImageType{}.convert(image); native.isValid())
        image = std::move(native);
   #else
    juce::ignoreUnused(image);
   #endif
}

struct MovingMonitorGlass
{
    // During resize only. End caps stay at native width. The stationary
    // instrument keeps the complete original two-times material render.
    static constexpr std::array<int, 10> heights{16, 20, 24, 28, 36, 48, 64, 88, 120, 168};
    std::array<juce::Image, heights.size()> panes;

    void draw(juce::Graphics& g, juce::Rectangle<float> r)
    {
        if (r.getWidth() < 32 || r.getHeight() < 13 || r.getHeight() > 220)
        {
            hifi::lacquerGlass(g, r);
            return;
        }
        const auto box = r.getSmallestIntegerContainer();
        if (!g.clipRegionIntersects(box)) return;
        size_t chosen = 0;
        while (chosen + 1 < panes.size() && r.getHeight() * 2.f > float(heights[chosen] + heights[chosen + 1]))
            ++chosen;
        auto& ink = panes[chosen];
        const int height = heights[chosen];
        constexpr int edge = 10;
        const int base = juce::jmax(128, height);
        if (!ink.isValid())
        {
            ink = juce::Image(juce::Image::ARGB, base * 2, height * 2, true, juce::SoftwareImageType{});
            if (!ink.isValid()) { hifi::lacquerGlass(g, r); return; }
            {
                juce::Graphics layer(ink);
                layer.addTransform(juce::AffineTransform::scale(2.f));
                hifi::lacquerGlass(layer, {0.f, 0.f, float(base), float(height)});
            }
            retainMonitorArtwork(ink);
        }
        const auto part = [&](int x, int end, int start, int span)
        {
            juce::Graphics::ScopedSaveState clip(g);
            if (!g.reduceClipRegion(x, box.getY(), end - x, box.getHeight())) return;
            // The meter windows have fractional edges at some scale factors.
            // Preserve those edges, but join slices at integral clip boundaries.
            const float left = juce::jmax(float(x), r.getX());
            const float sx = (juce::jmin(float(end), r.getRight()) - left) / float(span);
            g.setOpacity(1.f);
            g.drawImageTransformed(ink, juce::AffineTransform::scale(sx * .5f,
                r.getHeight() / float(height * 2)).translated(left - float(start) * sx, r.getY()));
        };
        const auto left = juce::roundToInt(r.getX()) + edge, right = juce::roundToInt(r.getRight()) - edge;
        part(box.getX(), left, 0, edge);
        part(left, right, edge, base - 2 * edge);
        part(right, box.getRight(), base - edge, edge);
    }
};

// Keep one sheet per meter. The lamp state and physical display density
// affect every printed mark. Moving the pointer does not change any of it.
struct MonitorPeakPaper
{
    juce::Image image;
    juce::Rectangle<float> window;
    float density = 0.f;
    hifi::Skin skin{};
    bool lit = false;
    bool resizing = false;

    template <typename Draw>
    void paint(juce::Graphics& g, juce::Rectangle<float> area, bool reading, Draw&& render)
    {
        // A paper scale made for one step of a window drag would be
        // discarded at the next. Draw the same dB marks at their new
        // coordinates without a round trip through a software bitmap.
        if (resizing) { juce::Graphics::ScopedSaveState save(g); render(g); return; }
        const auto scale = g.getInternalContext().getPhysicalPixelScaleFactor();
        if (!std::isfinite(scale) || scale < .5f || scale > 5.f) { render(g); return; }
        const auto pixels = (area * scale).getSmallestIntegerContainer();
        const auto finish = hifi::currentSkin();
        if (pixels.isEmpty() || pixels.getWidth() > 8192 || pixels.getHeight() > 512
            || pixels.getWidth() * pixels.getHeight() > 1024 * 1024)
        {
            render(g);
            return;
        }
        const auto toPixels = juce::AffineTransform::scale(scale).translated(-float(pixels.getX()), -float(pixels.getY()));
        if (!image.isValid() || density != scale || area != window || lit != reading || skin != finish)
        {
            image = juce::Image(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, juce::SoftwareImageType{});
            if (!image.isValid()) { render(g); return; }
            {
                juce::Graphics ink(image);
                ink.addTransform(toPixels);
                render(ink);
            }
            retainMonitorArtwork(image);
            window = area;
            density = scale;
            lit = reading;
            skin = finish;
        }
        g.drawImageTransformed(image, toPixels.inverted(), false);
    }
};

inline juce::Rectangle<int> monitorPeakNeedleDamage(juce::Rectangle<int> box, bool output, float db)
{
    if (!std::isfinite(db) || db < monitorPeakScaleMin) return {};
    const auto paper = monitorPeakFace(box, output).window.reduced(3.5f);
    const auto scale = paper.reduced(6.0f, 1.5f).withTrimmedLeft(54.0f);
    const auto x = monitorPeakScaleX(scale, juce::jmin(monitorPeakScaleMax, db));
    // The tip starts .4 above the track. Keep its antialiasing margin,
    // the entire light guide and the shadow down to the paper edge.
    const MonitorPeakTrack track(scale);
    const float top = track.bottom - track.top >= 4.f ? track.top - 2.f : paper.getY();
    return juce::Rectangle<float>{x - 3.5f, top, 7.f, paper.getBottom() - top}.getSmallestIntegerContainer();
}

inline juce::Rectangle<int> monitorPeakTravelDamage(juce::Rectangle<int> box, bool output, float from, float to)
{
    // The light strip ends at the pointer. Crossing the floor also changes
    // the span from the first graduation to the last visible position.
    if (from < monitorPeakScaleMin && to < monitorPeakScaleMin) return {};
    return monitorPeakNeedleDamage(box, output, juce::jmax(from, monitorPeakScaleMin))
        .getUnion(monitorPeakNeedleDamage(box, output, juce::jmax(to, monitorPeakScaleMin)));
}

// MONITOR meter bridge: INPUT above OUTPUT, two edgewise peak meters. Each has a lit window
// with a printed PEAK dBFS scale (pointer in its own track below the numerals) and an exact
// numeric screen. Values are the worker's aggregate stereo sample peaks (not L/R, not VU,
// RMS or true-peak). Screens and the default pointer use the exact peak; the live component
// may pass a cosmetic pointer position. Without a current snapshot the lamp is off, no
// pointer is drawn and the screens read "--".
inline void monitorPeakBridge(juce::Graphics& g, juce::Rectangle<int> box,
                              float inputPeak, float outputPeak, bool live,
                              float inputNeedleDb = std::numeric_limits<float>::quiet_NaN(),
                              float outputNeedleDb = std::numeric_limits<float>::quiet_NaN(),
                              std::array<MonitorPeakPaper, 2>* surfaces = nullptr,
                              MovingMonitorGlass* movingGlass = nullptr,
                              std::array<MonitorPeakPaper, 2>* readoutGlass = nullptr)
{
    using namespace hifi;
    const juce::Colour over(0xffe59480), needleRed(0xffb23a22), printInk(0xff2a2218), redZone(0xffa4422e);

    const auto bezel = [movingGlass](juce::Graphics& surface, juce::Rectangle<float> area)
    {
        if (movingGlass) movingGlass->draw(surface, area);
        else hifi::lacquerGlass(surface, area);
    };

    const auto meter = [&](bool output, const char* name, float peak, float needleDb)
    {
        const bool reading = live && std::isfinite(peak) && peak >= 0;
        const bool audible = reading && peak > 0.0f;
        const auto [window, screen] = monitorPeakFace(box, output);
        if (g.clipRegionIntersects(window.getSmallestIntegerContainer()))
        {
            const auto paper = window.reduced(3.5f);
            auto body = paper.reduced(6.0f, 1.5f);
            auto nameArea = body.removeFromLeft(54.0f);
            const MonitorPeakTrack track(body);
            const float numH = track.numH, tickH = track.tickH, tickTop = track.tickTop;
            const float trackTop = track.top, trackBottom = track.bottom;
            const float x0 = body.getX() + 14.0f, x1 = body.getRight() - 8.0f, ppd = (x1 - x0) / (monitorPeakScaleMax - monitorPeakScaleMin);
            const auto xAt = [&](float d) { return monitorPeakScaleX(body, d); };
            MonitorPeakPaper fallback;
            auto& face = surfaces ? (*surfaces)[output ? 1 : 0] : fallback;
            face.paint(g, window, reading, [&](juce::Graphics& p)
            {
                bezel(p, window);
                juce::Graphics::ScopedSaveState saved(p);
                p.reduceClipRegion(paper.getSmallestIntegerContainer());
                // Printed paper remains legible in room light when its lamp is off.
                const auto edge = reading ? juce::Colour(0xffb5a47e) : juce::Colour(0xff827b6b), centre = reading ? juce::Colour(0xffe7dcba) : juce::Colour(0xffb4aa93);
                juce::ColourGradient lamp(edge, paper.getX(), 0.0f, edge, paper.getRight(), 0.0f, false); lamp.addColour(.5, centre);
                p.setGradientFill(lamp); p.fillRect(paper);
                p.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.30f), 0.0f, paper.getY(), juce::Colours::transparentBlack, 0.0f, paper.getY() + 6.0f, false));
                p.fillRect(paper.withHeight(6.0f));

                const auto print = printInk.withAlpha(reading ? .85f : .8f);
                p.setColour(print); p.setFont(juce::Font(juce::FontOptions(9.0f, juce::Font::bold)));
                p.drawText(name, nameArea.removeFromTop(nameArea.getHeight() * .55f).toNearestInt(), juce::Justification::centredLeft, false);
                p.setFont(juce::Font(juce::FontOptions(7.5f))); p.setColour(print.withMultipliedAlpha(.8f));
                p.drawText("PEAK dBFS", nameArea.toNearestInt(), juce::Justification::centredLeft, false);
                p.setColour(print.withAlpha(.22f)); p.fillRect(body.getX() - 3.0f, paper.getY() + 3.0f, 1.0f, paper.getHeight() - 6.0f);
                // Printed baseline; the span above 0 dBFS is a red band.
                p.setColour(print.withAlpha(.6f)); p.fillRect(x0, tickTop + tickH - .5f, xAt(0.0f) - x0, 1.0f);
                p.setColour(redZone.withAlpha(reading ? .9f : .45f)); p.fillRect(xAt(0.0f), tickTop + tickH - 1.5f, x1 - xAt(0.0f), 2.5f);
                p.setFont(juce::Font(juce::FontOptions(8.0f)));
                for (const int d : {-60, -48, -36, -24, -12, -6, 0})
                {
                    const float x = xAt(float(d));
                    const auto c = d == 0 ? redZone.withAlpha(reading ? .95f : .5f) : print;
                    p.setColour(c); p.fillRect(x - .5f, tickTop + .5f, 1.0f, tickH);
                    if (d != -6 || ppd * 6.0f >= 20.0f)
                    {
                        const auto label = juce::Rectangle<float>(x - 12.0f, body.getY(), 24.0f, numH).toNearestInt();
                        p.drawText(juce::String(d), label, juce::Justification::centred, false);
                    }
                }
                p.setColour(print.withAlpha(.7f));
                for (const int d : {-54, -42, -30, -18, -9, -3, 3})
                    p.fillRect(xAt(float(d)) - .4f, tickTop + tickH * .45f, .8f, tickH * .55f);
            });
            juce::Graphics::ScopedSaveState saved(g);
            g.reduceClipRegion(paper.getSmallestIntegerContainer());
            const float nd = std::isfinite(needleDb) ? needleDb : reading ? monitorPeakNeedleTarget(peak) : monitorPeakScaleMin - 1.f;
            const auto travel = trackBottom - trackTop;
            if (travel >= 4.f && x1 > x0)
            {
                // An inset light guide shares the needle's printed scale. Its
                // colours stay anchored to dB positions as the pointer moves.
                const auto height = juce::jlimit(3.f, 6.f, travel * .6f);
                const auto y = trackTop + (travel - height) * .5f;
                g.setColour(juce::Colour(0xff473f31));
                g.fillRect(x0, y, x1 - x0, height);
                g.setColour(juce::Colours::black.withAlpha(.35f));
                g.fillRect(x0, y, x1 - x0, 1.f);
                g.setColour(juce::Colours::white.withAlpha(.38f));
                g.fillRect(x0, y + height, x1 - x0, .7f);
                if (reading && nd > monitorPeakScaleMin)
                {
                    const auto end = xAt(juce::jmin(nd, monitorPeakScaleMax));
                    const auto light = [&](float low, float high, juce::Colour colour)
                    {
                        const auto left = xAt(low);
                        const auto width = juce::jmin(end, xAt(high)) - left;
                        if (width <= 0.f) return;
                        g.setColour(colour);
                        g.fillRect(left, y + .65f, width, height - 1.3f);
                        g.setColour(colour.brighter(.65f));
                        g.fillRect(left, y + height * .35f, width, .85f);
                    };
                    light(monitorPeakScaleMin, -12.f, juce::Colour(0xff55be98));
                    light(-12.f, 0.f, juce::Colour(0xffefab48));
                    light(0.f, monitorPeakScaleMax, juce::Colour(0xffff5238));
                }
                g.setColour(juce::Colour(0xff2e291f).withAlpha(.62f));
                for (int d = -57; d <= 0; d += 3)
                    g.fillRect(xAt(float(d)) - .5f, y, 1.f, height);
            }
            if (reading && nd >= monitorPeakScaleMin)
            {
                const float x = xAt(juce::jmin(monitorPeakScaleMax, nd));
                g.setColour(juce::Colours::black.withAlpha(.28f)); g.fillRect(x + .7f, trackTop + 1.0f, 1.8f, trackBottom - trackTop);
                g.setColour(juce::Colour(0xfff5ebcf)); g.fillRect(x - 1.35f, trackTop, 2.7f, travel);
                g.setColour(needleRed); g.fillRect(x - .8f, trackTop, 1.6f, travel);
                juce::Path tip;
                tip.addTriangle(x, trackTop - .4f, x - 2.0f, trackTop + 3.0f, x + 2.0f, trackTop + 3.0f);
                g.fillPath(tip);
                g.setColour(juce::Colours::white.withAlpha(.3f)); g.fillRect(x - .8f, trackTop, .6f, trackBottom - trackTop);
            }
            // Cover glass: a soft reflection over the upper half.
            g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(reading ? .10f : .05f), 0.0f, paper.getY(), juce::Colours::white.withAlpha(0.0f), 0.0f, paper.getCentreY(), false));
            g.fillRect(paper.withHeight(paper.getHeight() * .5f));
        }
        if (g.clipRegionIntersects(screen.getSmallestIntegerContainer()))
        {
            // The black bezel is independent of both the signal and its
            // readout. Retain the glass only, never a number or lamp.
            if (reading && !movingGlass && readoutGlass)
            {
                juce::Graphics::ScopedSaveState saved(g);
                g.setOpacity(1.f);
                (*readoutGlass)[output ? 1 : 0].paint(g, screen, false,
                    [&](juce::Graphics& ink) { bezel(ink, screen); });
            }
            else
                bezel(g, screen);
            const bool subscale = reading && subscaleSignal(peak);
            if (subscale)
            {
                // A lamp on the numeric screen never implies a reading on the paper scale.
                const float height = juce::jmin(11.f, screen.getHeight() - 7.f);
                screenBar(g, {screen.getX() + 3.5f, screen.getCentreY() - height * .5f, 2.f, height}, subscaleInk());
            }
            // Keep new numeric glyphs and their halos off the GPU readback path.
            screenText(g, monitorPeakText(peak, live), screen.reduced(7.0f, 2.0f).toNearestInt(), 13.0f,
                       !reading ? muted.withAlpha(.45f) : peak > 1.0f ? over : subscale ? subscaleInk() : audible ? copper : muted,
                       juce::Justification::centredRight, 1, true);
        }
    };

    meter(false, "INPUT", inputPeak, inputNeedleDb);
    meter(true, "OUTPUT", outputPeak, outputNeedleDb);
}

class MonitorPeakDisplay final : public juce::Component, public juce::SettableTooltipClient, private juce::Timer
{
public:
    MonitorPeakDisplay()
    {
        setComponentID("monitor-peak-display"); setTitle(juce::String::fromUTF8("输入与图输出峰值"));
        setTooltip(juce::String::fromUTF8("数字显示最近一块的双声道采样峰值，指针缓慢回落。\nOUTPUT 在主音量之后、保护限幅之前。青蓝灯表示有信号但峰值低于 −60 dBFS。\n−inf 表示静音，-- 表示暂无读数。"));
    }
    ~MonitorPeakDisplay() override { stopTimer(); display.reset(); }
    void setResizing(MovingMonitorGlass* glass)
    {
        for (auto& paper : printedFaces) paper.resizing = glass != nullptr;
        movingGlass = glass;
    }
    void setPeakDetails(std::function<void()> open)
    {
        showDetails = std::move(open);
        setWantsKeyboardFocus(bool(showDetails));
        setMouseCursor(showDetails ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
        invalidateAccessibilityHandler();
    }
    void mouseUp(const juce::MouseEvent& e) override
    {
        if (e.mods.isLeftButtonDown() && e.mouseWasClicked() && getLocalBounds().contains(e.getPosition()))
            openDetails();
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (showDetails && (key == juce::KeyPress::returnKey || key == juce::KeyPress::spaceKey))
        {
            openDetails();
            return true;
        }
        return false;
    }
    void focusGained(FocusChangeType) override { repaint(); }
    void focusLost(FocusChangeType) override { repaint(); }
    juce::String getText() const
    {
        return juce::String::fromUTF8("输入峰值 ") + inputMeter.text
            + juce::String::fromUTF8(" dBFS；图输出峰值 ") + outputMeter.text + " dBFS";
    }
    void update(float input, float output, bool available)
    {
        update(input, output, available, input, output);
    }
    void update(float input, float output, bool available, float inputEnvelope, float outputEnvelope)
    {
        if (!available && !current) return;
        // A steady signal does not need a new paint. Any moving needle
        // already follows the current target on display refresh.
        if (available && current && input == inputMeter.peak && output == outputMeter.peak
            && inputEnvelope == inputMeter.envelope && outputEnvelope == outputMeter.envelope) return;
        const bool visible = isShowing();
        updateMeter(inputMeter, input, inputEnvelope, available, false, visible);
        updateMeter(outputMeter, output, outputEnvelope, available, true, visible);
        current = available;
        if (!visible || !moving()) { releaseMotion(); return; }
        if (isTimerRunning()) return;
        lastTick = juce::Time::getMillisecondCounterHiRes();
        if (!hifi::ControlMotion::allowed()) { advanceNeedles(lastTick, true); return; }
        // One subscription for the pair. No new audio reads, route calls or
        // allocations per frame. A timer covers missed display notifications.
        lastDisplay = 0.;
        startTimerHz(60);
        display.emplace(this, [this]
        {
            if (!moving() || !isShowing()) return;
            const juce::ScopedValueSetter<bool> guard(onDisplay, true);
            lastDisplay = juce::Time::getMillisecondCounterHiRes();
            if (lastDisplay - lastTick >= 3.) advanceNeedles(lastDisplay, false);
        });
    }
    void paint(juce::Graphics& g) override
    {
        monitorPeakBridge(g, getLocalBounds(), inputMeter.peak, outputMeter.peak, current, inputMeter.shown, outputMeter.shown,
                          &printedFaces, movingGlass, &readoutGlass);
        if (!showDetails) return;
        if (hasKeyboardFocus(false))
        {
            g.setColour(hifi::copper);
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(2.f), 4.f, 1.4f);
        }
        const auto paper = monitorPeakFace(getLocalBounds(), true).window.reduced(3.5f);
        if (paper.getHeight() >= 17.f)
        {
            const auto x = paper.getX() + 47.f, y = paper.getY() + paper.getHeight() * .3f;
            if (!g.clipRegionIntersects(juce::Rectangle<float>(x - 1.f, y - 3.f, 8.f, 6.f).getSmallestIntegerContainer())) return;
            g.setColour(juce::Colour(0xff493624));
            g.drawLine(x, y - 1.5f, x + 3.f, y + 1.5f, 1.2f);
            g.drawLine(x + 3.f, y + 1.5f, x + 6.f, y - 1.5f, 1.2f);
        }
    }
private:
    std::function<void()> showDetails;
    void openDetails()
    {
        if (isEnabled() && isShowing() && showDetails && !isCurrentlyBlockedByAnotherModalComponent()) showDetails();
    }
    friend juce::var runWorkspaceNativeWorkflow(const juce::File&);
    std::array<MonitorPeakPaper, 2> printedFaces, readoutGlass;
    MovingMonitorGlass* movingGlass = nullptr; // Borrowed only while the surrounding cabinet moves.
    struct Meter
    {
        float peak = 0, envelope = 0;
        float target = std::numeric_limits<float>::quiet_NaN(), shown = target;
        juce::String text = "--";
    };
    struct AccessibleReading final : juce::AccessibilityTextValueInterface
    {
        explicit AccessibleReading(const MonitorPeakDisplay& display) : meter(display) {}
        bool isReadOnly() const override { return true; }
        juce::String getCurrentValueAsString() const override { return meter.getText(); }
        void setValueAsString(const juce::String&) override {}
        const MonitorPeakDisplay& meter;
    };
    struct AccessibleDisplay final : juce::AccessibilityHandler
    {
        explicit AccessibleDisplay(MonitorPeakDisplay& display)
            : AccessibilityHandler(display, display.showDetails ? juce::AccessibilityRole::button : juce::AccessibilityRole::label,
                display.showDetails ? juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press,
                    [&display] { display.openDetails(); }) : juce::AccessibilityActions{},
                {std::make_unique<AccessibleReading>(display)}), meter(display) {}
        juce::String getTitle() const override { return meter.showDetails ? juce::String::fromUTF8("查看送出峰值") : meter.getText(); }
        juce::String getHelp() const override { return meter.getTooltip(); }
        MonitorPeakDisplay& meter;
    };
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<AccessibleDisplay>(*this);
    }
    void updateMeter(Meter& meter, float peak, float envelope, bool available, bool output, bool visible)
    {
        const auto oldShown = meter.shown;
        const bool oldLamp = !std::isnan(meter.target);
        const bool inkChanged = (meter.peak > 1.f) != (peak > 1.f)
            || hifi::subscaleSignal(meter.peak) != hifi::subscaleSignal(peak);
        const auto text = available == current && peak == meter.peak ? meter.text : monitorPeakText(peak, available);
        const bool textChanged = text != meter.text;
        meter.peak = peak;
        meter.envelope = envelope;
        meter.text = text;
        // The two values are published independently. Never hide an invalid
        // or zero sample reading behind a still-decaying display envelope.
        meter.target = needleTarget(peak, available);
        if (std::isfinite(meter.target) && std::isfinite(envelope) && envelope > peak)
            meter.target = monitorPeakNeedleTarget(envelope);
        const bool lamp = !std::isnan(meter.target);
        // The pointer snaps onto the first valid reading and otherwise follows with inertia.
        if (!visible || !lamp || std::isnan(oldShown) || belowPrintedScale(oldShown, meter.target))
            meter.shown = meter.target;
        if (oldLamp != lamp)
            repaint(monitorPeakRow(getLocalBounds(), output).getSmallestIntegerContainer());
        else if (textChanged || (lamp && inkChanged))
            repaint(monitorPeakFace(getLocalBounds(), output).screen.getSmallestIntegerContainer());
    }
    void visibilityChanged() override
    {
        if (!isShowing()) { releaseMotion(); inputMeter.shown = inputMeter.target; outputMeter.shown = outputMeter.target; }
    }
    static float needleTarget(float peak, bool ok)
    {
        if (!ok || !std::isfinite(peak) || peak < 0) return std::numeric_limits<float>::quiet_NaN();
        return monitorPeakNeedleTarget(peak);
    }
    static bool belowPrintedScale(float shown, float target) noexcept
    {
        return shown < monitorPeakScaleMin && target < monitorPeakScaleMin;
    }
    static void follow(float& shown, float target, float dt)
    {
        if (std::isnan(target) || std::isnan(shown)) { shown = target; return; }
        const float diff = target - shown;
        if (std::abs(diff) < .05f) { shown = target; return; }
        shown += diff * (1.0f - std::exp(-dt / (diff > 0 ? .045f : .28f)));
        // The red pointer is already outside the printed scale. Finish the
        // invisible tail now, after invalidating its last visible position.
        if (belowPrintedScale(shown, target)) shown = target;
    }
    bool moving() const
    {
        const auto unsettled = [](const Meter& meter) { return !std::isnan(meter.target) && meter.shown != meter.target; };
        return unsettled(inputMeter) || unsettled(outputMeter);
    }
    void releaseMotion()
    {
        // Never destroy the registration from inside its own callback.
        if (onDisplay) return;
        stopTimer();
        display.reset();
    }
    void timerCallback() override
    {
        if (!isShowing()) { visibilityChanged(); return; }
        const auto now = juce::Time::getMillisecondCounterHiRes();
        if (moving() && now - lastDisplay >= 45.) advanceNeedles(now, false);
        if (!moving()) releaseMotion();
    }
    void advanceNeedles(double now, bool snap)
    {
        const auto dt = float(juce::jlimit(0., .1, (now - lastTick) * .001));
        lastTick = now;
        const auto advance = [&](bool output, float& shown, float target)
        {
            if (std::isnan(target) || shown == target) return;
            const auto previous = shown;
            if (snap) shown = target;
            else follow(shown, target, dt);
            if (shown == previous) return;
            const auto damage = monitorPeakTravelDamage(getLocalBounds(), output, previous, shown);
            if (!damage.isEmpty()) repaint(damage);
        };
        advance(false, inputMeter.shown, inputMeter.target);
        advance(true, outputMeter.shown, outputMeter.target);
    }
    Meter inputMeter, outputMeter;
    std::optional<juce::VBlankAttachment> display;
    double lastTick = 0, lastDisplay = 0;
    bool current = false, onDisplay = false;
};

}
