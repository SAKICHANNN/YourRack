#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "AuraArtwork.h"

namespace aura::hifi
{
// Original cabinet construction, cached once. No device state is inferred from
// this material: the warm tubes are scenery, never an audio/power indicator.
inline const juce::Image& chassisInterior()
{
    static const auto image = juce::ImageCache::getFromMemory(
        AuraArtwork::chassis_glass_v1_png, AuraArtwork::chassis_glass_v1_pngSize);
    return image;
}
inline void tubeWindow(juce::Graphics& g, juce::Rectangle<int> bounds)
{
    if (bounds.isEmpty()) return;
    juce::Graphics::ScopedSaveState save(g);
    juce::Path aperture; aperture.addRoundedRectangle(bounds.toFloat(), 4);
    g.reduceClipRegion(aperture);
    const auto& image = chassisInterior();
    // The inspection window looks into the tube stage, with no distorted glass envelopes.
    const float scale = float(bounds.getWidth()) / (float(image.getWidth()) * .40f);
    g.setOpacity(1); g.drawImageTransformed(image, juce::AffineTransform::scale(scale)
        .translated(float(bounds.getX()) - float(image.getWidth()) * .31f * scale,
                    float(bounds.getY()) - float(image.getHeight()) * .445f * scale));
    g.setColour(juce::Colours::black.withAlpha(.45f)); g.fillRect(bounds);
    const auto r = bounds.toFloat();
    g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.09f), r.getX(), r.getY(),
        juce::Colours::transparentBlack, r.getRight(), r.getBottom(), false)); g.fillRect(r);
    // Opus glass depth: upper and side walls shade the rear tube stage.
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.55f), 0, r.getY(),
        juce::Colours::transparentBlack, 0, r.getY() + 12, false)); g.fillRect(r.withHeight(12));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.32f), r.getX(), 0,
        juce::Colours::transparentBlack, r.getX() + 10, 0, false)); g.fillRect(r.withWidth(10));
    g.setColour(juce::Colour(0xff5d6b66).withAlpha(.07f)); g.strokePath(aperture, juce::PathStrokeType(6));
    g.setColour(juce::Colours::white.withAlpha(.18f)); g.drawRoundedRectangle(r.reduced(.5f), 4, 1);
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.drawRoundedRectangle(r.reduced(1.5f), 3, 2);
}
// The PROGRAMME face is one recessed smoked glass. The left half covers the real
// readout with a dense filter, the electronics only faintly behind it; the
// upper-right stage thins the smoke onto the tubes. The notch below the stage
// leaves the selector on bare metal. Static scenery, never a signal or power claim.
inline void programmeWindow(juce::Graphics& g, juce::Rectangle<int> textWell,
                            juce::Rectangle<int> tubeStage, juce::Rectangle<int> readout)
{
    if (textWell.isEmpty() || tubeStage.isEmpty()) return;
    const auto& image = chassisInterior();
    juce::Graphics::ScopedSaveState save(g);
    g.setOpacity(1.0f);
    g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
    const auto window = textWell.getUnion(tubeStage).toFloat();
    const bool notched = tubeStage.getX() > textWell.getRight() && tubeStage.getBottom() < textWell.getBottom();
    const auto stage = notched ? window.withLeft(float(textWell.getRight())).withBottom(float(tubeStage.getBottom()))
                               : tubeStage.toFloat();
    juce::Path outline;
    if (notched)
    {
        juce::Path step;
        step.startNewSubPath(window.getTopLeft());
        step.lineTo(window.getTopRight());
        step.lineTo(stage.getBottomRight());
        step.lineTo(stage.getBottomLeft());
        step.lineTo(stage.getX(), window.getBottom());
        step.lineTo(window.getBottomLeft());
        step.closeSubPath();
        outline = step.createPathWithRoundedCorners(4.0f);
    }
    else outline.addRoundedRectangle(window, 4.0f);
    // The crop seam sits under the densest smoke, exactly at the readout edge.
    const float seam = juce::jlimit(window.getX(), stage.getX(), float(readout.getRight()));
    const auto filter = window.withRight(seam), view = window.withLeft(seam);
    g.setColour(juce::Colours::black.withAlpha(.35f)); g.strokePath(outline, juce::PathStrokeType(2.0f));
    g.reduceClipRegion(outline);
    g.fillAll(juce::Colour(0xff050606));
    // Uniform scale only: the interior is cropped, never stretched.
    auto layer = [&](juce::Rectangle<float> area, float scale, juce::Point<float> focus, juce::Point<float> target)
    {
        if (area.isEmpty() || !image.isValid()) return;
        scale = juce::jmax(scale, area.getWidth() / float(image.getWidth()), area.getHeight() / float(image.getHeight()));
        const float w = float(image.getWidth()) * scale, h = float(image.getHeight()) * scale;
        juce::Graphics::ScopedSaveState crop(g);
        g.reduceClipRegion(area.getSmallestIntegerContainer());
        // Images inherit the current brush alpha. The aperture's translucent
        // rim must not dim this image again before the explicit smoke filter.
        g.setOpacity(1.0f);
        g.drawImageTransformed(image, juce::AffineTransform::scale(scale).translated(
            juce::jlimit(area.getRight() - w, area.getX(), target.x - focus.x * scale),
            juce::jlimit(area.getBottom() - h, area.getY(), target.y - focus.y * scale)));
    };
    // Lower board beneath the text: no tube glow and no bright bracket behind labels.
    layer(filter, 0.0f, {768.0f, 905.0f}, filter.getCentre());
    // Both tubes span the stage, centred on the selector below them.
    layer(view, juce::jmax(stage.getWidth() / 620.0f, stage.getHeight() / 300.0f), {765.0f, 580.0f},
          {float(tubeStage.getCentreX()), stage.getCentreY()});
    const juce::Colour smoke(0xff0b0a09);
    g.setColour(smoke.withAlpha(.85f)); g.fillRect(filter);
    g.setGradientFill(juce::ColourGradient(smoke.withAlpha(.85f), seam, 0.0f,
        smoke.withAlpha(.34f), seam + 30.0f, 0.0f, false));
    g.fillRect(view);
    juce::ColourGradient depth(juce::Colours::transparentBlack, stage.getCentreX(), stage.getCentreY(),
        juce::Colours::black.withAlpha(.4f), stage.getX(), stage.getCentreY(), true);
    depth.addColour(.55, juce::Colours::transparentBlack);
    g.setGradientFill(depth); g.fillRect(view);
    g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.08f), stage.getX(), stage.getY(),
        juce::Colours::transparentWhite, stage.getCentreX(), stage.getBottom(), false));
    g.fillRect(stage);
    // Upper and side walls of the recess shade the interior.
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.5f), 0, window.getY(),
        juce::Colours::transparentBlack, 0, window.getY() + 12, false)); g.fillRect(window.withHeight(12));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.3f), window.getX(), 0,
        juce::Colours::transparentBlack, window.getX() + 10, 0, false)); g.fillRect(window.withWidth(10));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.3f), window.getRight(), 0,
        juce::Colours::transparentBlack, window.getRight() - 10, 0, false));
    g.fillRect(window.withLeft(window.getRight() - 10));
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.strokePath(outline, juce::PathStrokeType(6.0f));
    g.setColour(juce::Colours::white.withAlpha(.16f)); g.strokePath(outline, juce::PathStrokeType(2.0f));
}
// A smoked glass deck over the original interior: uniform scale, cropped to the
// bounds around an image-space focus. Dense smoke keeps the board a low-luminance
// depth cue beneath jacks and cables. Static scenery, never a signal or power claim.
inline void smokedInterior(juce::Graphics& g, juce::Rectangle<int> bounds, juce::Point<float> focus,
                           float scale, float smoke)
{
    const auto& image = chassisInterior();
    if (bounds.isEmpty() || !image.isValid()) return;
    juce::Graphics::ScopedSaveState save(g);
    const auto r = bounds.toFloat();
    juce::Path aperture; aperture.addRoundedRectangle(r, 4.0f);
    g.reduceClipRegion(aperture);
    scale = juce::jmax(scale, r.getWidth() / float(image.getWidth()), r.getHeight() / float(image.getHeight()));
    const float w = float(image.getWidth()) * scale, h = float(image.getHeight()) * scale;
    g.setOpacity(1.0f);
    g.setImageResamplingQuality(juce::Graphics::mediumResamplingQuality);
    g.drawImageTransformed(image, juce::AffineTransform::scale(scale).translated(
        juce::jlimit(juce::jmin(r.getRight() - w, r.getX()), r.getX(), r.getCentreX() - focus.x * scale),
        juce::jlimit(juce::jmin(r.getBottom() - h, r.getY()), r.getY(), r.getCentreY() - focus.y * scale)));
    g.setColour(juce::Colour(0xff0b0a09).withAlpha(smoke)); g.fillRect(r);
    // The recess only darkens toward its walls; nothing brightens behind a cable.
    juce::ColourGradient depth(juce::Colours::transparentBlack, r.getCentreX(), r.getCentreY(),
        juce::Colours::black.withAlpha(.38f), r.getX(), r.getY(), true);
    depth.addColour(.5, juce::Colours::transparentBlack);
    g.setGradientFill(depth); g.fillRect(r);
    // One broad reflection crosses the pane near its upper corner, a few percent at most.
    const float span = juce::jmin(r.getWidth(), r.getHeight());
    juce::ColourGradient sheen(juce::Colours::transparentWhite, r.getX(), r.getY(),
        juce::Colours::transparentWhite, r.getX() + span, r.getY() + span, false);
    sheen.addColour(.42, juce::Colours::white.withAlpha(.035f));
    sheen.addColour(.62, juce::Colours::transparentWhite);
    g.setGradientFill(sheen); g.fillRect(r);
    // Upper and side walls of the recess shade the deck.
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.5f), 0, r.getY(),
        juce::Colours::transparentBlack, 0, r.getY() + 14, false)); g.fillRect(r.withHeight(14));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.3f), r.getX(), 0,
        juce::Colours::transparentBlack, r.getX() + 10, 0, false)); g.fillRect(r.withWidth(10));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.3f), r.getRight(), 0,
        juce::Colours::transparentBlack, r.getRight() - 10, 0, false)); g.fillRect(r.withLeft(r.getRight() - 10));
    // Bevel: a dark seat where glass meets metal, the pane edge and lower lip catch light.
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.strokePath(aperture, juce::PathStrokeType(3.0f));
    g.setColour(juce::Colours::white.withAlpha(.05f)); g.drawHorizontalLine(bounds.getY() + 2, r.getX() + 6, r.getRight() - 6);
    g.setColour(juce::Colours::white.withAlpha(.10f)); g.drawHorizontalLine(bounds.getBottom() - 2, r.getX() + 5, r.getRight() - 5);
}
}
