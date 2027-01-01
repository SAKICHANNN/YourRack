#pragma once
#include <juce_graphics/juce_graphics.h>

namespace aura::hifi
{
// For reproducible paint layers only. The component owns the complete
// drawing recipe. Let Direct2D retain pixels without a synchronous
// readback every time a temporary graphics context ends.
inline juce::Image makeSurface(juce::Rectangle<int> pixels, const juce::ImageType& type)
{
    juce::Image image(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, type);
    if (image.isValid()) image.setBackupEnabled(false);
    return image;
}

// Cabinet faces begin with an opaque background. Paint it in physical
// pixels before applying the design transform, including any rounded-up
// edges. This avoids zeroing a CPU backup and a separate Direct2D clear.
// Transparent overlays and resize copies still use makeSurface.
template<class Draw>
juce::Image paintCabinetSheet(juce::Rectangle<int> pixels, const juce::ImageType& type,
                              juce::Colour backdrop, float scale, const Draw& draw)
{
    juce::Image image(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), !backdrop.isOpaque(), type);
    if (!image.isValid()) return {};
    image.setBackupEnabled(false);
    {
        juce::Graphics panel(image);
        panel.fillAll(backdrop);
        panel.addTransform(juce::AffineTransform::scale(scale));
        draw(panel);
    }
    return image;
}

// An Image can still have dimensions after its last graphics device
// disappeared. Never draw or reopen that storage. Allocate a new layer.
inline bool surfaceReady(const juce::Image& image)
{
    if (auto data = image.getPixelData())
    {
        if (auto* copy = data->getBackupExtensions())
            return !copy->needsBackup() || copy->canBackup();
        return true;
    }
    return false;
}
}
