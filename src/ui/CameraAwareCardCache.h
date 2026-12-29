/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-8-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/
// Cache mechanics adapted from JUCE StandardCachedComponentImage; no JUCE private API is used.
#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <cmath>
#include <utility>
#include <limits>

namespace aura
{
// Bounded to one Card. Camera transforms reuse density, never freeze content.
class CameraAwareCardCache : public juce::CachedComponentImage
{
public:
    struct Camera { bool animating = false; float scale = 1.f; };
    CameraAwareCardCache(juce::Component& component, std::function<Camera()> state,
                         std::function<void()> finalDensityPainted = {})
        : owner(component), camera(std::move(state)), onFinalDensityPainted(std::move(finalDensityPainted)) {}

    struct Backing
    {
        juce::Image image;
        bool paintScheduled = false;
    };

    bool canDeferFinalDensity(float scale) const noexcept
    { return image.isValid() && cachedBounds == owner.getLocalBounds() && densityCameraScale != scale; }
    void deferFinalDensity() noexcept { densityDeferred = true; awaitingFinalPaint = false; }
    void releaseFinalDensity() noexcept { densityDeferred = false; awaitingFinalPaint = true; yieldedFinalPaint = false; }
    bool awaitingYieldedPaint() const noexcept { return awaitingFinalPaint && yieldedFinalPaint; }
    void cancelFinalDensity() noexcept { densityDeferred = awaitingFinalPaint = false; }

    bool isRackPrepared() const noexcept { return rackPrepared; }
    bool needsRackRaster() const noexcept { return !rackPrepared && (!image.isValid() || validArea.isEmpty()); }
    bool primeRackRasterLike(const CameraAwareCardCache& visible)
    {
        const auto bounds = owner.getLocalBounds();
        const float density = visible.rasterScale;
        if (!needsRackRaster() || density < 1.f || density > 2.f || density != visible.deviceScale
            || visible.cachedBounds != visible.owner.getLocalBounds() || owner.getPeer() != visible.owner.getPeer()) return false;
        const auto pixels = bounds * density;
        if (pixels.isEmpty() || int64_t(pixels.getWidth()) * pixels.getHeight() > 262144) return false;
        const auto data = visible.image.getPixelData();
        if (!data) return false;
        const auto type = data->createType();
        if (!type) return false;
        auto prepared = juce::Image(owner.isOpaque() ? juce::Image::RGB : juce::Image::ARGB,
            pixels.getWidth(), pixels.getHeight(), !owner.isOpaque(), *type);
        if (!prepared.isValid()) return false;
        prepared.setBackupEnabled(false);
        image = std::move(prepared);
        validArea.clear();
        cachedBounds = bounds; rasterScale = deviceScale = density; densityCameraScale = 1.f;
        renderInvalidArea(bounds);
        rackPrepared = true;
        return true;
    }

