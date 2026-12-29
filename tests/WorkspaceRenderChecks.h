#pragma once
#include "ui/PixelDisplay.h"
#include "ui/PanelTooltip.h"
#include <chrono>

namespace aura
{
// Explicit offline GUI check only. No device or ordinary app settings.
inline juce::var workspaceDisplayChecks(const juce::File& directory)
{
    auto result = juce::var(new juce::DynamicObject());
    juce::Array<juce::var> checks;
    int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto row = juce::var(new juce::DynamicObject());
        row.getDynamicObject()->setProperty("name", name); row.getDynamicObject()->setProperty("passed", passed);
        checks.add(row); if (!passed) ++failed;
    };
    {
        juce::Component desk, drawer, overlay;
        juce::TextButton first, outside;
        desk.setBounds(0, 0, 500, 290);
        desk.setVisible(true);
        desk.addAndMakeVisible(drawer); drawer.setBounds(60, 40, 240, 150);
        drawer.addAndMakeVisible(first); first.setBounds(20, 30, 100, 30);
        desk.addAndMakeVisible(outside); outside.setBounds(345, 20, 100, 30);
        PanelTooltip deskTips(&desk, 650), childTips(&drawer, 650);
        const juce::Point<float> on{90, 80};
        check("one desk hosts drawer hints and nested panels cannot claim siblings",
              deskTips.ownsHover(first, on) && !childTips.ownsHover(first, on)
              && !childTips.ownsHover(outside, {350, 25}));
        desk.addAndMakeVisible(overlay); overlay.setBounds(70, 60, 140, 58);
        check("an overlay takes priority over the previously hovered control", !deskTips.ownsHover(first, on));
        overlay.setVisible(false);
        first.setTopLeftPosition(120, 80);
        check("after scrolling a stationary pointer cannot show a displaced control's hint",
              !deskTips.ownsHover(first, on) && deskTips.ownsHover(first, {190, 130}));
        drawer.setVisible(false);
        check("hidden drawers leave no hint over the desk", !deskTips.ownsHover(first, {190, 130}));
        desk.removeChildComponent(&drawer);
        drawer.setBounds(0, 0, 240, 150); drawer.setVisible(true);
        check("an editor owns its hints when detached",
              childTips.ownsHover(first, {130, 90}) && !deskTips.ownsHover(first, {130, 90}));
        deskTips.displayTip({70, 60}, "Output");
        const bool shown = deskTips.isVisible();
        desk.setSize(491, 282);
        check("resizing the desk clears an outgoing hint synchronously", shown && !deskTips.isVisible());
    }
    const auto samePixels = [](const juce::Image& a, const juce::Image& b)
    {
        if (a.getBounds() != b.getBounds()) return false;
        const juce::Image::BitmapData left(a, juce::Image::BitmapData::readOnly), right(b, juce::Image::BitmapData::readOnly);
        for (int y = 0; y < a.getHeight(); ++y) for (int x = 0; x < a.getWidth(); ++x)
            if (left.getPixelColour(x, y) != right.getPixelColour(x, y)) return false;
        return true;
    };
    const juce::Rectangle<int> box(12, 12, 256, 40);
    const auto render = [&](juce::Colour colour)
    {
        juce::Image image(juce::Image::ARGB, 288, 64, true);
        juce::Graphics g(image); g.fillAll(juce::Colour(0xff10120f));
        hifi::screenText(g, juce::String::fromUTF8("输入 INPUT  −12.00 dB"), box, 16, colour);
        return image;
    };
    const auto warm = render(juce::Colour(0xffefc684));
    juce::Image scratch(juce::Image::ARGB, 288, 64, true);
    juce::Graphics pressure(scratch);
    for (int i = 0; i < 96; ++i)
        hifi::screenText(pressure, "SCREEN " + juce::String(i), {12, 12, 140, 24}, 12, juce::Colours::white);
    check("cached display keeps exact pixels after many other screens", samePixels(warm, render(juce::Colour(0xffefc684))));
    check("display mask cache preserves caller colour and alpha", !samePixels(warm, render(juce::Colours::cyan.withAlpha(.4f))));
    juce::Image clipped(juce::Image::ARGB, 288, 64, true);
    juce::Image empty(juce::Image::ARGB, 288, 64, true);
    juce::Graphics clip(clipped); clip.reduceClipRegion({0, 0, 4, 4});
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 256; ++i)
        hifi::screenText(clip, "OFF-CLIP " + juce::String(i), box, 16, juce::Colours::white);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    check("off-clip text leaves all pixels untouched", samePixels(clipped, empty));
    juce::Image partial(juce::Image::ARGB, 288, 64, true);
    {
        juce::Graphics part(partial); part.reduceClipRegion({0, 0, 288, 32});
        hifi::screenText(part, "INPUT  −12.00 dB", box, 16, juce::Colours::white);
    } // Commit native renderer commands before inspecting the pixels.
    check("partial clip keeps intersecting display text visible", !samePixels(partial, empty));
    directory.createDirectory();
    juce::FileOutputStream stream(directory.getChildFile("display-cache.png"));
    juce::PNGImageFormat png;
    check("representative display image saved", stream.openedOk() && png.writeImageToStream(warm, stream));
    result.getDynamicObject()->setProperty("count", checks.size());
    result.getDynamicObject()->setProperty("failed", failed);
    result.getDynamicObject()->setProperty("checks", checks);
    result.getDynamicObject()->setProperty("offClip256CallsMilliseconds", elapsed);
    result.getDynamicObject()->setProperty("scope", "Offline raster CPU and pixel checks; not screen FPS or physical input.");
    return result;
}
}
