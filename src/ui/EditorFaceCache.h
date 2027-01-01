#pragma once
#include "HifiLookAndFeel.h"
#include "SurfacePixels.h"
#include <cmath>
#include <cstdint>

namespace aura
{
// A single device-resolution background per editor. Keep moving ink, focus
// and controls outside the cache, so they can invalidate independently.
template <typename Key>
class EditorFaceCache
{
public:
    const juce::Image& cachedImage() const noexcept { return face.image; }

    template <typename Draw>
    void paint(juce::Graphics& g, juce::Rectangle<int> bounds, const Key& key, Draw draw)
    {
        auto& context = g.getInternalContext();
        const auto scale = context.getPhysicalPixelScaleFactor();
        const auto skin = hifi::currentSkin();
        if (context.isVectorDevice() || !std::isfinite(scale) || scale < 1.f || scale > 3.f || bounds.isEmpty())
            return draw(g);
        const auto pixels = (bounds.toFloat() * scale).getSmallestIntegerContainer();
        const auto type = context.getPreferredImageTypeForTemporaryImages();
        // 16 MiB of ARGB pixels. Large windows fall back to clipped painting.
        if (!type || std::int64_t(pixels.getWidth()) * pixels.getHeight() > 4194304)
        {
            face = {};
            return draw(g);
        }
        const auto backend = type->getTypeID();
        if (!hifi::surfaceReady(face.image) || face.bounds != bounds || face.key != key || face.scale != scale
            || face.skin != skin || face.backend != backend)
        {
            face = {};
            auto image = hifi::makeSurface(pixels, *type);
            if (!image.isValid()) return draw(g);
            {
                juce::Graphics ink(image);
                ink.addTransform(juce::AffineTransform::scale(scale));
                draw(ink);
            }
            face = {std::move(image), bounds, key, scale, backend, skin};
        }
        g.setOpacity(1.f);
        g.drawImageTransformed(face.image, juce::AffineTransform::scale(1.f / scale));
    }

private:
    struct Face
    {
        juce::Image image;
        juce::Rectangle<int> bounds;
        Key key{};
        float scale = 0;
        int backend = 0;
        hifi::Skin skin = hifi::Skin::analog;
    } face;
};
}
