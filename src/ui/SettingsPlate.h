#pragma once
#include "HifiLookAndFeel.h"
#include "SurfacePixels.h"
#include <cmath>

namespace aura::hifi
{
// Fixed positions in the 720-high listening chassis. On the device page
// the route is the first control. Elsewhere its status and any urgent
// action stay beside Power, leaving the top of the page for the task.
struct SettingsBands
{
    static constexpr int tabY = 98, tabHeight = 34, trackY = tabY + tabHeight + 1;
    bool devices;
    int routeTop() const noexcept { return devices ? 154 : 516; }
    int routeHeight() const noexcept { return devices ? 110 : 80; }
    int actionY() const noexcept { return routeTop() + routeHeight() - 34; }
    int stateY(bool actions) const noexcept { return routeTop() + (devices || actions ? 8 : 28); }
    juce::Range<int> endpoints(bool tall) const noexcept
    {
        const int y = routeTop() + (tall ? 44 : 34);
        return {y, y + (tall ? 46 : 36)};
    }
};

inline void drawCabinetSheet(juce::Graphics& g, juce::Rectangle<int> box, juce::Rectangle<int> bounds,
                             const juce::Image& metal, float density, int edge)
{
    juce::Graphics::ScopedSaveState save(g);
    g.setOpacity(1.f);
    if (box == bounds || bounds.getWidth() <= edge * 2 || box.getWidth() <= edge * 2)
        return g.drawImageTransformed(metal, juce::AffineTransform::scale(1.f / density));

    // Stretch only the unmarked middle during a drag. Both shoulders
    // and mounting ears stay locked to the window edges.
    const auto sy = float(box.getHeight()) / float(bounds.getHeight());
    const auto slice = [&](int left, int width, int source, int span)
    {
        juce::Graphics::ScopedSaveState clip(g);
        if (!g.reduceClipRegion(left, 0, width, box.getHeight())) return;
        const auto sx = float(width) / float(span);
        g.drawImageTransformed(metal, juce::AffineTransform::scale(sx / density, sy / density)
                              .translated(float(left) - float(source) * sx, 0.f));
    };
    slice(0, edge, 0, edge);
    slice(edge, box.getWidth() - edge * 2, edge, bounds.getWidth() - edge * 2);
    slice(box.getWidth() - edge, edge, bounds.getWidth() - edge, edge);
}

// A single blank for every settings page. Keep a bounded decorative
// texture even at 4K and draw the names, glass and lamps at device scale.
struct SettingsPlate
{
    using Box = juce::Rectangle<int>;
    Box bounds;

    template<class Draw>
    void paint(juce::Graphics& g, Box box, bool resizing, Draw draw)
    {
        auto& context = g.getInternalContext();
        const auto direct = [&] { g.fillAll(base); draw(g); };
        const auto dpi = context.getPhysicalPixelScaleFactor();
        const auto type = context.getPreferredImageTypeForTemporaryImages();
        if (!type || context.isVectorDevice() || !std::isfinite(dpi) || dpi <= 0 || box.isEmpty())
            return direct();

        if (!surfaceReady(metal) || skin != currentSkin() || backend != type->getTypeID()
            || deviceScale != dpi || (!resizing && box != bounds))
        {
            metal = {};
            bounds = {};
            density = juce::jmin(dpi, float(std::sqrt(4000000. / (double(box.getWidth()) * box.getHeight()))));
            const auto pixels = (box.toFloat() * density).getSmallestIntegerContainer();
            auto sheet = paintCabinetSheet(pixels, *type, base, density, draw);
            if (!sheet.isValid()) return direct();
            metal = std::move(sheet);
            bounds = box;
            deviceScale = dpi;
            skin = currentSkin();
            backend = type->getTypeID();
        }

        drawCabinetSheet(g, box, bounds, metal, density, 84);
    }

private:
    juce::Image metal;
    Skin skin{};
    int backend = 0;
    float density = 1.f, deviceScale = 0.f;
};

// The engraved slot is below the three real, stationary keys. Only the
// copper insert travels. It neither receives clicks nor delays selection.
inline void paintSectionTravel(juce::Graphics& g, juce::Rectangle<int> track, int keyWidth, ControlMotion::Pose pose)
{
    if (track.getHeight() < 6 || keyWidth < 20) return;
    juce::Graphics::ScopedSaveState save(g);
    g.reduceClipRegion(track);
    const auto mid = float(track.getCentreY());
    auto bed = track.toFloat().withHeight(3.f).withY(mid - 1.5f);
    g.setColour(juce::Colours::white.withAlpha(.52f));
    g.fillRoundedRectangle(bed.translated(0, 1), 1.5f);
    g.setColour(juce::Colour(0xff363632));
    g.fillRoundedRectangle(bed, 1.5f);
    const auto stride = (bed.getWidth() - float(keyWidth - 8)) * .5f;
    const auto centre = bed.getCentreX() + ((pose.position + pose.trailing) * .5f - 1.f) * stride;
    const auto width = keyWidth * .6f + std::abs(pose.position - pose.trailing) * stride;
    const auto light = bed.withSizeKeepingCentre(width, 2.f).withCentre({ centre, mid });
    const auto warmth = copper.brighter(.35f);
    g.setColour(warmth.withAlpha(.23f)); g.fillRoundedRectangle(light.expanded(2), 2.5f);
    g.setColour(warmth); g.fillRoundedRectangle(light, 1.f);
    g.setColour(ink.withAlpha(.72f)); g.fillRect(light.reduced(1.f, .5f));
}
}
