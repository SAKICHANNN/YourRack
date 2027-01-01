#pragma once
#include "SurfacePixels.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <cstdint>

namespace aura::hifi
{
// Small front-panel keys spend most of their time in one of two states.
// While changing, they are cheaper to paint into the existing Direct2D
// frame. Cache a key only when neighbours keep exposing the same face.
class PanelKeyImage final : public juce::CachedComponentImage
{
public:
    static void install(juce::Button& button)
    {
        button.setCachedComponentImage(new PanelKeyImage(button));
    }

    void paint(juce::Graphics& g) override
    {
        const auto bounds = owner.getLocalBounds();
        auto& context = g.getInternalContext();
        const float dpi = context.getPhysicalPixelScaleFactor();
        const auto type = context.getPreferredImageTypeForTemporaryImages();
        const auto direct = [&] { owner.paintEntireComponent(g, false); };
        if (!type || context.isVectorDevice() || !std::isfinite(dpi) || dpi <= 0 || bounds.isEmpty())
            return direct();

        const auto pixels = bounds * dpi;
        if (pixels.isEmpty() || int64_t(pixels.getWidth()) * pixels.getHeight() > 262144)
        {
            releaseResources();
            return direct();
        }
        if (scale != dpi || size != bounds || backend != type->getTypeID()
            || (image.isValid() && !surfaceReady(image)))
        {
            releaseResources();
            scale = dpi;
            size = bounds;
            backend = type->getTypeID();
        }
        const bool native = backend == juce::NativeImageType{}.getTypeID();
        // A fractional transform can put the key between physical
        // pixels. A zero-origin image would blur the legends when the
        // key stops moving. Keep rendering at the actual subpixel origin.
        if (native && dpi != std::floor(dpi)) return direct();
        if (!image.isValid())
        {
            if (native)
            {
                const auto now = juce::Time::getMillisecondCounterHiRes();
                if (now - lastPaint > 180.) consecutive = 0;
                lastPaint = now;
                // A newly exposed bank should never allocate a texture per
                // key in one burst. No timer or repaint is scheduled here.
                static thread_local double lastPromotion = -100.;
                if (consecutive < 5) { ++consecutive; return direct(); }
                if (now - lastPromotion < 10.) return direct();
                lastPromotion = now;
            }
            const auto before = revision;
            auto fresh = makeSurface(pixels, *type);
            if (!fresh.isValid()) return direct();
            {
                juce::Graphics ink(fresh);
                ink.addTransform(juce::AffineTransform::scale(dpi));
                owner.paintEntireComponent(ink, true);
            }
            if (!surfaceReady(fresh)) return direct();
            blit(g, fresh);
            if (before == revision) image = std::move(fresh);
            return;
        }
        blit(g, image);
    }

    bool invalidateAll() override { releaseResources(); return true; }
    bool invalidate(const juce::Rectangle<int>&) override { return invalidateAll(); }
    void releaseResources() override
    {
        ++revision;
        image = {};
        consecutive = 0;
    }

private:
    explicit PanelKeyImage(juce::Button& b) : owner(b) {}
    void blit(juce::Graphics& g, const juce::Image& src) const
    {
        g.setOpacity(owner.getAlpha());
        g.drawImageTransformed(src, juce::AffineTransform::scale(
            float(size.getWidth()) / src.getWidth(), float(size.getHeight()) / src.getHeight()));
    }

    juce::Button& owner;
    juce::Image image;
    juce::Rectangle<int> size;
    float scale = 0;
    int backend = -1, consecutive = 0;
    double lastPaint = 0.;
    uint64_t revision = 0;
};
}