    void paint(juce::Graphics& g) override
    {
        const auto state = camera();
        const float physical = g.getInternalContext().getPhysicalPixelScaleFactor();
        if (!std::isfinite(physical) || physical <= 0) return;
        const float device = physical / (std::isfinite(state.scale) && state.scale > 0 ? state.scale : 1.f);
        const auto bounds = owner.getLocalBounds();
        if (std::exchange(rackPrepared, false))
        {
            const auto preferred = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
            const auto data = image.getPixelData();
            const auto prepared = data ? data->createType() : nullptr;
            if (!preferred || !prepared || preferred->getTypeID() != prepared->getTypeID()
                || bounds != cachedBounds || physical != rasterScale || state.scale != 1.f)
                releaseResources();
        }
        // Only the camera/DPI ratio uses an arithmetic tolerance. Final raster
        // density below is compared exactly, even if integer dimensions match.
        const bool holdDensity = (state.animating || densityDeferred) && image.isValid() && bounds == cachedBounds
            && juce::approximatelyEqual(device, deviceScale, juce::Tolerance<float>{}
                .withRelative(8.f * std::numeric_limits<float>::epsilon()));
        const float density = holdDensity ? rasterScale : physical;
        const auto pixels = bounds * density;
        // Reopening a lost Direct2D surface tries to restore its discarded
        // texture before we can clear it. Rebuild on fresh storage instead.
        const bool lost = contentsLost();
        const bool newImage = lost || image.isNull() || image.getBounds() != pixels
            || (awaitingFinalPaint && density != rasterScale && !owner.isOpaque());
        bool primed = false;
        if (newImage)
        {
            auto type = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
            if (!owner.isOpaque() && !pixels.isEmpty())
            {
                const bool canSplit = awaitingFinalPaint && !yieldedFinalPaint && !state.animating
                    && owner.getPeer() && image.isValid() && !lost && bounds == cachedBounds && validArea.containsRectangle(bounds)
                    && juce::approximatelyEqual(device, deviceScale, juce::Tolerance<float>{}
                        .withRelative(8.f * std::numeric_limits<float>::epsilon()));
                auto backing = newTransparentBacking(*type, pixels, density, canSplit);
                if (backing.paintScheduled)
                {
                    yieldedFinalPaint = true;
                    composite(g, bounds, image.getBounds());
                    return; // No acknowledgement until an exact-density frame is actually drawn.
                }
                image = std::move(backing.image);
                primed = image.isValid();
            }
            if (!primed)
                image = juce::Image(owner.isOpaque() ? juce::Image::RGB : juce::Image::ARGB,
                    juce::jmax(1, pixels.getWidth()), juce::jmax(1, pixels.getHeight()), !owner.isOpaque(), *type);
            image.setBackupEnabled(false);
        }
        if (newImage || density != rasterScale || bounds != cachedBounds) validArea.clear();
        rasterScale = density; deviceScale = device; cachedBounds = bounds;
        if (density == physical) densityCameraScale = state.scale;
        renderInvalidArea(bounds, primed);
        composite(g, bounds, pixels);
        if (awaitingFinalPaint && !state.animating && rasterScale == physical && image.isValid())
        {
            awaitingFinalPaint = false;
            if (onFinalDensityPainted) onFinalDensityPainted();
        }
    }
    bool invalidateAll() override { validArea.clear(); return true; }
    bool invalidate(const juce::Rectangle<int>& area) override { validArea.subtract(area); return true; }
    void releaseResources() override { image = {}; validArea.clear(); rackPrepared = false; rasterScale = deviceScale = densityCameraScale = 0; cachedBounds = {}; }
private:
    // An optional full-size independent base for a new transparent raster.
    // Partial damage always follows the normal clear-and-repaint path.
    virtual Backing newTransparentBacking(const juce::ImageType&, juce::Rectangle<int>, float, bool) { return {}; }
    bool contentsLost() const
    {
        if (auto data = image.getPixelData())
            if (auto* backup = data->getBackupExtensions())
                return backup->needsBackup() && !backup->canBackup();
        return false;
    }
    void composite(juce::Graphics& g, juce::Rectangle<int> bounds, juce::Rectangle<int> pixels)
    {
        g.setColour(juce::Colours::black.withAlpha(owner.getAlpha()));
        g.drawImageTransformed(image, juce::AffineTransform::scale(
            float(bounds.getWidth()) / juce::jmax(1, pixels.getWidth()),
            float(bounds.getHeight()) / juce::jmax(1, pixels.getHeight())), false);
    }
    void renderInvalidArea(juce::Rectangle<int> bounds, bool primed = false)
    {
        if (!validArea.containsRectangle(bounds))
        {
            juce::Graphics graphics(image); auto& context = graphics.getInternalContext();
            const bool physicalClear = !owner.isOpaque() && validArea.isEmpty();
            if (physicalClear && !primed)
            {
                // Fractional logical bounds may leave the final physical row
                // only partly cleared. Full damage must start from zero RGBA.
                context.setFill(juce::Colours::transparentBlack);
                context.fillRect(image.getBounds(), true);
            }
            context.addTransform(juce::AffineTransform::scale(rasterScale));
            for (const auto& valid : validArea) context.excludeClipRectangle(valid);
            if (!owner.isOpaque())
            {
                if (!physicalClear)
                { context.setFill(juce::Colours::transparentBlack); context.fillRect(bounds, true); }
                context.setFill(juce::Colours::black);
            }
            owner.paintEntireComponent(graphics, true);
        }
        validArea = bounds;
    }
    friend juce::var cameraCardCacheChecks(const juce::File&);
    juce::Component& owner;
    std::function<Camera()> camera;
    std::function<void()> onFinalDensityPainted;
    juce::Image image;
    juce::RectangleList<int> validArea;
    juce::Rectangle<int> cachedBounds;
    float rasterScale = 0, deviceScale = 0;
    float densityCameraScale = 0;
    bool densityDeferred = false, awaitingFinalPaint = false, yieldedFinalPaint = false, rackPrepared = false;
};
}
