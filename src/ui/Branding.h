#pragma once
#include <juce_graphics/juce_graphics.h>
#include <YourRackArtwork.h>

namespace aura::brand
{
inline juce::Image wordmark()
{
    // Presentation crop removes only the generator's transparent outer margin.
    // The source RGBA artwork remains intact, including its metal and edge alpha.
    static const auto image = juce::ImageCache::getFromMemory(
        YourRackArtwork::yourracksilver_png, YourRackArtwork::yourracksilver_pngSize)
        .getClippedImage({40, 123, 2119, 443});
    return image;
}

inline juce::Image icon()
{
    return juce::ImageCache::getFromMemory(
        YourRackArtwork::yourrackicon_png, YourRackArtwork::yourrackicon_pngSize);
}

inline void drawWordmark(juce::Graphics& g, juce::Rectangle<int> bounds)
{
    g.drawImageWithin(wordmark(), bounds.getX(), bounds.getY(), bounds.getWidth(), bounds.getHeight(),
        juce::RectanglePlacement::centred, false);
}
}
