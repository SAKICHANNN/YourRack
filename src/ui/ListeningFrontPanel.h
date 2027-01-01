#pragma once
#include "Branding.h"
#include "ChassisGlass.h"
#include "HifiLookAndFeel.h"
#include "SurfacePixels.h"

namespace aura
{
// A display that opens its own device page. Keyboard, pointer and touch
// activate the same native button. It never owns a playback command.
class ListeningDeviceKey final : public juce::TextButton
{
public:
    void setDeviceSetup(bool sameAsSetup)
    {
        if (setup == sameAsSetup) return;
        setup = sameAsSetup;
        // Only the dedicated setup key needs a tab stop during first use.
        // The name still responds to a tap and can never switch power.
        setWantsKeyboardFocus(!setup);
        repaint();
    }
    void paintButton(juce::Graphics& g, bool over, bool down) override
    {
        const auto area = getLocalBounds();
        const bool focus = isEnabled() && hasKeyboardFocus(false);
        const auto pose = hifi::controlPose(*this, over || focus, down);
        const auto hot = focus ? 1.f : pose.light;
        if (hot > 0.f || pose.press > 0.f)
        {
            g.setColour(hifi::copper.withAlpha(.08f * hot + .10f * pose.press));
            g.fillRoundedRectangle(area.reduced(0, 1).toFloat(), 4.f);
            if (focus)
            {
                g.setColour(hifi::copper.withAlpha(.85f));
                g.drawRoundedRectangle(area.reduced(1).toFloat(), 4.f, 1.f);
            }
        }
        const auto text = getButtonText() + (isEnabled() && !setup ? juce::String::fromUTF8("   ›") : juce::String());
        const auto travel = area.reduced(4, 0).translated(juce::roundToInt(3.f * hot), juce::roundToInt(pose.press));
        hifi::screenText(g, text, travel, 22.f, juce::Colour(0xfff0dcae).interpolatedWith(hifi::copper, hot),
                         juce::Justification::centredLeft, 2);
    }
private:
    bool setup = false;
};

// A single integrated amplifier face. The transport, rack and monitor here are
// the same controls as on the expanded desk, with one source of audio state.
struct ListeningFrontPanel
{
    using Box = juce::Rectangle<int>;
    Box frame, glass, brand, status, device, actions, safety,
        programme, preset, meter, mute, reference, gain, gainValue, monitorCaption, meterCaption;

    Box draftSave() const noexcept
    {
        return programme.withSizeKeepingCentre(136, 42).withRightX(programme.getRight());
    }

    ListeningFrontPanel(int w, int h)
    {
        const int edge = juce::jlimit(28, 70, w / 26);
        const int head = juce::jlimit(68, 88, h / 9);
        frame = {edge, head, w - 2 * edge, h - head - 30};
        const int lip = juce::jlimit(49, 72, w / 20);
        const int margin = edge + lip;
        // The home face shares the fixed rail of the full desk. Keep the
        // mark between the left-hand transport and the settings/help keys.
        const int wordmark = juce::jlimit(0, 200, w - 560);
        brand = {(w - wordmark) / 2, 22, wordmark, 40};

        const int monitorH = juce::jlimit(188, 340, frame.getHeight() * 43 / 100);
        glass = {margin, head + 22, w - 2 * margin, frame.getHeight() - monitorH - 22};
        const int inset = juce::jlimit(20, 34, glass.getWidth() / 34);
        auto interior = glass.reduced(inset, 12);
        const int routeW = juce::jmax(420, interior.getWidth() * 69 / 100);
        auto fx = interior.removeFromBottom(88);
        preset = fx.removeFromRight(110).withSizeKeepingCentre(110, 36);
        programme = fx.withTrimmedRight(18);
        interior.removeFromBottom(12);
        safety = interior.removeFromBottom(30);
        const int spacing = juce::jlimit(3, 16, (interior.getHeight() - 106) / 4);
        interior.removeFromBottom(spacing);
        actions = interior.removeFromBottom(46);
        const int offset = juce::jmax(0, (interior.getHeight() - 62) / 2);
        status = {interior.getX(), interior.getY() + offset, routeW, 22};
        device = {interior.getX(), status.getBottom() + 1, routeW, 35};

        auto amp = Box(margin, glass.getBottom(), glass.getWidth(), monitorH);
        auto volume = amp.removeFromRight(juce::jlimit(244, 374, amp.getWidth() * 32 / 100));
        const int diameter = juce::jlimit(128, 260, monitorH - 64);
        gain = volume.withSizeKeepingCentre(diameter, diameter).translated(0, -6);
        gainValue = Box(volume.getCentreX() - 76, gain.getBottom() + 1, 152, 26);
        monitorCaption = Box(volume.getX(), volume.getY() + 5, volume.getWidth(), 20);
        auto bridge = amp.reduced(10, 0).withTrimmedRight(16);
        const int meterH = juce::jlimit(76, 132, monitorH * 43 / 100);
        meter = bridge.withSizeKeepingCentre(bridge.getWidth(), meterH).translated(0, -13);
        meterCaption = bridge.withY(meter.getY() - 28).withHeight(20);
        const int y = meter.getBottom() + juce::jlimit(9, 20, monitorH / 16);
        mute = {meter.getX(), y, 154, 42};
        reference = {meter.getRight() - 166, y, 166, 42};
    }

    void paintMetal(juce::Graphics& g, Box bounds) const
    {
        hifi::chassis(g, bounds.reduced(9));
        const int rail = juce::jmax(10, frame.getX() - 20);
        hifi::cabinetSide(g, {20, frame.getY(), rail, frame.getHeight()});
        hifi::cabinetSide(g, {frame.getRight(), frame.getY(), rail, frame.getHeight()});
        hifi::machineShell(g, frame, hifi::MachineFinish::champagne, float(frame.getHeight()));

        hifi::inset(g, glass.expanded(3));
        const auto pane = glass.toFloat();
        g.setColour(juce::Colour(0xff060809)); g.fillRoundedRectangle(pane, 4.f);
        // Aim both tube envelopes into the unlettered part of the window.
        // One scale for both axes keeps the glass round at wide aspect ratios.
        const auto stage = glass.withTrimmedLeft(glass.getWidth() * 45 / 100);
        const float zoom = juce::jmax(float(stage.getWidth()) / 980.f, float(glass.getHeight()) / 640.f);
        const juce::Point<float> focus{765.f - pane.getWidth() * .08f / zoom, 580.f + pane.getHeight() * .17f / zoom};
        hifi::smokedInterior(g, stage, focus, zoom, .36f);
        juce::ColourGradient shade(juce::Colour(0xfa090b0b), pane.getX(), 0.f,
                                   juce::Colour(0x10070706), pane.getRight(), 0.f, false);
        shade.addColour(.46, juce::Colour(0xff0b0d0d));
        shade.addColour(.69, juce::Colour(0x9c090a0b));
        shade.addColour(.87, juce::Colour(0x11090908));
        g.setGradientFill(shade); g.fillRoundedRectangle(pane, 4.f);
    }

    void paintMarkings(juce::Graphics& g) const
    {
        if (g.clipRegionIntersects(brand)) aura::brand::drawWordmark(g, brand);
        const auto pane = glass.toFloat();
        const float glassEdge = float(programme.getY()) - 6;
        g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, 0, glassEdge - 48,
                                               juce::Colour(0xe6090908), 0, glassEdge + 12, false));
        g.fillRect(pane.withTop(glassEdge - 48));
        g.setColour(juce::Colour(0x39ebdab9));
        g.drawHorizontalLine(int(glassEdge), pane.getX() + 18, pane.getRight() - 18);
        g.setColour(juce::Colour(0x38fdfbf3)); g.drawRoundedRectangle(pane.reduced(.5f), 4.f, 1.f);
        const juce::Colour lettering(0xff3c3933);
        g.setColour(lettering); g.setFont(14.f);
        g.drawText(juce::String::fromUTF8("主音量"), monitorCaption, juce::Justification::centred);
        hifi::label(g, juce::String::fromUTF8("电平"), meterCaption, 14, lettering);
        if (g.clipRegionIntersects(gainValue)) hifi::lacquerGlass(g, gainValue.toFloat());
        if (!g.clipRegionIntersects(gain)) return;
        // The same dial is used on black and silver hardware. Seat its pale
        // scale on a graphite bezel, without changing the dial's transfer law.
        const auto rim = gain.toFloat().reduced(1.f);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff605747), 0, rim.getY(),
            juce::Colour(0xfff5ebd6), 0, rim.getBottom(), false));
        g.fillEllipse(rim);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff0d0f10), rim.getX(), rim.getY(),
            juce::Colour(0xff303131), rim.getRight(), rim.getBottom(), false));
        g.fillEllipse(rim.reduced(2.f));
    }
};

// Keep a small blank sheet for a resize. Stationary paints, especially
// needle updates, take one clipped blit of the finished face when it fits.
// Neither raster ever holds a live value, pointer, lamp or focus indicator.
struct ListeningFrontArt
{
    using Box = juce::Rectangle<int>;
    juce::Image sheet, finished;
    Box bounds;
    float scale = 0;
    float density = 0;
    int backend = 0;
    hifi::Skin skin{};

    static constexpr int64_t facePixels = (4000000 + 1100000) / 2;

    // The other listening face may return without any change of
    // geometry. Keep it only while both faces together fit the same
    // budget as one full sheet plus a single resize preview.
    void retainForReturn(juce::Graphics& g, Box box)
    {
        if (!sheet.isValid()) return;
        const auto area = [](const juce::Image& layer)
        {
            return int64_t(layer.getWidth()) * layer.getHeight();
        };
        if (box != bounds || g.getInternalContext().getPhysicalPixelScaleFactor() != scale
            || skin != hifi::currentSkin() || area(sheet) + area(finished) > facePixels)
            *this = {};
    }

    template<class Draw>
    void paint(juce::Graphics& g, const ListeningFrontPanel& p, Box box,
               juce::Colour backdrop, bool moving, Draw markings)
    {
        const auto material = [&](juce::Graphics& dest) { p.paintMetal(dest, box); };
        if (p.glass.reduced(6).isEmpty()) { g.fillAll(backdrop); material(g); markings(g, false); return; }
        paintLayers(g, box, moving, backdrop, material, markings, [&] { stretch(g, p, box); });
    }

    // Both listening faces share the pixel budget and refresh rules.
    // Only their metalwork has different fixed edges during resize.
    template<class PaintBlank, class Mark, class Stretch>
    void paintLayers(juce::Graphics& g, Box box, bool moving, juce::Colour backdrop, const PaintBlank& material,
                     const Mark& markings, const Stretch& resizeBlank)
    {
        const auto direct = [&] { g.fillAll(backdrop); material(g); markings(g, false); };
        auto& context = g.getInternalContext();
        const auto device = context.getPhysicalPixelScaleFactor();
        const auto type = context.getPreferredImageTypeForTemporaryImages();
        if (!type || context.isVectorDevice() || !std::isfinite(device) || device <= 0.f
            || box.isEmpty())
            return direct();
        if (!hifi::surfaceReady(sheet) || (finished.isValid() && !hifi::surfaceReady(finished))
            || scale != device || skin != hifi::currentSkin()
            || backend != type->getTypeID() || (!moving && box != bounds))
        {
            // Bound the decorative layer even at 4K. All lettering, tick
            // marks and controls still use the actual output resolution.
            sheet = {};
            finished = {};
            density = juce::jmin(device, float(std::sqrt(4000000.0 / (double(box.getWidth()) * box.getHeight()))));
            auto size = (box.toFloat() * density).getSmallestIntegerContainer();
            auto next = hifi::paintCabinetSheet(size, *type, backdrop, density, material);
            if (!next.isValid()) return direct();
            if (density == device)
            {
                // The resize proxy carries metal only. On common high-DPI
                // panels let it give up pixels before evicting a full face.
                // Reserve enough for upward rounding on both edges. At very
                // large sizes prefer one good preview over two tiny ones.
                const auto logicalArea = double(box.getWidth()) * box.getHeight();
                const auto spare = facePixels - int64_t(size.getWidth()) * size.getHeight()
                                 - box.getWidth() - box.getHeight() - 1;
                const auto previewPixels = spare > logicalArea * .20 ? juce::jmin(1100000., double(spare)) : 1100000.;
                const auto proxyScale = juce::jmin(1.f, density, float(std::sqrt(previewPixels / logicalArea)));
                const auto preview = (box.toFloat() * proxyScale).getSmallestIntegerContainer();
                auto blank = hifi::makeSurface(preview, *type);
                if (blank.isValid())
                {
                    // Blit on the same backend without reading the GPU back.
                    {
                        juce::Graphics copy(blank);
                        copy.drawImageTransformed(next, juce::AffineTransform::scale(proxyScale / density));
                    }
                    {
                        juce::Graphics ink(next);
                        ink.addTransform(juce::AffineTransform::scale(density));
                        markings(ink, true);
                    }
                    finished = std::move(next);
                    next = std::move(blank);
                    density = proxyScale;
                }
            }
            sheet = std::move(next);
            bounds = box;
            scale = device;
            backend = type->getTypeID();
            skin = hifi::currentSkin();
        }
        juce::Graphics::ScopedSaveState save(g);
        g.setOpacity(1.f);
        if (box == bounds && finished.isValid())
            return g.drawImageTransformed(finished, juce::AffineTransform::scale(1.f / scale));
        if (box == bounds)
            g.drawImageTransformed(sheet, juce::AffineTransform::scale(1.f / density));
        else
            resizeBlank();
        markings(g, false);
    }

private:
    void stretch(juce::Graphics& g, const ListeningFrontPanel& p, Box box) const
    {
        juce::Graphics::ScopedSaveState saved(g);

        // Align both shoulders and the glass lip with their new positions.
        // Clip the original sheet, avoiding subimage allocation or uploads.
        const ListeningFrontPanel old(bounds.getWidth(), bounds.getHeight());
        const auto from = old.glass.reduced(5), to = p.glass.reduced(5);
        const int sx[]{0, from.getX(), from.getRight(), bounds.getWidth()};
        const int sy[]{0, from.getY(), from.getBottom(), bounds.getHeight()};
        const int dx[]{0, to.getX(), to.getRight(), box.getWidth()};
        const int dy[]{0, to.getY(), to.getBottom(), box.getHeight()};
        g.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i)
            {
                juce::Graphics::ScopedSaveState clip(g);
                const auto dest = Box::leftTopRightBottom(dx[i], dy[j], dx[i+1], dy[j+1]);
                if (!g.reduceClipRegion(dest)) continue;
                float x = float(dest.getWidth()) / float(sx[i+1] - sx[i]);
                float y = float(dest.getHeight()) / float(sy[j+1] - sy[j]);
                float tx = dx[i] - sx[i] * x, ty = dy[j] - sy[j] * y;
                if (i == 1 && j == 1)
                {
                    // Preserve round tubes, anchored on the right side.
                    x = y = juce::jmax(x, y);
                    tx = float(to.getRight()) - float(from.getRight()) * x;
                    ty = to.toFloat().getCentreY() - from.toFloat().getCentreY() * y;
                }
                g.drawImageTransformed(sheet, juce::AffineTransform::scale(x / density, y / density).translated(tx, ty));
            }
    }
};
}
