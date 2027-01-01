#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include <array>
#include "MasterDial.h"
#include "ControlMotion.h"
#include "PixelDisplay.h"
#include "TextGlow.h"
#include "Appearance.h"

namespace aura::hifi
{
// Ivory legends and warm stone-grey metal; copper is a physical inlay, not neon.
// copper is reserved for the connected meter and for the active control indicator.
inline const juce::Colour base(0xff171715), ink(0xffeee8da), muted(0xffaaa69a), accent(0xffd9cdb7);
inline const juce::Colour copper(0xffc58e60);
inline void label(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> box,
                  float size, juce::Colour colour = ink)
{
    glowText(g, value, box, juce::Font(juce::FontOptions(size)), colour, juce::Justification::centredLeft);
}
// Keep the full menu and accessible value. The closed display always
// reserves enough room for the effect, even with a long route name.
inline void setMachineReadout(juce::Component& selector, const juce::String& name, const juce::String& path)
{
    auto& properties = selector.getProperties();
    const bool changed = properties.set("auraMachineName", name);
    if (properties.set("auraMachinePath", path) || changed) selector.repaint();
}
inline void machineReadout(juce::Graphics& g, juce::Rectangle<int> area, const juce::String& name,
                           const juce::String& path, juce::Colour title = ink)
{
    if (path.isEmpty() || area.getHeight() < 29)
    {
        // Short drawers have a wide, one-line display. Retain the channel
        // there too so identically named effects remain distinguishable.
        if (path.isNotEmpty() && area.getWidth() >= 188)
        {
            const int available = juce::jmin(166, area.getWidth() / 3);
            const auto pathBox = area.removeFromLeft(juce::jmin(available, 12 + 13 * path.length()));
            screenText(g, path, pathBox, 13.f, copper);
            const auto split = area.removeFromLeft(12);
            g.setColour(copper.withAlpha(.55f));
            g.fillRect(split.getX(), split.getY() + 3, 1, juce::jmax(1, split.getHeight() - 6));
        }
        screenText(g, name, area, 14.f, title);
        return;
    }
    auto primary = area.removeFromTop((area.getHeight() + 2) / 2);
    screenText(g, name, primary, 14.f, title);
    screenText(g, path, area, 11.5f, copper);
}
inline void screenLabel(juce::Graphics& g, const juce::String& value, juce::Rectangle<int> box,
                        float size, juce::Colour colour = ink)
{ screenText(g, value, box, size, colour); }
namespace detail
{
inline uint32_t mix32(uint32_t v) { v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; return v ^ (v >> 16); }
inline float unitHash(uint32_t v) { return float(mix32(v) & 0xffffu) / 65535.0f; }
// Fine bead-blasted tooth lives at device-pixel scale. No low-frequency pigment field:
// broad reflectance and the machined edge, rather than cloudy texture, describe the metal.
inline const juce::Image& beadTile()
{
    static const juce::Image image = []
    {
        constexpr int n = 128;
        juce::Image tile(juce::Image::ARGB, n, n, true);
        juce::Image::BitmapData px(tile, juce::Image::BitmapData::writeOnly);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)
            {
                const float grit = unitHash(uint32_t(x + y * n) ^ 0x9e3779b9u) - .5f;
                px.setPixelColour(x, y, (grit > 0 ? juce::Colours::white : juce::Colours::black)
                    .withAlpha(std::abs(grit) * .035f));
            }
        return tile;
    }();
    return image;
}
// Brushed metal: device-pixel fibres. Each row carries a low-pass random walk along the
// tool travel (settled by a warm-up pass) plus a faint fibre tooth; few, faint scratches.
// Low contrast so the broad reflectance, not ruled stripes, describes the plate.
inline const juce::Image& brushTile()
{
    static const juce::Image image = []
    {
        constexpr int w = 1024, h = 128;
        std::vector<float> v(size_t(w * h), 0.0f);
        uint32_t s = 0x42525348u;
        auto rnd = [&s] { s = s * 1664525u + 1013904223u; return float(s >> 8) / 16777216.0f; };
        for (int y = 0; y < h; ++y)
        {
            const float depth = (rnd() - .5f) * .30f, a = .90f + .07f * rnd();
            float walk = 0.0f;
            for (int pass = 0; pass < 2; ++pass)
                for (int x = 0; x < w; ++x)
                {
                    walk = a * walk + (1.0f - a) * (rnd() - .5f);
                    if (pass == 1)
                        v[size_t(y * w + x)] = depth + walk * 6.0f + (rnd() - .5f) * .10f;
                }
        }
        for (int i = 0; i < 220; ++i)
        {
            const int y = int(rnd() * h) % h, x0 = int(rnd() * w), len = 24 + int(rnd() * 200);
            const float k = (rnd() < .5f ? 1.0f : -1.0f) * (.15f + .30f * rnd());
            for (int j = 0; j < len; ++j)
                v[size_t(y * w + (x0 + j) % w)] += k * std::sin(juce::MathConstants<float>::pi * float(j) / float(len));
        }
        juce::Image tile(juce::Image::ARGB, w, h, true);
        juce::Image::BitmapData px(tile, juce::Image::BitmapData::writeOnly);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const float t = v[size_t(y * w + x)];
                px.setPixelColour(x, y, (t > 0 ? juce::Colours::white : juce::Colours::black)
                    .withAlpha(juce::jmin(1.0f, std::abs(t)) * .065f));
            }
        return tile;
    }();
    return image;
}
// Tiles follow the backend pixel scale so grit stays at device resolution.
inline void textureFill(juce::Graphics& g, const juce::Image& tile, juce::Rectangle<float> area, float opacity)
{
    const float unit = 1.0f / juce::jmax(1.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    juce::Graphics::ScopedSaveState textureState(g);
    g.setFillType(juce::FillType(tile, juce::AffineTransform::scale(unit).translated(area.getX(), area.getY())));
    g.setOpacity(opacity); g.fillRect(area);
}
// A softbox seen in a polished coat: hard upper boundary, falling off downward and to the right.
// A fixed optical field keeps the fade continuous at any cabinet width.
inline void softboxReflection(juce::Graphics& g, juce::Rectangle<float> area, juce::Colour lamp, float peak)
{
    if (area.getWidth() < 2 || area.getHeight() < 1 || peak <= 0.f
        || !g.clipRegionIntersects(area.getSmallestIntegerContainer())) return;
    // The same two falloffs at every scale. One filtered mask avoids
    // both thin seams and 48 gradient brush creations per reflection.
    static const auto coverage = []
    {
        constexpr int width = 96, height = 96;
        juce::Image mask(juce::Image::SingleChannel, width, height, true, juce::SoftwareImageType{});
        if (!mask.isValid()) return mask;
        juce::Image::BitmapData pixels(mask, juce::Image::BitmapData::writeOnly);
        for (int x = 0; x < width; ++x)
        {
            const float t = (float(x) + .5f) / width;
            const float a = std::pow(1.f - t, 1.6f) * (t < .04f ? .75f + 6.f * t : 1.f);
            for (int y = 0; y < height; ++y)
            {
                const float d = (float(y) + .5f) / height;
                const float k = d < .18f ? 1.f - d * (.28f / .18f) : .72f * ((1.f - d) / .82f);
                *pixels.getPixelPointer(x, y) = juce::uint8(juce::roundToInt(a * k * 255.f));
            }
        }
        return mask;
    }();
    if (!coverage.isValid()) return;
    const auto* mask = &coverage;
   #if JUCE_WINDOWS
    const auto backend = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
    if (backend && backend->getTypeID() == juce::NativeImageType{}.getTypeID())
    {
        static const auto native = juce::NativeImageType{}.convert(coverage);
        if (native.isValid()) mask = &native;
    }
   #endif
    juce::Graphics::ScopedSaveState saved(g);
    g.setImageResamplingQuality(juce::Graphics::mediumResamplingQuality);
    g.setColour(lamp.withAlpha(peak));
    g.drawImage(*mask, area, juce::RectanglePlacement::stretchToFit, true);
}
// One fixed environment source, filtered by finish roughness. Original procedural
// field; three immutable 256x128 masks, no per-paint pixel work or growing cache.
inline void cabinetReflection(juce::Graphics& g, juce::Rectangle<float> area, int response, float opacity)
{
    if (area.isEmpty() || opacity <= 0) return;
    static const std::array<juce::Image, 3> images = []
    {
        std::array<juce::Image, 3> result;
        auto smooth = [](float a, float b, float x)
        { const float t = juce::jlimit(0.0f, 1.0f, (x-a)/(b-a)); return t*t*(3.0f-2.0f*t); };
        for (int finish = 0; finish < 3; ++finish)
        {
            result[size_t(finish)] = juce::Image(juce::Image::ARGB, 256, 128, true);
            juce::Image::BitmapData px(result[size_t(finish)], juce::Image::BitmapData::writeOnly);
            for (int y = 0; y < 128; ++y)
                for (int x = 0; x < 256; ++x)
                {
                    const float u = float(x)/255.0f, v = float(y)/127.0f;
                    float light;
                    if (finish == 0)
                    {
                        // Polished: one window image. Crisp slightly raked upper boundary, then a
                        // long smooth fall downward; across the plane it dies without a drawn edge.
                        const float top = .06f + .05f*u;
                        const float below = juce::jmax(0.0f, v-top);
                        light = smooth(top-.010f,top+.004f,v) * std::exp(-std::pow(below/.40f,1.5f))
                              * smooth(.02f,.075f,u) * (1-smooth(.26f,.92f,u))
                              * (.72f + .28f*std::exp(-below*14.0f));
                    }
                    else if (finish == 1)
                    {
                        // Horizontal hairline: the source is stretched across the brushing into a
                        // tall low-frequency column, with a wide dim skirt either side.
                        const float c = .30f - .07f*v;
                        const float core = (u-c)/.10f, skirt = (u-c)/.34f;
                        light = juce::jmin(1.0f, (.80f*std::exp(-core*core) + .34f*std::exp(-skirt*skirt))
                              * (.62f + .38f*std::exp(-v*v*1.8f)));
                    }
                    else
                    {
                        // Blasted/matte: the same source scattered into one round, soft pool.
                        const float dx = (u-.23f+.035f*v)/.64f, dy = (v+.12f)/1.55f;
                        light = std::exp(-dx*dx-dy*dy) * .68f;
                    }
                    px.setPixelColour(x,y,juce::Colour(0xfff4f4f0).withAlpha(light));
                }
        }
        return result;
    }();
    juce::Graphics::ScopedSaveState saved(g);
    g.setOpacity(opacity);
    g.drawImage(images[size_t(juce::jlimit(0,2,response))],area);
}
// Front-plate response to the fixed upper-left source: one signed field per finish,
// lift where the finish returns the source, tinted shade where it turns away.
// Three immutable 256x128 images built once; used by machine faces only.
inline void machineFaceLight(juce::Graphics& g, juce::Rectangle<float> face, int finish)
{
    if (face.isEmpty()) return;
    // Generate only the finish that is actually installed. A cold
    // settings page has no need for two other reflection maps.
    const auto make = [](int f)
    {
        juce::Image result(juce::Image::ARGB, 256, 128, true);
        if (!result.isValid()) return result;
        juce::Image::BitmapData px(result, juce::Image::BitmapData::writeOnly);
        auto smooth = [](float a, float b, float x)
        { const float t = juce::jlimit(0.0f, 1.0f, (x-a)/(b-a)); return t*t*(3.0f-2.0f*t); };
        const juce::Colour lamp(f == 1 ? 0xfffff5e2 : f == 2 ? 0xfff3f2ec : 0xfff6f8fa);
        const juce::Colour away(f == 1 ? 0xff2b2115 : f == 2 ? 0xff1d1e1c : 0xff181c20);
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 256; ++x)
            {
                const float u = float(x)/255.0f, v = float(y)/127.0f;
                float lift, shade;
                if (f == 0)
                {
                    // Satin hairline: the source smeared across the brushing into one raked
                    // column with a smooth skirt; the far side turns away.
                    const float c = .30f - .06f*v;
                    const float core = (u-c)/.075f, skirt = (u-c)/.28f;
                    lift = (.28f*std::exp(-core*core) + .10f*std::exp(-skirt*skirt))
                         * (.72f + .28f*std::exp(-v*1.6f));
                    shade = .085f*smooth(.48f,1.0f,u)*(.55f+.45f*v) + .035f*smooth(.55f,1.0f,v);
                }
                else if (f == 1)
                {
                    // Smooth coated champagne: a defined window image with a crisp raked
                    // top edge and long fall, higher contrast to the shaded right.
                    const float top = .05f + .06f*u, below = juce::jmax(0.0f, v-top);
                    const float window = smooth(top-.012f,top+.012f,v) * smooth(.035f,.085f,u)
                                       * (1.0f-smooth(.30f,.42f,u)) * std::exp(-std::pow(below/.50f,1.4f));
                    const float halo = (u-.22f)/.32f;
                    lift = .27f*window + .05f*std::exp(-halo*halo);
                    shade = .09f*smooth(.50f,1.0f,u)*(.6f+.4f*v) + .035f*smooth(.6f,1.0f,v);
                }
                else
                {
                    // Blasted pewter: no image of the source, only a broad diffuse tonal roll.
                    const float t = .58f*u + .42f*v, k = t/.40f;
                    lift = .15f*std::exp(-k*k);
                    shade = .08f*smooth(.40f,1.0f,t);
                }
                const float s = juce::jlimit(-.12f, .40f, lift - shade);
                px.setPixelColour(x, y, (s >= 0 ? lamp : away).withAlpha(std::abs(s)));
            }
        return result;
    };
    const auto& layer = [&]() -> const juce::Image&
    {
        if (finish == 1) { static const auto warm = make(1); return warm; }
        if (finish >= 2) { static const auto pewter = make(2); return pewter; }
        static const auto satin = make(0);
        return satin;
    }();
    if (!layer.isValid()) return;
    juce::Graphics::ScopedSaveState saved(g);
    g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
    g.setOpacity(1.0f);
    g.drawImage(layer, face);
}

}
// Mirror-varnished walnut side. Original procedural veneer (no photograph or brand asset),
// built once: dark figured heartwood with pores along the grain. Depth comes from a thick
// amber coat over the wood and a crisp softbox reflection in that coat, not from lightening the wood.
inline void cabinetSideForFinish(juce::Graphics& g, juce::Rectangle<int> box, Skin finish)
{
    if (finish == Skin::modern)
    {
        // Midnight ceramic-glass cheek: flat and cool, one pale glass edge on the lit side.
        if (box.isEmpty()) return;
        const auto r = box.toFloat();
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
        juce::ColourGradient slab(juce::Colour(0xff1a2027), r.getX(), 0, juce::Colour(0xff090c10), r.getRight(), 0, false);
        slab.addColour(.3, juce::Colour(0xff141a20));
        g.setGradientFill(slab); g.fillRect(r);
        detail::textureFill(g, detail::beadTile(), r, .12f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.35f), 0, r.getY(),
            juce::Colours::transparentBlack, 0, r.getY() + juce::jmax(2.0f, r.getHeight() * .04f), false));
        g.fillRect(r);
        g.setColour(juce::Colour(0xffc9d4de).withAlpha(.22f)); g.fillRect(r.getX(), r.getY(), 1.0f, r.getHeight());
        g.setColour(juce::Colours::black.withAlpha(.7f)); g.fillRect(r.getRight() - 2, r.getY(), 2.0f, r.getHeight());
        return;
    }
    if (finish == Skin::titanium)
    {
        const auto r = box.toFloat();
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
        juce::ColourGradient metal(juce::Colour(0xff323b44), r.getX(), 0,
            juce::Colour(0xff10161c), r.getRight(), 0, false);
        metal.addColour(.25, juce::Colour(0xff48535e));
        g.setGradientFill(metal); g.fillRect(r);
        detail::textureFill(g, detail::brushTile(), r, .28f);
        g.setColour(juce::Colour(0xff8fc8ee).withAlpha(.25f));
        g.fillRect(r.getX() + 1, r.getY(), 1.0f, r.getHeight());
        g.setColour(juce::Colours::black.withAlpha(.65f));
        g.fillRect(r.getRight() - 2, r.getY(), 2.0f, r.getHeight());
        return;
    }
    if (box.getWidth() < 2 || box.getHeight() < 2) return;
    static const juce::Image veneer = []
    {
        constexpr int w = 64, h = 1024;
        juce::Image image(juce::Image::RGB, w, h, false);
        juce::Image::BitmapData pixels(image, juce::Image::BitmapData::writeOnly);
        auto hash = [](uint32_t v) { v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; return v ^ (v >> 16); };
        const juce::Colour dark(0xff2c1c12), mid(0xff6c472d), light(0xffa27652), pore(0xff1c120b);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                auto noise = [&hash](float t, uint32_t salt)
                {
                    const int i = int(std::floor(t)); const float f = t-float(i), k = f*f*(3-2*f);
                    const float a = float(hash(uint32_t(i)^salt)&65535u)/65535.0f;
                    const float b = float(hash(uint32_t(i+1)^salt)&65535u)/65535.0f;
                    return a+(b-a)*k;
                };
                const float fx = float(x), fy = float(y);
                // Wandering growth rings: wide slow bends plus a slow phase drift give
                // irregular cathedral figure instead of parallel or mirrored stripes.
                const float bend = 14.0f*(noise(fy*.0045f,0x13215u)-.5f)
                                 + 3.0f*(noise(fy*.021f,0x52143u)-.5f);
                const float figure = (fx+bend)*.085f + 1.6f*noise(fy*.0022f+fx*.004f,0x6d2b1u);
                const float late = std::pow(1.0f-std::abs(std::sin(juce::MathConstants<float>::pi*figure)), 6.0f);
                const float fibre = noise((fx+bend)*.22f,0xa7831u);
                const float body = noise(fy*.0029f+fx*.018f,0xb4529u);
                const float sheen = noise(fy*.045f,0x3c6efu);
                auto c = dark.interpolatedWith(mid,.36f+.44f*body)
                             .interpolatedWith(light,fibre*fibre*(.16f+.12f*sheen)*(1-late))
                             .interpolatedWith(pore,late*.55f);
                if ((hash(uint32_t(x)*73856093u ^ uint32_t(y/9)*19349663u)&1023u)<10u)
                    c = c.interpolatedWith(pore,.075f);
                const float fleck = float(hash(uint32_t(x + y * w) * 2654435761u) & 255u) / 255.0f - .5f;
                pixels.setPixelColour(x, y, fleck > 0 ? c.brighter(fleck * .025f) : c.darker(-fleck * .035f));
            }
        return image;
    }();
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box); g.setOpacity(1.0f);
    const auto r = box.toFloat();
    g.drawImage(veneer, r);
    // Thick amber clear coat; the panel's far edge turns away from the room light.
    g.setColour(juce::Colour(0xff472708).withAlpha(.04f)); g.fillRect(r);
    juce::ColourGradient coat(juce::Colours::black.withAlpha(.24f), r.getX(), 0,
                              juce::Colours::black.withAlpha(.40f), r.getRight(), 0, false);
    coat.addColour(.18, juce::Colours::transparentBlack);
    coat.addColour(.65, juce::Colours::black.withAlpha(.16f));
    g.setGradientFill(coat); g.fillRect(r);
    // A single broad room image on the smooth varnish; warm grain remains visible below it.
    const juce::Colour lamp(0xfffff4e4);
    detail::cabinetReflection(g, r, 0, .18f);
    // The coat bends over the inner arris, leaving a dark contact seam beside the rack.
    const float returnWidth = juce::jmin(4.0f, r.getWidth() * .18f);
    g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, r.getRight() - returnWidth, 0,
        juce::Colours::black.withAlpha(.68f), r.getRight(), 0, false));
    g.fillRect(r.withTrimmedLeft(r.getWidth() - returnWidth));
    // Top and bottom fall into cabinet shadow; edges: one polished arris, one dark return.
    const float fade = juce::jmax(2.0f, r.getHeight() * .03f);
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.4f), 0, r.getY(),
        juce::Colours::transparentBlack, 0, r.getY() + fade, false)); g.fillRect(r.withHeight(fade));
    g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, 0, r.getBottom() - fade,
        juce::Colours::black.withAlpha(.45f), 0, r.getBottom(), false)); g.fillRect(r.withTrimmedTop(r.getHeight() - fade));
    g.setColour(juce::Colour(0xff6a4428).withAlpha(.5f)); g.fillRect(r.getX(), r.getY(), r.getWidth(), .7f);
    g.setColour(lamp.withAlpha(.30f)); g.fillRect(r.getX(), r.getY(), 1.0f, r.getHeight());
    g.setColour(juce::Colours::black.withAlpha(.3f)); g.fillRect(r.getX() + 1.0f, r.getY(), 1.0f, r.getHeight());
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.fillRect(r.getRight() - 1.0f, r.getY(), 1.0f, r.getHeight());
    g.setGradientFill(juce::ColourGradient(lamp.withAlpha(.16f), r.getX(), 0,
        juce::Colours::transparentWhite, r.getX() + juce::jmin(3.0f, r.getWidth() * .15f), 0, false));
    g.fillRect(r.withWidth(juce::jmin(3.0f, r.getWidth() * .15f)));
}
inline void cabinetSide(juce::Graphics& g, juce::Rectangle<int> box)
{
    cabinetSideForFinish(g, box, currentSkin());
}
// Turned aluminium: angular softbox reflections and concentric tool marks.
// The light stays fixed as the control moves; only its real pointer rotates.
inline void turnedCap(juce::Graphics& g, juce::Rectangle<float> face, bool enabled)
{
    if (face.getWidth() < 3) return;
    struct Cap { int width, height; bool enabled; juce::Image image; };
    static std::vector<Cap> caps; // Message-thread drawing only; bounded raster cache.
    const int width = juce::jmax(1, int(std::ceil(face.getWidth() * 2)));
    const int height = juce::jmax(1, int(std::ceil(face.getHeight() * 2)));
    for (const auto& cap : caps)
        if (cap.width == width && cap.height == height && cap.enabled == enabled)
        { g.drawImage(cap.image, face); return; }
    juce::Image image(juce::Image::ARGB, width, height, true);
    {
        juce::Image::BitmapData pixels(image, juce::Image::BitmapData::writeOnly);
        auto hash = [](unsigned k) { k *= 2654435761u; k ^= k >> 15; k *= 2246822519u; k ^= k >> 13; return float(k & 1023u) / 1023.0f; };
        const float cx = width * .5f, cy = height * .5f;
        const float outer = juce::jmin(width, height) * .5f - .5f;
        const float lipPx = outer * .84f;                      // turned face / chamfer step
        const float lx = -.42f, ly = -.52f, lz = .74f;         // fixed upper-left softbox, screen space
        const float hn = std::sqrt(lx * lx + ly * ly + (lz + 1) * (lz + 1));
        const float hx = lx / hn, hy = ly / hn, hz = (lz + 1) / hn;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
            {
                const float dx = x + .5f - cx, dy = y + .5f - cy;
                const float d = std::sqrt(dx * dx + dy * dy);
                const float cover = juce::jlimit(0.0f, 1.0f, outer - d + .5f);
                if (cover <= 0) continue;
                const float r = d / outer;
                const float rx = d > 1e-3f ? dx / d : 0.0f, ry = d > 1e-3f ? dy / d : 0.0f;
                // Blend gently convex face normal into a rounded 40-60 degree chamfer.
                const float onBevel = juce::jlimit(0.0f, 1.0f, (d - lipPx) * .9f + .5f);
                const float bevelT = juce::jlimit(0.0f, 1.0f, (d - lipPx) / juce::jmax(1.0f, outer - lipPx));
                const float tilt = (1 - onBevel) * r * .2f + onBevel * (.48f + .42f * bevelT);
                const float nx = rx * tilt, ny = ry * tilt, nz = std::sqrt(1 - tilt * tilt);
                const float diffuse = juce::jmax(0.0f, nx * lx + ny * ly + nz * lz);
                const float nh = juce::jmax(0.0f, nx * hx + ny * hy + nz * hz);
                // Irregular lathe rings: incommensurate sines plus interpolated per-groove hash.
                const float groove = d * .85f; const unsigned gi = unsigned(groove);
                const float gf = groove - float(gi), gs = gf * gf * (3 - 2 * gf);
                const float pitch = hash(gi) + (hash(gi + 1) - hash(gi)) * gs;
                float ring = .42f * std::sin(d * 2.07f + .7f) + .26f * std::sin(d * 3.41f + 1.9f)
                           + .14f * std::sin(d * 5.17f + .3f) + .36f * (pitch - .5f) * 2;
                ring *= .78f + .22f * (rx * .6f - ry * .8f);   // slight off-axis cut variation
                // Anisotropic turned-metal sheen: broad lobe across rings, biased to the lit side.
                const float th = -ry * hx + rx * hy;
                const float aniso = std::exp(-th * th * 24.0f) * std::pow(nh, 16.0f) * (1 + .10f * ring);
                const float soft = std::pow(nh, 14.0f);
                const float grain = (hash(unsigned(x) * 7919u + unsigned(y) * 104729u) - .5f) * .010f;
                const float albedo = (1 - onBevel) * (.64f * (1 + .020f * ring)) + onBevel * .64f + grain * onBevel;
                float v = albedo * (.28f + .56f * diffuse)
                        + (1 - onBevel) * (.38f * aniso + .10f * soft)
                        + onBevel * .63f * soft;
                v -= .22f * std::exp(-((d - lipPx) * (d - lipPx)) * .7f);       // cut step shadow
                v += .07f * std::exp(-((d - lipPx - 1.4f) * (d - lipPx - 1.4f)) * .6f) * diffuse; // lip catch
                v *= 1 - .3f * juce::jlimit(0.0f, 1.0f, (d - (outer - 1.6f)) / 1.6f);  // outer edge occlusion
                float red = v * 1.005f, green = v, blue = v * .985f + .018f * (1 - diffuse);
                if (!enabled)
                {
                    const float q = .40f + (v - .40f) * .42f;
                    red = q * .98f; green = q; blue = q * 1.01f;
                }
                pixels.setPixelColour(x, y, juce::Colour::fromFloatRGBA(juce::jlimit(0.0f, 1.0f, red),
                    juce::jlimit(0.0f, 1.0f, green), juce::jlimit(0.0f, 1.0f, blue), cover));
            }
    }
    if (caps.size() == 12) caps.erase(caps.begin());
    caps.push_back({width, height, enabled, image});
    g.drawImage(image, face);
}
// Raised graphite plate: light from above, faint brushed grain, specular top edge.
inline void chassis(juce::Graphics& g, juce::Rectangle<int> box)
{
    if (box.getWidth() < 4 || box.getHeight() < 4) return;
    // The largest corner radius is 10 px. When the whole dirty region
    // lies beyond the chamfer, a second rounded path mask is redundant.
    // Keep material coordinates anchored to the full chassis, including
    // when the status display and the scrolling rack share one frame.
    // A wide rack stops just inside the straight side rails. Only the
    // corners need the full 12px clearance; the straight bevel fits in 4.
    const auto clip = g.getClipBounds();
    const bool interior = box.getWidth() > 24 && box.getHeight() > 24
        && (box.reduced(4, 12).contains(clip) || box.reduced(12, 4).contains(clip));
    if (modern())
    {
        // Midnight graphite enclosure: flat satin, squarer corners, one pale glass edge; cards lift by tone.
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
        const auto r = box.toFloat();
        const float shortSide = juce::jmin(r.getWidth(), r.getHeight());
        const float scale = juce::jlimit(0.0f, 1.0f, (shortSide - 90.0f) / 450.0f);
        const float rad = juce::jlimit(3.0f, 6.0f, shortSide * .04f);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff1d242c).interpolatedWith(juce::Colour(0xff0e1318), scale), 0, r.getY(),
            juce::Colour(0xff11161b).interpolatedWith(juce::Colour(0xff05070a), scale), 0, r.getBottom(), false));
        if (interior) g.fillRect(r);
        else
        {
            juce::Path shape; shape.addRoundedRectangle(r.reduced(.5f), rad);
            g.fillPath(shape);
            g.reduceClipRegion(shape);
        }
        detail::textureFill(g, detail::beadTile(), r, .14f);
        if (interior) return;
        g.setColour(juce::Colour(0xffc9d4de).withAlpha(.10f + .06f * scale));
        g.fillRect(r.getX() + rad, r.getY() + 1.0f, juce::jmax(0.0f, r.getWidth() - 2.0f * rad), 1.0f);
        g.setColour(juce::Colour(0xffc9d4de).withAlpha(.06f));
        g.drawRoundedRectangle(r.reduced(1.5f), juce::jmax(1.0f, rad - 1.0f), .75f);
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.drawRoundedRectangle(r.reduced(.5f), rad, 1.0f);
        return;
    }
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
    const auto r = box.toFloat();
    const float shortSide = juce::jmin(r.getWidth(), r.getHeight());
    // 0 for compact cards, 1 for the full window. The window plate sits darker and deeper so
    // nested cards lift by tone, not by competing rims, and the master dial stays the focal object.
    const float scale = juce::jlimit(0.0f, 1.0f, (shortSide - 90.0f) / 450.0f);
    const float rad = juce::jlimit(4.0f, 10.0f, shortSide * .07f);
    const auto lit = juce::Colour(titanium() ? 0xff23292f : 0xff25282b).interpolatedWith(juce::Colour(titanium() ? 0xff12171c : 0xff141616), scale);
    const auto shade = juce::Colour(titanium() ? 0xff0f1318 : 0xff121416).interpolatedWith(juce::Colour(titanium() ? 0xff04070a : 0xff050606), scale);
    // Anodized body: light falls from the upper left, so the gradient runs diagonally.
    juce::ColourGradient body(lit, r.getX(), r.getY(), shade, r.getX() + r.getWidth() * .3f, r.getBottom(), false);
    body.addColour(.5, lit.interpolatedWith(shade, .6f));
    g.setGradientFill(body);
    if (interior) g.fillRect(r);
    else
    {
        juce::Path shape; shape.addRoundedRectangle(r.reduced(.5f), rad);
        g.fillPath(shape);
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawRoundedRectangle(r.reduced(.5f), rad, 1.0f);
        g.reduceClipRegion(shape);
    }
    // The full enclosure has a polished coat; smaller graphite cards scatter the same room light.
    if (titanium()) detail::textureFill(g, detail::beadTile(), r, .30f);
    else detail::cabinetReflection(g, r, scale > .65f ? 0 : 2, .12f + .08f*scale);
    if (interior) return;
    // Machined chamfer: light catches the upper left edge and dies toward the lower right.
    g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.12f + .07f * scale), r.getX(), r.getY(),
        juce::Colours::white.withAlpha(.015f), r.getRight(), r.getBottom(), false));
    g.drawRoundedRectangle(r.reduced(1.5f), juce::jmax(1.0f, rad - 1.0f), 1.0f);
    if (r.getWidth() * .7f > rad + 8.0f)
    {
        g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.1f), r.getX() + rad, r.getY(),
            juce::Colours::transparentWhite, r.getX() + r.getWidth() * .7f, r.getY(), false));
        g.drawLine(r.getX() + rad, r.getY() + 2.0f, r.getX() + r.getWidth() * .7f, r.getY() + 2.0f, 1.0f);
    }
}
// Large cabinet planes under the one fixed upper-left softbox shared with the cheeks and caps.
// header: neutral black piano lacquer (primed, painted, polished), so the softbox appears as one
// coherent reflection with a hard upper boundary against a truly black body. lane/master:
// bead-blasted graphite aluminium standing proud of the backplane; the blast spreads the same light
// into a calm wash and only the cut chamfer stays crisp. backplane: recessed black satin well.
// Individual mixer plates stand above the recessed desk, lit from the upper left.
// Selection changes the tone; each module keeps its physical finish.
enum class StripRole { input, channel, master, rack };
inline void consoleStripSurface(juce::Graphics& g, juce::Rectangle<int> box, StripRole role, bool selected)
{
    if (box.getWidth() < 8 || box.getHeight() < 8) return;
    using juce::Colour; namespace Colours = juce::Colours;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
    const bool master = role == StripRole::master, warm = role == StripRole::input, rack = role == StripRole::rack;
    if (modern())
    {
        // Flat satin slate modules on an ink desk; hierarchy by tone and a pale glass hairline.
        g.setColour(Colour(0xff04060a)); g.fillRect(box);
        const auto m = box.toFloat().withTrimmedLeft(1.f).withTrimmedRight(master ? 3.f : 2.f).withTrimmedBottom(1.f);
        Colour top(warm ? 0xff282c32 : master ? 0xff26313b : 0xff222a33), bottom(warm ? 0xff171a1f : master ? 0xff151c23 : 0xff141a20);
        if (rack) { top = Colour(0xff1d242c); bottom = Colour(0xff12171c); }
        if (selected) { top = top.interpolatedWith(Colour(0xff4d5a68), .22f); bottom = bottom.interpolatedWith(Colour(0xff4d5a68), .14f); }
        juce::Path shape; shape.addRoundedRectangle(m, 2.0f);
        g.setGradientFill(juce::ColourGradient(top, 0, m.getY(), bottom, 0, m.getBottom(), false));
        g.fillPath(shape); g.reduceClipRegion(shape);
        detail::textureFill(g, detail::beadTile(), m, .12f);
        g.setColour(Colour(0xffc9d4de).withAlpha(master ? .30f : rack ? .12f : .18f)); g.fillRect(m.getX(), m.getY(), m.getWidth(), 1.f);
        if (selected) { g.setColour(accent.withAlpha(.55f)); g.fillRect(m.getX() + 6, m.getY() + 2, m.getWidth() - 12, 1.5f); }
        g.setColour(Colours::white.withAlpha(.04f)); g.fillRect(m.getX(), m.getY(), 1.f, m.getHeight());
        g.setColour(Colours::black.withAlpha(.5f)); g.fillRect(m.getX(), m.getBottom() - 1.f, m.getWidth(), 1.f);
        g.fillRect(m.getRight() - 1.f, m.getY(), 1.f, m.getHeight());
        return;
    }
    g.setColour(Colour(0xff08090a)); g.fillRect(box);
    const auto plate = box.toFloat().withTrimmedLeft(1.f).withTrimmedRight(master ? 3.f : 2.f).withTrimmedBottom(1.f);
    Colour top(titanium() ? warm ? 0xff2c3238 : master ? 0xff283038 : 0xff2f353b : warm ? 0xff343330 : master ? 0xff2f3436 : 0xff35393b);
    Colour bottom(titanium() ? warm ? 0xff1b2025 : master ? 0xff171c21 : 0xff1d2227 : warm ? 0xff201f1d : master ? 0xff1b1e20 : 0xff222527);
    if (selected) { top = top.interpolatedWith(Colour(0xff4a5052), .25f); bottom = bottom.interpolatedWith(Colour(0xff4a5052), .15f); }
    juce::Path shape; shape.addRoundedRectangle(plate, 2.5f);
    juce::ColourGradient body(top, plate.getX(), plate.getY(), bottom, plate.getX() + plate.getWidth() * .35f, plate.getBottom(), false);
    body.addColour(.45, top.interpolatedWith(bottom, .55f));
    g.setGradientFill(body); g.fillPath(shape); g.reduceClipRegion(shape);
    if (master) detail::textureFill(g, detail::brushTile(), plate, .50f);
    else detail::textureFill(g, detail::beadTile(), plate, rack ? .30f : .45f);
    g.setGradientFill(juce::ColourGradient(Colours::white.withAlpha(.045f), 0, plate.getY() + 1,
        Colours::transparentWhite, 0, plate.getY() + juce::jmin(60.f, plate.getHeight() * .25f), false));
    g.fillRect(plate);
    const float lit = master ? .26f : rack ? .12f : .18f;
    g.setGradientFill(juce::ColourGradient(Colours::white.withAlpha(lit), plate.getX(), 0,
        Colours::white.withAlpha(lit * .3f), plate.getRight(), 0, false));
    g.fillRect(plate.getX(), plate.getY(), plate.getWidth(), 1.f);
    g.setGradientFill(juce::ColourGradient(Colours::white.withAlpha(lit * .6f), 0, plate.getY(),
        Colours::transparentWhite, 0, plate.getBottom(), false));
    g.fillRect(plate.getX(), plate.getY(), 1.f, plate.getHeight());
    g.setColour(Colours::black.withAlpha(.45f)); g.fillRect(plate.getRight() - 1.f, plate.getY(), 1.f, plate.getHeight());
    g.setColour(Colours::black.withAlpha(.55f)); g.fillRect(plate.getX(), plate.getBottom() - 1.f, plate.getWidth(), 1.f);
    if (master)
    {
        g.setColour(Colours::black.withAlpha(.30f)); g.fillRect(plate.getX() + 1, plate.getY() + 1, plate.getWidth() - 2, 1.f);
        g.setColour(Colours::white.withAlpha(.06f)); g.fillRect(plate.getX() + 1, plate.getY() + 2, plate.getWidth() - 2, .5f);
    }
}
enum class RackRole { header, lane, master, backplane };
inline void rackFace(juce::Graphics& g, juce::Rectangle<int> box, RackRole role)
{
    if (modern())
    {
        // Midnight glass desk and slate-ceramic modules: flat planes, tight radii, a pale hairline in place of a chamfer.
        if (box.getWidth() < 24 || box.getHeight() < 24) return;
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
        const auto r = box.toFloat();
        const juce::Colour edge(0xffc9d4de);
        if (role == RackRole::backplane)
        {
            juce::Path well; well.addRoundedRectangle(r.reduced(.5f), 5.0f);
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xff05080b), 0, r.getY(), juce::Colour(0xff0e1419), 0, r.getBottom(), false));
            g.fillPath(well); g.reduceClipRegion(well);
            const float drop = juce::jmin(12.0f, r.getHeight() * .15f);
            g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.5f), 0, r.getY(),
                juce::Colours::transparentBlack, 0, r.getY() + drop, false)); g.fillRect(r.withHeight(drop));
            g.setColour(edge.withAlpha(.07f)); g.fillRect(r.getX() + 6.0f, r.getBottom() - 2.0f, r.getWidth() - 12.0f, 1.0f);
            g.setColour(juce::Colours::black.withAlpha(.85f)); g.drawRoundedRectangle(r.reduced(.5f), 5.0f, 1.0f);
            return;
        }
        const bool header = role == RackRole::header, master = role == RackRole::master;
        const float rad = header ? 4.0f : 5.0f;
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.fillRoundedRectangle(r, rad);
        const auto plate = r.withTrimmedRight(1.0f).withTrimmedBottom(2.0f);
        juce::Path shape; shape.addRoundedRectangle(plate, rad); g.reduceClipRegion(shape);
        g.setGradientFill(juce::ColourGradient(juce::Colour(header ? 0xff131a21 : master ? 0xff27313b : 0xff212932), 0, plate.getY(),
            juce::Colour(header ? 0xff06090c : master ? 0xff161d24 : 0xff141a20), 0, plate.getBottom(), false));
        g.fillRect(plate);
        detail::textureFill(g, detail::beadTile(), plate, header ? .06f : .16f);
        if (header) detail::cabinetReflection(g, plate, 0, .09f);
        g.setColour(edge.withAlpha(header ? .26f : .15f)); g.fillRect(plate.getX() + rad, plate.getY(), plate.getWidth() - 2.0f * rad, 1.0f);
        g.setColour(edge.withAlpha(.07f)); g.drawRoundedRectangle(plate.reduced(1.5f), rad - 1.0f, .75f);
        g.setColour(juce::Colours::black.withAlpha(.75f)); g.drawRoundedRectangle(plate.reduced(.5f), rad, 1.0f);
        return;
    }
    if (titanium())
    {
        if (box.isEmpty()) return;
        const auto r = box.toFloat();
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
        const bool recess = role == RackRole::backplane;
        g.setGradientFill(juce::ColourGradient(juce::Colour(recess ? 0xff090d13 : 0xff2e363e), r.getX(), r.getY(),
            juce::Colour(recess ? 0xff141a21 : 0xff171e25), r.getRight(), r.getBottom(), false));
        g.fillRoundedRectangle(r, recess ? 8.0f : 3.0f);
        detail::textureFill(g, detail::beadTile(), r, .32f);
        g.setColour(juce::Colour(0xff8fc8ee).withAlpha(.22f));
        g.drawRoundedRectangle(r.reduced(1.0f), recess ? 7.0f : 2.0f, .75f);
        return;
    }
    if (box.getWidth() < 24 || box.getHeight() < 24) return;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box); g.setOpacity(1.0f);
    const auto r = box.toFloat();
    const juce::Colour lamp(0xfff7f5f1);
    if (role == RackRole::backplane)
    {
        juce::Path well; well.addRoundedRectangle(r.reduced(.5f), 8.0f);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff0c1015), 0, r.getY(),
            juce::Colour(0xff181d23), 0, r.getBottom(), false));
        g.fillPath(well); g.reduceClipRegion(well);
        detail::textureFill(g, detail::beadTile(), r, .55f);
        // Matte paint spreads the softbox into one broad, dim pool.
        const float spread = juce::jmax(r.getWidth(), r.getHeight()) * .6f;
        g.setGradientFill(juce::ColourGradient(lamp.withAlpha(.02f), r.getX() + r.getWidth() * .3f, r.getY(),
            lamp.withAlpha(0.0f), r.getX() + r.getWidth() * .3f + spread, r.getY(), true));
        g.fillRect(r);
        // The header overhang and left wall shade the well; the far lip catches a little light.
        const float drop = juce::jmin(16.0f, r.getHeight() * .2f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.5f), 0, r.getY(),
            juce::Colours::transparentBlack, 0, r.getY() + drop, false)); g.fillRect(r.withHeight(drop));
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.3f), r.getX(), 0,
            juce::Colours::transparentBlack, r.getX() + 10.0f, 0, false)); g.fillRect(r.withWidth(10.0f));
        g.setColour(lamp.withAlpha(.05f)); g.fillRect(r.getX() + 8.0f, r.getBottom() - 2.0f, r.getWidth() - 16.0f, 1.0f);
        g.setColour(juce::Colours::black.withAlpha(.85f)); g.drawRoundedRectangle(r.reduced(.5f), 8.0f, 1.0f);
        return;
    }
    const bool lacquer = role == RackRole::header, warm = role == RackRole::master;
    const float rad = lacquer ? 6.0f : 9.0f;
    // The plate stands proud; its lower and right returns leave a contact seam on the plane beneath.
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.fillRoundedRectangle(r, rad);
    const auto plate = r.withTrimmedRight(1.0f).withTrimmedBottom(2.0f);
    juce::Path shape; shape.addRoundedRectangle(plate, rad);
    g.reduceClipRegion(shape);
    if (lacquer)
    {
        // Truly black, neutral body; depth comes from the reflection, not from a lifted base.
        juce::ColourGradient body(juce::Colour(0xff111212), plate.getX(), plate.getY(),
            juce::Colour(0xff030404), plate.getX() + plate.getWidth() * .55f, plate.getBottom(), false);
        g.setGradientFill(body); g.fillRect(plate);
        // One coherent environment reflection in the clear coat over the opaque black finish.
        detail::cabinetReflection(g, plate, 0, .23f);
        // Faint lower-right return of the room, broad and very dim.
        g.setGradientFill(juce::ColourGradient(lamp.withAlpha(.035f), plate.getRight(), plate.getBottom(),
            lamp.withAlpha(0.0f), plate.getRight() - plate.getWidth() * .25f, plate.getBottom(), true));
        g.fillRect(plate);
        // The coat rolls over the upper and left arrises as a bright continuous edge.
        g.setGradientFill(juce::ColourGradient(lamp.withAlpha(.20f), 0, plate.getY() + 1.0f,
            lamp.withAlpha(0.0f), 0, plate.getY() + 4.0f, false));
        g.fillRect(plate.withHeight(4.0f));
    }
    else
    {
        // Bead-blasted anodized graphite: neutral (master a touch warmer), a broad diffuse pool.
        const juce::Colour lit(warm ? 0xff43413b : 0xff383d40), shade(warm ? 0xff282725 : 0xff202528);
        juce::ColourGradient body(lit, plate.getX(), plate.getY(), shade,
            plate.getX() + plate.getWidth() * .35f, plate.getBottom(), false);
        body.addColour(.45, lit.interpolatedWith(shade, .5f));
        g.setGradientFill(body); g.fillRect(plate);
        detail::textureFill(g, detail::beadTile(), plate, .6f);
        // Rough graphite spreads the same environment into a gentle diffuse field.
        detail::cabinetReflection(g, plate, 2, warm ? .09f : .10f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, plate.getX() + plate.getWidth() * .45f, plate.getY(),
            juce::Colours::black.withAlpha(.12f), plate.getRight(), plate.getBottom(), false));
        g.fillRect(plate);
    }
    // Cut chamfer: a crisp machined band lit at the upper left, turning dark at the lower right,
    // then a fine contact seam where the plate face begins.
    {
        juce::ColourGradient bevel(lamp.withAlpha(.38f), plate.getX(), plate.getY(),
            juce::Colours::black.withAlpha(.55f), plate.getRight(), plate.getBottom(), false);
        bevel.addColour(.35, lamp.withAlpha(lacquer ? .10f : .08f));
        bevel.addColour(.6, juce::Colours::black.withAlpha(.25f));
        g.setGradientFill(bevel); g.strokePath(shape, juce::PathStrokeType(3.0f));
        g.setColour(juce::Colours::black.withAlpha(.45f));
        g.drawRoundedRectangle(plate.reduced(2.0f), juce::jmax(1.0f, rad - 1.5f), .7f);
    }
    const float span = plate.getWidth() - 2.0f * rad;
    g.setGradientFill(juce::ColourGradient(lamp.withAlpha(lacquer ? .55f : .30f), plate.getX() + rad, 0,
        lamp.withAlpha(.05f), plate.getRight() - rad, 0, false));
    g.fillRect(plate.getX() + rad, plate.getY(), span, 1.0f);
    g.setGradientFill(juce::ColourGradient(juce::Colours::transparentBlack, 0, plate.getBottom() - 4.0f,
        juce::Colours::black.withAlpha(.5f), 0, plate.getBottom(), false));
    g.fillRect(plate.withTrimmedTop(plate.getHeight() - 4.0f));
    g.setColour(lamp.withAlpha(.06f)); g.fillRect(plate.getX() + rad, plate.getBottom() - 1.0f, span, .6f);
    g.setColour(juce::Colours::black.withAlpha(.8f)); g.drawRoundedRectangle(plate.reduced(.5f), rad, 1.0f);
}
// Dark enamel control fascia with warm anodized header. Deterministic; intended to be
// painted once into a 2x cached juce::Image and blitted in paint().
inline void controlFascia (juce::Graphics& g, juce::Rectangle<int> area, bool warm, float headerHeight = 0.f)
{
    using juce::Colour;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(area);
    if (area.getWidth() < 32 || area.getHeight() < 32)
    {
        g.setColour (Colour (0xff1a1917));
        g.fillRect (area);
        return;
    }

    const auto r = area.toFloat();
    const float rad = 7.0f;

    // Machined cut perimeter: dark groove with a faint lower lip catching light.
    g.setColour (Colour (0xff070706));
    g.fillRoundedRectangle (r, rad);
    g.setColour (Colour (0x12ffffff));
    g.drawRoundedRectangle (r.reduced (0.5f).translated (0.0f, 0.5f), rad, 1.0f);

    // Enamel body: low-chroma graphite, keeps existing ivory/muted ink legible.
    const auto body = r.reduced (2.0f);
    const float br = rad - 1.5f;
    g.setGradientFill (juce::ColourGradient (Colour (warm ? 0xff121315 : 0xff111315), body.getX(), body.getY(),
                                             Colour (0xff050607), body.getX(), body.getBottom(), false));
    g.fillRoundedRectangle (body, br);

    // Polished black body: the same wide upper-left source, with the centre kept deep.
    {
        juce::Graphics::ScopedSaveState reflectionState(g);
        juce::Path coat; coat.addRoundedRectangle(body, br); g.reduceClipRegion(coat);
        detail::softboxReflection(g, { body.getX() + 2.0f, body.getY() + 3.0f,
            body.getWidth() * .58f, body.getHeight() * .44f }, Colour(0xfff7f5f1), .07f);
    }

    // Neutral bead-blasted aluminium header; existing dimensions end above the measurement well.
    const float hh = juce::jmin(body.getHeight(), headerHeight > 0.f ? headerHeight
        : juce::jlimit (40.0f, 84.0f, body.getHeight() * 0.22f));
    const auto head = body.withHeight (hh);
    juce::Path hp;
    hp.addRoundedRectangle (head.getX(), head.getY(), head.getWidth(), head.getHeight(), br, br, true, true, false, false);
    g.setGradientFill (juce::ColourGradient (Colour (warm ? 0xff343536 : 0xff34383b), head.getX(), head.getY(),
                                             Colour (warm ? 0xff242527 : 0xff232629), head.getX(), head.getBottom(), false));
    g.fillPath (hp);
    {
        // Shared fine isotropic blast, distinct from both brushed machines and black clearcoat.
        juce::Graphics::ScopedSaveState ss (g);
        g.reduceClipRegion (hp);
        detail::textureFill(g, detail::beadTile(), head, .42f);
    }

    // Engraved identity frame inside the header: cut line plus offset light edge.
    const auto plate = head.reduced (6.0f, 6.0f);
    g.setColour (Colour (0x16ffffff));
    g.drawRoundedRectangle (plate.translated (0.0f, 1.0f), 3.0f, 0.8f);
    g.setColour (Colour (0x99080706));
    g.drawRoundedRectangle (plate, 3.0f, 0.8f);

    // Header-to-body chamfer, top coat highlight and bottom shade.
    g.setColour (Colour (0xcc0a0908));
    g.fillRect (head.getX() + 1.0f, head.getBottom() - 1.0f, head.getWidth() - 2.0f, 1.0f);
    g.setColour (Colour (0x10ffffff));
    g.fillRect (head.getX() + 1.0f, head.getBottom(), head.getWidth() - 2.0f, 1.0f);
    g.setColour (Colour (0x1cffffff));
    g.fillRect (body.getX() + br, body.getY(), body.getWidth() - 2.0f * br, 1.0f);
    g.setColour (Colour (0x40000000));
    g.fillRect (body.getX() + br, body.getBottom() - 1.0f, body.getWidth() - 2.0f * br, 1.0f);

    // Countersunk corner screws, fixed slot angle (deterministic).
    auto screw = [&g] (float cx, float cy)
    {
        const float s = 3.5f;
        g.setColour (Colour (0xff0a0a09));
        g.fillEllipse (cx - s - 1.0f, cy - s - 1.0f, (s + 1.0f) * 2.0f, (s + 1.0f) * 2.0f);
        g.setGradientFill (juce::ColourGradient (Colour (0xff6e695f), cx - s, cy - s, Colour (0xff2c2a26), cx + s, cy + s, false));
        g.fillEllipse (cx - s, cy - s, s * 2.0f, s * 2.0f);
        g.setColour (Colour (0xcc0d0c0b));
        g.drawLine (cx - s * 0.7f, cy + s * 0.35f, cx + s * 0.7f, cy - s * 0.35f, 1.0f);
    };
    screw (body.getX() + 9.0f, body.getY() + 9.0f);
    screw (body.getRight() - 9.0f, body.getY() + 9.0f);
    screw (body.getX() + 9.0f, body.getBottom() - 9.0f);
    screw (body.getRight() - 9.0f, body.getBottom() - 9.0f);
}
// Quiet recessed well: low contrast so labels drawn over it stay readable.
inline void inset(juce::Graphics& g, juce::Rectangle<int> box)
{
    if (box.getWidth() < 4 || box.getHeight() < 4) return;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box);
    const auto r = box.toFloat();
    if (modern())
    {
        // Flat ink-glass well with a single pale slate rim; the wall shadow is kept off the legend line.
        const float mrad = juce::jlimit(2.0f, 4.0f, juce::jmin(r.getWidth(), r.getHeight()) * .15f);
        juce::Path pit; pit.addRoundedRectangle(r.reduced(.5f), mrad);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff04070a), 0, r.getY(), juce::Colour(0xff0b1015), 0, r.getBottom(), false));
        g.fillPath(pit);
        g.setColour(juce::Colour(0xff9aa8b6).withAlpha(.18f)); g.drawRoundedRectangle(r.reduced(.5f), mrad, .75f);
        g.reduceClipRegion(pit);
        const float depth = juce::jlimit(2.0f, 5.0f, r.getHeight() * .15f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.45f), 0, r.getY(),
            juce::Colours::transparentBlack, 0, r.getY() + depth, false)); g.fillRect(r.withHeight(depth));
        return;
    }
    const float rad = juce::jlimit(3.0f, 7.0f, juce::jmin(r.getWidth(), r.getHeight()) * .25f);
    juce::Path well; well.addRoundedRectangle(r.reduced(.5f), rad);
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xff10100e), r.getX(), r.getY(),
        juce::Colour(0xff1b1b17), r.getX(), r.getBottom(), false));
    g.fillPath(well);
    g.setColour(juce::Colour(0xff090908)); g.drawRoundedRectangle(r.reduced(.5f), rad, 1.0f);
    g.reduceClipRegion(well);
    // The upper and left walls fall into shadow under the same upper-left light as the chassis.
    const float depth = juce::jlimit(2.0f, 6.0f, r.getHeight() * .18f);
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.38f), 0, r.getY(),
        juce::Colours::transparentBlack, 0, r.getY() + depth, false));
    g.fillRect(r.withHeight(depth));
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.16f), r.getX(), 0,
        juce::Colours::transparentBlack, r.getX() + depth, 0, false));
    g.fillRect(r.withWidth(depth));
    // The far lip catches light: one hairline on the bottom wall, kept dim beneath text.
    g.setColour(juce::Colours::white.withAlpha(.06f));
    g.drawLine(r.getX() + rad, r.getBottom() - 1.5f, r.getRight() - rad, r.getBottom() - 1.5f, 1.0f);
}
// Machine shell: fine hairline aluminium, piano-lacquer mounting ears,
// polished fasteners and a recessed editor bay. Cache this static drawing in
// the owning component; vendor editors remain independent child components.
enum class MachineFinish { aluminium, champagne, pewter };
inline MachineFinish machineFinish(const juce::String& builtin)
{
    if (builtin == "Warmth" || builtin == "harmonic-color-4x" || builtin == "harmonic-color-8x") return MachineFinish::champagne;
    if (builtin == "crossfeed" || builtin == "matrix-ir") return MachineFinish::pewter;
    return MachineFinish::aluminium;
}
inline void machineShell(juce::Graphics& g, juce::Rectangle<int> box, MachineFinish finish = MachineFinish::aluminium, float faceHeight = 72)
{
    if (box.getWidth() < 100 || box.getHeight() < 100) return;
    const auto& beads = detail::beadTile();
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box); g.setOpacity(1.0f);
    const auto r = box.toFloat();
    const float ear = juce::jlimit(30.0f, 38.0f, r.getWidth() * .03f);
    const bool warm = finish == MachineFinish::champagne, blasted = finish == MachineFinish::pewter;
    auto line = [&](juce::Colour c, float x, float y, float w, float h) { g.setColour(c); g.fillRect(x, y, w, h); };
    if (modern())
    {
        // Midnight glass frame around a matte porcelain faceplate; dark legends keep their light ground.
        const juce::Colour edge(0xffc9d4de);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff121920), 0, r.getY(), juce::Colour(0xff06080b), 0, r.getBottom(), false));
        g.fillRect(r);
        line(edge.withAlpha(.18f), r.getX(), r.getY(), 1, r.getHeight());
        line(juce::Colours::black.withAlpha(.6f), r.getRight() - 1, r.getY(), 1, r.getHeight());
        const auto face = r.reduced(ear, 2).withHeight(juce::jlimit(24.0f, r.getHeight() - 4, faceHeight));
        const auto bay = r.reduced(ear, 2).withTrimmedTop(face.getHeight() + 2);
        if (bay.getHeight() >= 1.0f)
        {
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xff06090c), 0, bay.getY(),
                juce::Colour(0xff10151a), 0, bay.getBottom(), false)); g.fillRect(bay);
            detail::textureFill(g, beads, bay, .10f);
            const float drop = juce::jmin(8.0f, bay.getHeight());
            g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.6f), 0, bay.getY(),
                juce::Colours::transparentBlack, 0, bay.getY() + drop, false)); g.fillRect(bay.withHeight(drop));
            line(edge.withAlpha(.12f), bay.getX(), bay.getBottom() - 1, bay.getWidth(), 1);
        }
        const juce::Colour top(warm ? 0xffece6da : blasted ? 0xffe1e4e3 : 0xffe8ecee);
        const juce::Colour bottom(warm ? 0xffd8d0c1 : blasted ? 0xffc9cecd : 0xffd3d9dd);
        g.setGradientFill(juce::ColourGradient(top, 0, face.getY(), bottom, 0, face.getBottom(), false)); g.fillRect(face);
        detail::textureFill(g, beads, face, .10f);
        detail::machineFaceLight(g, face, 2); // broad diffuse glaze roll; no hairline brushing
        // Existing wide-cabinet legends reach into this three-pixel return.
        // Keep their light ground, as on the original machined faceplate.
        g.setGradientFill(juce::ColourGradient(top, 0, face.getY(), bottom, 0, face.getBottom(), false));
        g.fillRect(face.getX() - 3.0f, face.getY(), 3.0f, face.getHeight());
        line(juce::Colours::white.withAlpha(.85f), face.getX(), face.getY(), face.getWidth(), 1);
        line(juce::Colours::black.withAlpha(.10f), face.getX(), face.getY() + 1, face.getWidth(), 1);
        line(juce::Colours::white.withAlpha(.5f), face.getX(), face.getY(), 1, face.getHeight());
        line(juce::Colours::black.withAlpha(.18f), face.getRight() - 1, face.getY(), 1, face.getHeight());
        line(bottom.darker(.3f), face.getX(), face.getBottom() - 2, face.getWidth(), 1);
        line(juce::Colour(0xff5d666e), face.getX(), face.getBottom() - 1, face.getWidth(), 1);
        line(juce::Colour(0xff020304), face.getX(), face.getBottom(), face.getWidth(), 1);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.30f), face.getRight(), 0,
            juce::Colours::transparentBlack, face.getRight() + 10, 0, false));
        g.fillRect(face.getRight(), face.getY(), 10.0f, face.getHeight() + 2);
        for (const float x : {r.getX() + ear * .5f, r.getRight() - ear * .5f})
            for (const float y : {r.getY() + 23, r.getBottom() - 23})
            {
                g.setColour(juce::Colour(0xff020304)); g.fillEllipse(x - 5, y - 5, 10, 10);
                g.setGradientFill(juce::ColourGradient(juce::Colour(0xff39424b), x - 4, y - 4, juce::Colour(0xff10151a), x + 4, y + 4, false));
                g.fillEllipse(x - 4, y - 4, 8, 8);
                g.setColour(edge.withAlpha(.35f)); g.drawEllipse(x - 4, y - 4, 8, 8, .7f);
                g.setColour(juce::Colour(0xff020304)); g.drawLine(x - 2.2f, y, x + 2.2f, y, 1.2f);
            }
        return;
    }
    // Frame and mounting ears: deep black piano lacquer, a separate part from the faceplate.
    g.setColour(juce::Colour(0xff050707)); g.fillRect(r);
    for (const float ex : {r.getX(), r.getRight() - ear})
    {
        const float k = ex < r.getCentreX() ? 1.0f : .45f;
        detail::softboxReflection(g, { ex + 3, r.getY() + 4, ear - 6, r.getHeight() * .6f },
                                  juce::Colour(0xfff7f5f1), .20f * k);
        line(juce::Colours::white.withAlpha(.34f * k), ex + 2, r.getY() + 2, .75f, r.getHeight() * .5f);
    }
    line(juce::Colours::white.withAlpha(.22f), r.getX(), r.getY(), 1, r.getHeight());
    line(juce::Colours::black.withAlpha(.5f), r.getRight() - 1, r.getY(), 1, r.getHeight());
    const auto face = r.reduced(ear, 2).withHeight(juce::jlimit(24.0f, r.getHeight() - 4, faceHeight));
    const auto bay = r.reduced(ear, 2).withTrimmedTop(face.getHeight() + 2);
    if (bay.getHeight() >= 1.0f)
    {
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff111214), 0, bay.getY(),
            juce::Colour(0xff1d1f21), 0, bay.getBottom(), false)); g.fillRect(bay);
        detail::textureFill(g, beads, bay, .22f);
        const float drop = juce::jmin(8.0f, bay.getHeight());
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.6f), 0, bay.getY(),
            juce::Colours::transparentBlack, 0, bay.getY() + drop, false)); g.fillRect(bay.withHeight(drop));
        line(juce::Colours::black.withAlpha(.35f), bay.getX(), bay.getY(), 2, bay.getHeight());
        line(juce::Colour(0xff35393d), bay.getX(), bay.getBottom() - 1, bay.getWidth(), 1);
    }
    // Quieter satin midtones; the light floor stays well above the caller's dark legends.
    const juce::Colour top(titanium() ? warm ? 0xffdadbd9 : blasted ? 0xffdce1e6 : 0xffd3dce4 : warm ? 0xffd2c7b4 : blasted ? 0xffddded9 : 0xffd6dade);
    const juce::Colour middle(titanium() ? warm ? 0xffc5c8ca : blasted ? 0xffc2c9d0 : 0xffc3ccd5 : warm ? 0xffc7baa4 : blasted ? 0xffc4c6c1 : 0xffbcc4c9);
    const juce::Colour bottom(titanium() ? warm ? 0xffb7bdc1 : blasted ? 0xffb3bdc6 : 0xffb2c0cb : warm ? 0xffc0b39c : blasted ? 0xffbabeb9 : 0xffb6bfc5);
    juce::ColourGradient metal(top, 0, face.getY(), bottom, 0, face.getBottom(), false);
    metal.addColour(.12, top.interpolatedWith(middle, .45f));
    metal.addColour(.38, middle);
    metal.addColour(.80, middle);
    g.setGradientFill(metal); g.fillRect(face);
    {
        juce::Graphics::ScopedSaveState clipped(g); g.reduceClipRegion(face.toNearestInt());
        const juce::Colour light(warm ? 0xfffff6e6 : 0xffffffff);
        if (blasted)
        {
            // Bead blast scatters light: fine double-density tooth under a diffuse roll.
            detail::textureFill(g, beads, face, .34f);
            detail::textureFill(g, beads, face.translated(.5f, .5f), .16f);
        }
        else
            detail::textureFill(g, detail::brushTile(), face, warm ? .45f : .52f);
        // One finish-specific response to the upper-left source; it also carries the
        // right-hand and low-plane falloff, so no separate shade passes follow.
        detail::machineFaceLight(g, face, titanium() ? 0 : blasted ? 2 : warm ? 1 : 0);
        // Light falling over the top chamfer onto the plane: soft, no hard band edge.
        g.setGradientFill(juce::ColourGradient(light.withAlpha(blasted ? .05f : .08f), 0, face.getY() + 2,
            light.withAlpha(0.0f), 0, face.getY() + face.getHeight() * .30f, false));
        g.fillRect(face);
    }
    // Machined top chamfer: bright toward the source, cooling to the right; a fine shadow
    // seam below it gives the plate a cut edge rather than a printed outline.
    const juce::Colour chamfer(warm ? 0xfffbf3e4 : blasted ? 0xffeeefed : 0xfff8f9f9);
    g.setGradientFill(juce::ColourGradient(chamfer.withAlpha(blasted ? .55f : .80f), face.getX(), 0,
        chamfer.withAlpha(blasted ? .25f : .35f), face.getRight(), 0, false));
    g.fillRect(face.getX(), face.getY(), face.getWidth(), 1.0f);
    line(juce::Colours::black.withAlpha(.12f), face.getX(), face.getY() + 1, face.getWidth(), 1);
    line(juce::Colours::white.withAlpha(.05f), face.getX(), face.getY() + 2, face.getWidth(), .5f);
    line(juce::Colours::white.withAlpha(.32f), face.getX(), face.getY(), 1, face.getHeight());
    line(juce::Colours::black.withAlpha(.24f), face.getRight() - 1, face.getY(), 1, face.getHeight());
    // Thick plate returns on the ears: lit left return, shaded right return casting onto lacquer.
    const float ret = 3.0f;
    g.setGradientFill(juce::ColourGradient(top.brighter(.1f), 0, face.getY(), middle.darker(.25f), 0, face.getBottom(), false));
    g.fillRect(face.getX() - ret, face.getY(), ret, face.getHeight());
    line(bottom.darker(.75f), face.getRight(), face.getY(), ret, face.getHeight());
    line(juce::Colours::black.withAlpha(.6f), face.getX() - ret - 1, face.getY(), 1, face.getHeight() + 2);
    line(juce::Colours::black.withAlpha(.6f), face.getRight() + ret, face.getY(), 1, face.getHeight() + 2);
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.28f), face.getRight() + ret + 1, 0,
        juce::Colours::transparentBlack, face.getRight() + ret + 11, 0, false));
    g.fillRect(face.getRight() + ret + 1, face.getY(), 10.0f, face.getHeight() + 2);
    // Lower slanted edge: satin turning away from the light, then contact shadow on the bay.
    g.setGradientFill(juce::ColourGradient(bottom.darker(.12f), 0, face.getBottom() - 3,
        bottom.darker(.38f), 0, face.getBottom() - 1, false));
    g.fillRect(face.getX(), face.getBottom() - 3, face.getWidth(), 2.0f);
    line(juce::Colour(warm ? 0xff6b6250 : 0xff5f6468), face.getX(), face.getBottom() - 1, face.getWidth(), 1);
    line(juce::Colour(warm ? 0xff5b5446 : 0xff53585b), face.getX(), face.getBottom(), face.getWidth(), 1);
    line(juce::Colour(0xff0b0c0d), face.getX(), face.getBottom() + 1, face.getWidth(), 1);
    for (const float x : {r.getX() + ear * .5f, r.getRight() - ear * .5f})
        for (const float y : {r.getY() + 23, r.getBottom() - 23})
        {
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xff0a0b0c), x, y - 6,
                juce::Colour(0xff666c70), x, y + 6, false)); g.fillEllipse(x - 6, y - 6, 12, 12);
            g.setColour(juce::Colour(0xff121314)); g.fillEllipse(x - 5.2f, y - 5.2f, 10.4f, 10.4f);
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xffeceeef), x - 4, y - 4,
                juce::Colour(0xff868b90), x + 4, y + 4, false)); g.fillEllipse(x - 4.5f, y - 4.5f, 9, 9);
            juce::Path socket; socket.addPolygon({x, y}, 6, 2.0f, .2f);
            g.setColour(juce::Colour(0xff2a2c2f)); g.fillPath(socket);
        }
}
// Recessed black glass window for programme/status legends. Cheap vector drawing; call it
// before the existing ivory text. The smoked rim shows the pane's thickness; the off-axis
// softbox stays in the upper-right corner so centred legends keep full contrast.
inline void lacquerGlass(juce::Graphics& g, juce::Rectangle<float> box, float radius = 3.0f)
{
    // All finishes confine their ink to this same integer clip. Meter damage
    // often misses the static name/lamp panes: skip their reflection/path
    // preparation without changing the clip or the visible material.
    if (!g.clipRegionIntersects(box.getSmallestIntegerContainer())) return;
    if (modern())
    {
        // Flush ink-glass pane: square-cut, one pale slate rim, a shadow under the upper lip, no bevel stack.
        if (box.getWidth() < 8.0f || box.getHeight() < 8.0f) return;
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box.getSmallestIntegerContainer());
        const float rad = juce::jmin(radius, 2.5f);
        g.setColour(juce::Colour(0xff010305)); g.fillRoundedRectangle(box, rad + 1.0f);
        const auto pane = box.reduced(1.5f);
        juce::Path glass; glass.addRoundedRectangle(pane, rad);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff060b10), 0, pane.getY(), juce::Colour(0xff03060a), 0, pane.getBottom(), false));
        g.fillPath(glass);
        g.setColour(juce::Colour(0xff9aa8b6).withAlpha(.30f)); g.drawRoundedRectangle(pane, rad, .75f);
        g.reduceClipRegion(glass);
        const float depth = juce::jmax(1.0f, pane.getHeight() * .3f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.5f), 0, pane.getY(),
            juce::Colours::transparentBlack, 0, pane.getY() + depth, false)); g.fillRect(pane.withHeight(depth));
        g.setColour(juce::Colours::white.withAlpha(.09f)); g.fillRect(pane.getX() + rad, pane.getY() + .75f, pane.getWidth() - 2.0f * rad, .7f);
        return;
    }
    if (titanium())
    {
        if (box.getWidth() < 8 || box.getHeight() < 8) return;
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box.getSmallestIntegerContainer());
        g.setColour(juce::Colour(0xff020508)); g.fillRoundedRectangle(box, radius + 1);
        const auto pane = box.reduced(1.5f);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff0d1821), 0, pane.getY(),
            juce::Colour(0xff03060a), 0, pane.getBottom(), false));
        g.fillRoundedRectangle(pane, radius);
        g.setColour(juce::Colour(0xff8fc8ee).withAlpha(.28f));
        g.drawRoundedRectangle(pane, radius, .75f);
        detail::softboxReflection(g, pane.withHeight(pane.getHeight() * .22f), juce::Colour(0xffe9f1ff), .05f);
        return;
    }
    if (box.getWidth() < 8.0f || box.getHeight() < 8.0f) return;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(box.getSmallestIntegerContainer());
    const float paneMinimum = juce::jmin(box.getWidth(), box.getHeight());
    const float rad = juce::jlimit(0.0f, juce::jmax(0.0f, paneMinimum * .5f - 2.0f), radius);
    // Seat: the cut opening is a dark well; the upper lip throws shadow onto the pane,
    // the lower lip of the surrounding panel catches a little room light.
    g.setColour(juce::Colours::black.withAlpha(.82f)); g.fillRoundedRectangle(box, rad + 1.0f);
    const float lipSpan = juce::jmax(0.0f, box.getWidth() - 2.0f * rad - 2.0f);
    g.setColour(juce::Colours::white.withAlpha(.08f));
    g.fillRect(box.getX() + rad + 1.0f, box.getBottom() - 1.0f, lipSpan, 1.0f);
    // Layered bevel, outer: polished arris, lit along the top, nearly black at the bottom.
    const auto pane = box.reduced(1.5f);
    if (pane.isEmpty()) return;
    {
        juce::ColourGradient arris(juce::Colour(0xff5b6668), 0, pane.getY(),
            juce::Colour(0xff141819), 0, pane.getBottom(), false);
        arris.addColour(.45, juce::Colour(0xff1b201f));
        g.setGradientFill(arris); g.fillRoundedRectangle(pane, rad);
    }
    const float edge = juce::jlimit(1.0f, 3.0f, paneMinimum * .07f);
    // Layered bevel, inner: ground chamfer facing the other way, dark at top, faint bounce at bottom.
    const auto chamfer = pane.reduced(edge * .5f);
    if (chamfer.isEmpty()) return;
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xff0a0c0c), 0, chamfer.getY(),
        juce::Colour(0xff272d2b), 0, chamfer.getBottom(), false));
    g.fillRoundedRectangle(chamfer, juce::jmax(0.0f, rad - edge * .25f));
    // Smoked face: very dark through the middle so legends stay readable.
    const auto body = pane.reduced(edge);
    if (body.getWidth() < 1.0f || body.getHeight() < 1.0f) return;
    const float faceRad = juce::jlimit(0.0f, juce::jmin(body.getWidth(), body.getHeight()) * .5f, rad - edge * .5f);
    juce::Path face; face.addRoundedRectangle(body, faceRad);
    {
        juce::ColourGradient smoke(juce::Colour(0xff050707), 0, body.getY(),
            juce::Colour(0xff0a0c0c), 0, body.getBottom(), false);
        smoke.addColour(.5, juce::Colour(0xff020303));
        g.setGradientFill(smoke); g.fillPath(face);
    }
    g.reduceClipRegion(face);
    // Thickness: light trapped in the slab tints the pane's perimeter a cool smoke green.
    // Strokes are centred on the clip edge, so only the inner half shows.
    const float glow = juce::jlimit(1.0f, 6.0f, paneMinimum * .10f);
    g.setColour(juce::Colour(0xff5d6b66).withAlpha(.05f)); g.strokePath(face, juce::PathStrokeType(glow * 2.0f));
    // Refraction depth: the upper lip's shadow falls into the first part of the pane.
    const float depth = juce::jmax(1.0f, body.getHeight() * .28f);
    g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.55f), 0, body.getY(),
        juce::Colours::transparentBlack, 0, body.getY() + depth, false));
    g.fillRect(body.withHeight(depth));
    // The same upper-left studio source seen in the polished slab. The broad image
    // loses intensity down and to the right; the centre stays black beneath the legends.
    // A dim displaced return describes the second surface without a decorative diagonal stripe.
    const float bx = body.getX(), by = body.getY(), bw = body.getWidth(), bh = body.getHeight();
    const juce::Colour pale(0xfff7f5f1);
    const float reflectionTop = by + juce::jmin(3.0f, bh * .09f);
    detail::cabinetReflection(g, body, 0, .105f);
    const float glassOffset = juce::jlimit(1.0f, 3.0f, paneMinimum * .045f);
    detail::softboxReflection(g, { bx + bw * .03f, reflectionTop + glassOffset,
                                  bw * .58f, bh * .46f }, juce::Colour(0xffb9c7c7), .018f);
    // The lower rim receives a quiet broad bounce through the smoke, never a body-white fill.
    g.setGradientFill(juce::ColourGradient(pale.withAlpha(.022f), bx + bw * .88f, body.getBottom(),
        pale.withAlpha(0.0f), bx + bw * .58f, body.getBottom(), true));
    g.fillRect(body);
    // Front-edge specular, its doubled image one slab-thickness lower, and the lower rim seen through the glass.
    const float span = juce::jmax(0.0f, bw - 2.0f * faceRad);
    const float sx = bx + faceRad;
    g.setColour(juce::Colours::white.withAlpha(.13f)); g.fillRect(sx, by, span, .7f);
    if (bh > 12.0f)
    {
        g.setColour(juce::Colour(0xff9aa5a1).withAlpha(.035f));
        g.fillRect(sx, by + juce::jlimit(1.5f, 4.0f, bh * .05f), span, .6f);
    }
    g.setColour(juce::Colour(0xff6c7472).withAlpha(.09f)); g.fillRect(sx, body.getBottom() - 1.4f, span, .6f);
}
// Signal aperture: one horizontal bar behind glass showing the worker's most recent
// block peak in dBFS on a linear -60..0 dB axis. No hold, clip latch, VU ballistics,
// RMS or per-channel measurement is implied. A zero peak (-inf) or a disconnected
// worker draws no bar at all.
// Static apparatus drawing only: these helpers add no connector hit target or routing operation.
inline void patchCable(juce::Graphics& g, const juce::Path& path, float thickness = 5.0f, bool fineDetail = true)
{
    if (path.isEmpty()) return;
    const float w = juce::jmax(2.0f, thickness);
    const auto stroke = [](float width) { return juce::PathStrokeType(width,
        juce::PathStrokeType::curved, juce::PathStrokeType::rounded); };
    juce::Graphics::ScopedSaveState saved(g);
    auto shadow = path; shadow.applyTransform(juce::AffineTransform::translation(0, w * .55f));
    g.setColour(juce::Colours::black.withAlpha(.48f)); g.strokePath(shadow, stroke(w + 2));
    g.setColour(juce::Colour(0xff090908)); g.strokePath(path, stroke(w + 1));
    g.setColour(juce::Colour(0xff2a2924)); g.strokePath(path, stroke(w));
    auto lit = path;
    lit.applyTransform(juce::AffineTransform::translation(w * .2f, w * .24f));
    if (fineDetail) { g.setColour(juce::Colours::black.withAlpha(.3f)); g.strokePath(lit, stroke(w * .28f)); }
    lit.applyTransform(juce::AffineTransform::translation(-w * .28f, -w * .34f));
    g.setColour(juce::Colour(0xff4a483f)); g.strokePath(lit, stroke(w * .62f));
    if (fineDetail)
    {
        lit.applyTransform(juce::AffineTransform::translation(-w * .06f, -w * .08f));
        g.setColour(juce::Colour(0xffa39a86).withAlpha(.38f)); g.strokePath(lit, stroke(juce::jmax(.7f, w * .17f)));
    }
}
// Keep fixed material coordinates independent of a moving jack's position so
// Direct2D can reuse its existing gradient brush/stop cache while panning.
inline void setLocalGradient(juce::Graphics& g, const juce::ColourGradient& gradient, juce::Point<float> origin)
{
    juce::FillType fill(gradient);
    fill.transform=juce::AffineTransform::translation(origin.x,origin.y);
    g.setFillType(fill);
}
inline void audioJack(juce::Graphics& g, juce::Point<float> centre, float radius, bool plugged)
{
    const float r = juce::jmax(3.0f, radius);
    const auto ring = juce::Rectangle<float>(centre.x - r, centre.y - r, r * 2, r * 2);
    juce::Graphics::ScopedSaveState saved(g);
    juce::Path arc;
    g.setColour(juce::Colours::black.withAlpha(.7f)); g.fillEllipse(ring.expanded(1.2f).translated(0, 1));

    juce::ColourGradient nickel(juce::Colour(0xffe2dac6), 0, 0,
        juce::Colour(0xff4d473c), ring.getWidth(), ring.getHeight(), false);
    nickel.addColour(.32, juce::Colour(0xffbdb4a0));
    nickel.addColour(.62, juce::Colour(0xff8b8474));
    setLocalGradient(g,nickel,ring.getPosition()); g.fillEllipse(ring);
    g.setColour(juce::Colour(0xff17150f).withAlpha(.6f)); g.drawEllipse(ring.reduced(.4f), .8f);
    arc.addCentredArc(centre.x, centre.y, r - 1.1f, r - 1.1f, 0, -2.0f, .3f, true);
    g.setColour(juce::Colour(0xfffff3d8).withAlpha(.45f)); g.strokePath(arc, juce::PathStrokeType(.9f));

    const auto recess = ring.reduced(r * .24f);
    setLocalGradient(g,juce::ColourGradient(juce::Colour(0xff0d0c0a), 0, 0,
        juce::Colour(0xff3a352b), recess.getWidth(), recess.getHeight(), false),recess.getPosition());
    g.fillEllipse(recess);
    const float lipR = r * .76f - .5f;
    arc.clear(); arc.addCentredArc(centre.x, centre.y, lipR, lipR, 0, .9f, 3.4f, true);
    g.setColour(juce::Colour(0xffcfc3a6).withAlpha(.5f)); g.strokePath(arc, juce::PathStrokeType(.8f));
    arc.clear(); arc.addCentredArc(centre.x, centre.y, lipR, lipR, 0, 3.9f, 6.1f, true);
    g.setColour(juce::Colours::black.withAlpha(.6f)); g.strokePath(arc, juce::PathStrokeType(1.0f));
    g.setColour(juce::Colour(0xff060605)); g.fillEllipse(ring.reduced(r * .39f));

    if (plugged)
    {
        const auto plug = ring.reduced(r * .43f);
        juce::ColourGradient sleeve(juce::Colour(0xffd6cdb6), 0, 0,
            juce::Colour(0xff3f3a30), plug.getWidth(), plug.getHeight(), false);
        sleeve.addColour(.45, juce::Colour(0xff9a927f));
        setLocalGradient(g,sleeve,plug.getPosition()); g.fillEllipse(plug);
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawEllipse(plug, .6f);
        const float hr = plug.getWidth() * .5f - .5f;
        arc.clear(); arc.addCentredArc(centre.x, centre.y, hr, hr, 0, -2.0f, .2f, true);
        g.setColour(juce::Colour(0xfffff3d8).withAlpha(.4f)); g.strokePath(arc, juce::PathStrokeType(.7f));
        g.setColour(juce::Colour(0xff151410)); g.fillEllipse(plug.reduced(juce::jmax(1.0f, r * .14f)));
    }
}
// Keep MasterDial's exact scale/value mapping; replace only its metal face and inlaid pointer.
inline void drawAnalogMasterDial(juce::Graphics& g, juce::Rectangle<float> bounds, float position,
                                 float start, float end, juce::Slider& slider, MasterDialLayer layer = MasterDialLayer::all)
{
    drawMasterDial(g, bounds, position, start, end, slider, layer);
    if (layer == MasterDialLayer::scale) return;
    const float r = juce::jmin(bounds.getWidth(), bounds.getHeight()) * .5f;
    if (r < 12) return;
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(bounds.toNearestInt());
    const float cx = bounds.getCentreX(), cy = bounds.getCentreY(), fr = .50f * r;
    const bool en = slider.isEnabled();
    const auto face = juce::Rectangle<float>(cx - fr, cy - fr, fr * 2, fr * 2);
    turnedCap(g, face, en);
    const float a = start + juce::jlimit(0.0f, 1.0f, position) * (end - start);
    auto pt = [&](float rr) { return juce::Point<float>(cx + std::sin(a) * rr, cy - std::cos(a) * rr); };
    juce::Path index; index.startNewSubPath(pt(.15f * r)); index.lineTo(pt(fr - .05f * r));
    g.setColour(juce::Colour(0xff343025));
    g.strokePath(index, juce::PathStrokeType(.055f * r, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    g.setColour(en ? copper : juce::Colour(0xffbab4a6));
    g.strokePath(index, juce::PathStrokeType(.026f * r, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
}
inline void peakMeter(juce::Graphics& g, juce::Rectangle<int> box, float peak, bool connected,
                      const juce::String& title)
{
    inset(g, box); auto r = box.toFloat().reduced(9);
    juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(r.toNearestInt());
    const bool live = connected && std::isfinite(peak);
    const bool audible = live && peak > 0.0f;
    const float db = audible ? 20.0f * std::log10(peak) : -60.0f;

    auto head = r.removeFromTop(18.0f);
    g.setColour(muted); g.setFont(juce::Font(juce::FontOptions(10.5f)));
    glowText(g, title + " / dBFS", head.withTrimmedLeft(6).withTrimmedRight(44).toNearestInt(), g.getCurrentFont(), muted, juce::Justification::centredLeft);
    const juce::String readout = !live ? juce::String("--")
        : !audible ? juce::String("-inf") : (db > 0 ? "+" : "") + juce::String(db, 1);
    screenText(g, readout, head.withTrimmedRight(6).toNearestInt(), 14,
        audible ? copper : muted.withAlpha(live ? .8f : .45f), juce::Justification::centredRight);

    const float slotH = juce::jlimit(14.0f, 24.0f, r.getHeight() * .2f);
    const float slotY = juce::jmin(r.getY() + (r.getHeight() - slotH) * .35f,
                                  r.getBottom() - slotH - 26.0f);
    const auto slot = juce::Rectangle<float>(r.getX() + 16, slotY,
                                             r.getWidth() - 32, slotH);
    const float rad = slotH * .5f;
    auto xAt = [&](float d) { return slot.getX() + slot.getWidth() * (d + 60.0f) / 60.0f; };
    // Bezel: dark upper lip, lit lower lip, so the aperture reads as cut into the plate.
    const auto bezel = slot.expanded(3);
    g.setColour(juce::Colours::black.withAlpha(.6f)); g.fillRoundedRectangle(bezel, rad + 3);
    g.setColour(juce::Colour(0xff3a4245).withAlpha(.8f));
    g.drawLine(bezel.getX() + rad, bezel.getBottom() - .5f, bezel.getRight() - rad, bezel.getBottom() - .5f, 1);
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xff030506), 0, slot.getY(),
        juce::Colour(0xff0e1315), 0, slot.getBottom(), false));
    g.fillRoundedRectangle(slot, rad);
    g.setColour(juce::Colours::white.withAlpha(.045f));
    for (const int d : {-48, -36, -24, -12, -6})
        g.drawLine(xAt(float(d)), slot.getY() + 3, xAt(float(d)), slot.getBottom() - 3, 1);

    if (audible && db > -60.0f)
    {
        const float frac = juce::jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f);
        // The right edge follows the tick axis exactly, even near the floor.
        auto bar = juce::Rectangle<float>(slot.getX(), slot.getY() + 2.5f,
                                          slot.getWidth() * frac, slot.getHeight() - 5.0f);
        g.setColour(copper.withAlpha(.10f)); g.fillRoundedRectangle(bar.expanded(3, 2), rad + 2);
        g.setColour(copper.withAlpha(.16f)); g.fillRoundedRectangle(bar.expanded(1.2f), rad);
        g.setGradientFill(juce::ColourGradient(copper.darker(.9f), slot.getX(), 0,
            copper.brighter(.25f), slot.getRight(), 0, false));
        g.fillRoundedRectangle(bar, juce::jmin(bar.getWidth(), bar.getHeight()) * .5f);
        g.setColour(juce::Colours::white.withAlpha(.28f));
        if (bar.getWidth() > rad * 1.2f)
            g.drawLine(bar.getX() + rad * .6f, bar.getY() + bar.getHeight() * .32f,
                       bar.getRight() - rad * .6f, bar.getY() + bar.getHeight() * .32f, 1);
    }
    // Glass has a separate reflection layer over the actual measured signal.
    // A clipped softbox edge and a dark lower reflection suggest its thickness.
    {
        juce::Graphics::ScopedSaveState glass(g);
        juce::Path mask; mask.addRoundedRectangle(slot.reduced(1), rad - 1);
        g.reduceClipRegion(mask);
        juce::Path reflection;
        reflection.startNewSubPath(slot.getX() - 8, slot.getY());
        reflection.lineTo(slot.getX() + slot.getWidth() * .68f, slot.getY());
        reflection.lineTo(slot.getX() + slot.getWidth() * .56f, slot.getY() + slot.getHeight() * .47f);
        reflection.lineTo(slot.getX() - 8, slot.getY() + slot.getHeight() * .47f); reflection.closeSubPath();
        g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.115f), 0, slot.getY(),
            juce::Colours::white.withAlpha(.02f), 0, slot.getY() + slot.getHeight() * .47f, false));
        g.fillPath(reflection);
        g.setColour(juce::Colours::black.withAlpha(.12f)); g.fillRect(slot.withTrimmedTop(slot.getHeight() * .78f));
    }
    g.setColour(juce::Colours::white.withAlpha(.08f));
    g.drawLine(slot.getX() + rad, slot.getY() + 1, slot.getRight() - rad, slot.getY() + 1, .8f);

    const float tickTop = bezel.getBottom() + 4, scaleAlpha = live ? 1.0f : .5f;
    g.setFont(juce::Font(juce::FontOptions(9.5f)));
    for (const int d : {-60, -54, -48, -42, -36, -30, -24, -18, -12, -6, -3, 0})
    {
        const bool major = d % 12 == 0 || d == -6;
        const float x = xAt(float(d));
        g.setColour((d == 0 ? accent : muted).withAlpha((major ? .8f : .45f) * scaleAlpha));
        g.drawLine(x, tickTop, x, tickTop + (major ? 6.0f : 3.5f), major ? 1.1f : .8f);
        if (major && (d != -6 || slot.getWidth() > 300.0f))
            glowText(g, juce::String(d), juce::Rectangle<float>(x - 13, tickTop + 7, 26, 12).toNearestInt(), g.getCurrentFont(), (d == 0 ? accent : muted).withAlpha((major ? .8f : .45f) * scaleAlpha), juce::Justification::centred);
    }
}

class LookAndFeel : public juce::LookAndFeel_V4
{
public:
    ControlMotion motion;
    LookAndFeel()
    {
        setColour(juce::ComboBox::backgroundColourId, base);
        setColour(juce::ComboBox::textColourId, ink);
        setColour(juce::ComboBox::outlineColourId, juce::Colour(0xff465054));
        setColour(juce::PopupMenu::backgroundColourId, juce::Colour(0xff20262a));
        setColour(juce::PopupMenu::textColourId, ink);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, juce::Colour(0xff3b464b));
        setColour(juce::PopupMenu::highlightedTextColourId, ink);
        setColour(juce::TextButton::buttonColourId, juce::Colour(0xff30383b));
        setColour(juce::TextButton::textColourOffId, ink);
        setColour(juce::ToggleButton::textColourId, ink);
        setColour(juce::Slider::textBoxTextColourId, ink);
        setColour(juce::Slider::textBoxBackgroundColourId, base);
        setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour(juce::TooltipWindow::backgroundColourId, juce::Colour(0xff181b1a));
        setColour(juce::TooltipWindow::textColourId, ink);
        setColour(juce::TooltipWindow::outlineColourId, copper.withAlpha(.55f));
    }
    juce::TextLayout tooltipLayout(const juce::String& text, float width, juce::Colour colour) const
    {
        juce::AttributedString content;
        // Device identifiers and CJK paragraphs may have no whitespace.
        content.setWordWrap(juce::AttributedString::WordWrap::byChar);
        content.setJustification(juce::Justification::topLeft);
        content.setLineSpacing(3.0f);
        const int newline = text.indexOfChar('\n');
        if (newline > 0)
        {
            content.append(text.substring(0, newline), juce::FontOptions(14.5f, juce::Font::bold).withMetricsKind(getDefaultMetricsKind()), colour);
            content.append(text.substring(newline), juce::FontOptions(14.0f).withMetricsKind(getDefaultMetricsKind()), colour);
        }
        else content.append(text, juce::FontOptions(14.0f).withMetricsKind(getDefaultMetricsKind()), colour);
        juce::TextLayout layout; layout.createLayout(content, juce::jmax(1.0f, width)); return layout;
    }
    juce::Rectangle<int> getTooltipBounds(const juce::String& text, juce::Point<int> position, juce::Rectangle<int> area) override
    {
        const auto layout = tooltipLayout(text, float(juce::jlimit(1, 420, area.getWidth() - 24)), ink);
        const int width = int(std::ceil(layout.getWidth())) + 25;
        const int height = int(std::ceil(layout.getHeight())) + 20;
        return juce::Rectangle<int>(position.x > area.getCentreX() ? position.x - width - 12 : position.x + 24,
                                   position.y > area.getCentreY() ? position.y - height - 8 : position.y + 12,
                                   width, height).constrainedWithin(area);
    }
    void drawTooltip(juce::Graphics& g, const juce::String& text, int width, int height) override
    {
        g.fillAll(findColour(juce::TooltipWindow::backgroundColourId));
        g.setColour(findColour(juce::TooltipWindow::outlineColourId)); g.drawRect(0, 0, width, height, 1);
        const auto colour = findColour(juce::TooltipWindow::textColourId);
        const auto bounds = juce::Rectangle<float>(12.f, 10.f, float(width - 24), float(height - 20));
        auto halo = tooltipLayout(text, bounds.getWidth(), colour.withMultipliedAlpha(.045f));
        for (const auto offset : {juce::Point<float>(-.65f, 0), juce::Point<float>(.65f, 0),
                                  juce::Point<float>(0, -.65f), juce::Point<float>(0, .65f)})
            halo.draw(g, bounds.translated(offset.x, offset.y));
        tooltipLayout(text, bounds.getWidth(), colour).draw(g, bounds);
    }
    void drawLabel(juce::Graphics& g, juce::Label& display) override
    {
        const auto* parent = display.getParentComponent();
        const auto* slider = dynamic_cast<const juce::Slider*>(parent);
        const bool screen = bool(display.getProperties()["auraPixelDisplay"])
            || slider != nullptr
            || dynamic_cast<const juce::ComboBox*>(parent) != nullptr;
        if (display.isBeingEdited()) { juce::LookAndFeel_V4::drawLabel(g, display); return; }
        if (!screen)
        {
            g.fillAll(display.findColour(juce::Label::backgroundColourId));
            const auto font = getLabelFont(display); g.setFont(font);
            const auto area = getLabelBorderSize(display).subtractedFrom(display.getLocalBounds());
            const float alpha = display.isEnabled() ? 1.0f : .5f;
            glowFittedText(g, display.getText(), area,
                display.findColour(juce::Label::textColourId).withMultipliedAlpha(alpha),
                display.getJustificationType(), juce::jmax(1, int(area.getHeight() / font.getHeight())),
                display.getMinimumHorizontalScale());
            g.setColour(display.findColour(juce::Label::outlineColourId).withMultipliedAlpha(alpha));
            g.drawRect(display.getLocalBounds()); return;
        }
        g.fillAll(display.findColour(juce::Label::backgroundColourId));
        // Selectors and static readouts also build their dot coverage
        // from pixels. Keep all intermediate glyphs on the CPU to avoid
        // stalling the first frame of a page on a Direct2D readback.
        const juce::Component* selector = dynamic_cast<const juce::ComboBox*>(parent);
        if (!selector && display.getComponentID() == "machine-current-name") selector = &display;
        if (selector)
        {
            const auto& props = selector->getProperties();
            if (const auto* name = props.getVarPointer("auraMachineName"); name && name->isString() && name->toString().isNotEmpty())
            {
                const bool numbered = bool(props["auraEffectKey"]);
                const bool off = numbered && bool(props["auraEffectKeyOff"]);
                // Joined keys have a verified two-digit ordinal. Keep their name
                // in the same place when that effect is temporarily switched off.
                const auto title = off ? juce::String::fromUTF8("关") + name->toString().substring(2) : name->toString();
                machineReadout(g, display.getBorderSize().subtractedFrom(display.getLocalBounds()), title,
                               numbered ? juce::String() : props["auraMachinePath"].toString(), off ? muted : ink);
                return;
            }
        }
        // The active input stays legible when its selector is locked.
        const bool lockedInput = selector && !display.isEnabled() && bool(selector->getProperties()["auraLiveInput"]);
        screenText(g, display.getText(), display.getBorderSize().subtractedFrom(display.getLocalBounds()),
                   display.getFont().getHeight(), display.findColour(juce::Label::textColourId)
                       .withMultipliedAlpha(display.isEnabled() ? 1.0f : lockedInput ? .94f : .62f),
                   display.getJustificationType(), 2);
        g.setColour(display.findColour(juce::Label::outlineColourId)); g.drawRect(display.getLocalBounds());
    }
    static juce::Rectangle<float> powerKey(juce::Rectangle<float> local)
    {
        const auto r = local.reduced(2);
        const float side = juce::jlimit(8.0f, 46.0f, r.getHeight() - 14);
        return juce::Rectangle<float>(side, side).withCentre({r.getX() + 7 + side * .5f, r.getCentreY()});
    }
    // Roles describe existing apparatus, never infer function from translated button text.
    bool drawApparatus(juce::Graphics& g, juce::Button& button, bool over, bool down)
    {
        const auto role = button.getProperties()["auraButtonRole"].toString();
        if (role != "reference" && role != "power" && role != "wiring" && role != "restore" && role != "mute" && role != "preset") return false;
        const auto bounds = button.getLocalBounds().toFloat();
        const auto r = bounds.reduced(2);
        if (r.getWidth() < 8 || r.getHeight() < 8) return true;
        const bool en = button.isEnabled(), on = button.getToggleState();
        const bool reference = role == "reference";
        const bool known = reference && bool(button.getProperties()["auraReferenceKnown"]);
        const bool held = known && down && en && button.getProperties()["auraReferenceDrag"].isInt();
        // Only confirmed detents travel. The lamp always follows the worker.
        auto pose = reference ? ControlMotion::Pose{} : motion.read(button, over, down);
        const float cy = r.getCentreY();
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(button.getLocalBounds());
        if (role == "preset")
        {
            // A tone cartridge seated in a dark slot; the entire existing menu button is clickable.
            inset(g, button.getLocalBounds().reduced(1));
            const auto card = r.reduced(3).withTrimmedBottom(2.f * (1.f - pose.press));
            const bool suggested = en && button.isColourSpecified(juce::TextButton::buttonColourId);
            const auto tone = button.findColour(juce::TextButton::buttonColourId);
            const auto top = suggested ? tone.brighter(.08f) : juce::Colour(en ? 0xff555044 : 0xff3b3931);
            const auto bottom = suggested ? tone.darker(.25f) : juce::Colour(en ? 0xff302e27 : 0xff292821);
            g.setGradientFill(juce::ColourGradient(top, 0, card.getY(), bottom, 0, card.getBottom(), false));
            g.fillRoundedRectangle(card, 2);
            g.setColour((suggested ? copper : accent).withAlpha(suggested ? .65f : en ? .3f : .14f));
            g.drawRoundedRectangle(card.reduced(.5f), 2, .8f);
            g.setColour(copper.withAlpha(en ? .7f : .18f)); g.fillRect(card.getX() + 2, card.getY() + 2, 3.0f, card.getHeight() - 4);
            for (float xx : {card.getX() + 12, card.getRight() - 12})
            {
                g.setColour(juce::Colour(0xff171610)); g.fillEllipse(xx - 2, cy - 2, 4, 4);
                g.setColour(accent.withAlpha(en ? .38f : .16f)); g.drawLine(xx - 1.5f, cy, xx + 1.5f, cy, .7f);
            }
        }
        else if (role == "reference")
        {
            const auto control = bounds.reduced(5, 2);
            const float zone = juce::jmin(36.0f, control.getWidth() * .28f);
            const float w = juce::jlimit(44.0f, 56.0f, control.getWidth() - 2 * zone - 8);
            const auto slot = juce::Rectangle<float>(w, juce::jmin(22.0f, control.getHeight() - 6))
                .withCentre({control.getCentreX(), control.getY() + control.getHeight() * .58f});
            inset(g, slot.expanded(3, 2).toNearestInt());
            g.setColour(juce::Colour(0xff615b4d).withAlpha(.55f));
            g.drawLine(slot.getX(), slot.getY() - 1, slot.getRight(), slot.getY() - 1, .7f);
            // One latching toggle, not two keys. Lamps never follow mouse travel
            // or command availability; they follow the confirmed worker source.
            const auto& drag = button.getProperties()["auraReferenceDrag"];
            const float position = !known ? -1.f : held
                ? juce::jlimit(0.f, 1.f, .5f + (float(int(drag)) - slot.getCentreX()) * 2.f / slot.getWidth())
                : on ? 1.f : 0.f;
            // A release starts at the actual drag point, even if the request is rejected.
            pose = motion.read(button, over, down, position, held || !known);
            const float t = known ? pose.position : .5f;
            const float bx = slot.getX() + slot.getWidth() * (.25f + .5f * t);
            const auto cap = juce::Rectangle<float>(24.0f, juce::jmin(18.0f, slot.getHeight() - 2))
                .withCentre({bx, slot.getCentreY() + 2.f * pose.press - 1.f});
            g.setColour(juce::Colours::black.withAlpha(.65f)); g.fillRoundedRectangle(cap.translated(0, 2), 4);
            g.setGradientFill(juce::ColourGradient(juce::Colour(en ? 0xffe0d5bf : 0xff969184), cap.getX(), cap.getY(),
                juce::Colour(en ? 0xff817660 : 0xff615d52), cap.getRight(), cap.getBottom(), false));
            g.fillRoundedRectangle(cap, 4);
            g.setColour(juce::Colour(0xff494234)); g.drawRoundedRectangle(cap, 4, .8f);
            g.setColour(juce::Colours::white.withAlpha(en ? .35f : .13f));
            g.drawLine(cap.getX() + 4, cap.getY() + 1, cap.getRight() - 4, cap.getY() + 1, .8f);
            for (float dx : {-4.0f, 0.0f, 4.0f})
            {
                g.setColour(juce::Colour(0xff514a3d).withAlpha(en ? .65f : .35f));
                g.drawLine(bx + dx, cap.getY() + 4, bx + dx, cap.getBottom() - 3, .7f);
                g.setColour(juce::Colours::white.withAlpha(en ? .25f : .10f));
                g.drawLine(bx + dx + .8f, cap.getY() + 4, bx + dx + .8f, cap.getBottom() - 3, .6f);
            }
            for (int i = 0; i < 2; ++i)
            {
                const float detent = slot.getX() + slot.getWidth() * (i ? .75f : .25f);
                g.setColour(muted.withAlpha(.35f));
                g.drawLine(detent, slot.getBottom() + 2, detent, slot.getBottom() + 4, 1.1f);
                const float lampX = i ? control.getRight() - zone * .5f : control.getX() + zone * .5f;
                const auto lamp = juce::Rectangle<float>(10, 4).withCentre({lampX, control.getY() + 5});
                g.setColour(juce::Colour(0xff171610)); g.fillRoundedRectangle(lamp.expanded(.8f), 1.5f);
                const auto light = i ? copper : accent;
                if (known && ((i == 1) == on))
                {
                    g.setColour(light.withAlpha(.13f)); g.fillRoundedRectangle(lamp.expanded(2.5f, 2), 2.5f);
                    g.setColour(light.withAlpha(.36f)); g.fillRoundedRectangle(lamp.expanded(.7f), 1.5f);
                    g.setColour(light); g.fillRoundedRectangle(lamp, 1);
                }
                else
                {
                    g.setColour(muted.withAlpha(.28f)); g.drawRoundedRectangle(lamp, 1, .6f);
                }
            }
        }
        else if (role == "wiring" || role == "restore")
        {
            // The bent return arrow is distinct from the jack for setup and
            // the transport switch that starts or stops the audio engine.
            const auto frame = r.withSizeKeepingCentre(r.getWidth(), juce::jmin(42.f, r.getHeight()));
            inset(g, frame.toNearestInt());
            const auto cap = frame.reduced(2.5f).withTrimmedBottom(2.f).translated(0.f, 2.f * pose.press);
            const auto upper = en ? juce::Colour(0xff694933).interpolatedWith(juce::Colour(0xff956442), pose.light)
                                  : juce::Colour(0xff443e37);
            const auto lower = juce::Colour(en ? 0xff36271e : 0xff2b2926);
            g.setGradientFill(juce::ColourGradient(down ? lower : upper, 0, cap.getY(),
                down ? upper : lower, 0, cap.getBottom(), false));
            g.fillRoundedRectangle(cap, 3.f);
            g.setColour((en ? copper : muted).withAlpha(down ? .36f : .72f));
            g.drawRoundedRectangle(cap.reduced(.5f), 3.f, 1.f);
            const auto y = cap.getCentreY();
            if (role == "restore")
            {
                const float x = cap.getX() + 8.f;
                juce::Path arrow;
                arrow.startNewSubPath(x + 5.f, y - 7.f);
                arrow.lineTo(x + 1.f, y - 3.f); arrow.lineTo(x + 5.f, y + 1.f);
                arrow.startNewSubPath(x + 1.f, y - 3.f); arrow.lineTo(x + 10.f, y - 3.f);
                arrow.cubicTo(x + 16.f, y - 3.f, x + 16.f, y + 5.f, x + 10.f, y + 5.f);
                arrow.lineTo(x + 4.f, y + 5.f);
                g.setColour(en ? copper : muted);
                g.strokePath(arrow, juce::PathStrokeType(1.7f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            else
            {
                audioJack(g, {cap.getX() + 14.f, y}, juce::jmin(8.5f, cap.getHeight() * .33f), false);
                const float x = cap.getRight() - 11.f;
                juce::Path chevron;
                chevron.startNewSubPath(x - 2, y - 4);
                chevron.lineTo(x + 2, y); chevron.lineTo(x - 2, y + 4);
                g.setColour(en ? copper : muted);
                g.strokePath(chevron, juce::PathStrokeType(1.6f));
            }
        }
        else if (role == "power")
        {
            const auto key = powerKey(bounds);
            const bool active = bool(button.getProperties()["auraPowerActive"]);
            const auto collar = key.expanded(5);
            g.setColour(juce::Colours::black.withAlpha(.35f)); g.fillEllipse(collar.expanded(1).translated(0, 1));
            g.setGradientFill(juce::ColourGradient(juce::Colour(en ? 0xffe6e2d8 : 0xffa9a69e), 0, collar.getY(),
                juce::Colour(en ? 0xff6f6b62 : 0xff5c5a54), 0, collar.getBottom(), false));
            g.fillEllipse(collar);
            g.setColour(juce::Colour(0xff2a2823)); g.drawEllipse(collar, .8f);
            g.setColour(juce::Colour(0xff080807)); g.fillEllipse(key.expanded(1));
            const auto cap = key.reduced(1.5f).translated(0, active ? .8f + .7f * pose.press : 1.5f * pose.press);
            g.setGradientFill(juce::ColourGradient(juce::Colour(en ? 0xff4a483f : 0xff33322c), 0, cap.getY(),
                juce::Colour(0xff1b1a16), 0, cap.getBottom(), false));
            g.fillEllipse(cap);
            const auto c = cap.getCentre(); const float side = key.getWidth();
            juce::Path sheen; sheen.addCentredArc(c.x, c.y, cap.getWidth() * .5f - 1.5f, cap.getHeight() * .5f - 1.5f, 0, -1.0f, 1.0f, true);
            g.setColour(juce::Colours::white.withAlpha(en ? .10f : .04f)); g.strokePath(sheen, juce::PathStrokeType(1.0f));
            // Mechanical travel never substitutes for confirmed running state.
            g.setColour(en && active ? copper : muted.withAlpha(en ? .7f : .3f));
            juce::Path symbol; symbol.addCentredArc(c.x, c.y, side * .19f, side * .19f, 0, .6f, juce::MathConstants<float>::twoPi - .6f, true);
            g.strokePath(symbol, juce::PathStrokeType(1.8f)); g.drawLine(c.x, c.y - side * .27f, c.x, c.y - side * .04f, 1.9f);
        }
        else
        {
            const float side = juce::jmin(30.0f, r.getHeight() - 6), xx = r.getX() + side * .6f + 5;
            auto key = juce::Rectangle<float>(side, side).withCentre({xx, cy});
            const bool active = role == "power" ? bool(button.getProperties()["auraPowerActive"]) : on;
            if (role == "power")
            {
                g.setColour(juce::Colour(0xff080807)); g.fillEllipse(key.expanded(2));
                g.setColour(accent.withAlpha(en ? .25f : .12f)); g.drawEllipse(key.expanded(1), 1);
            }
            else inset(g, key.expanded(2).toNearestInt());
            const auto cap = key.reduced(2).translated(0, active ? .8f + .7f * pose.press : 1.5f * pose.press);
            g.setGradientFill(juce::ColourGradient(juce::Colour(en ? 0xff58554a : 0xff38372f), 0, cap.getY(),
                juce::Colour(0xff23221c), 0, cap.getBottom(), false));
            if (role == "power") g.fillEllipse(cap); else g.fillRoundedRectangle(cap, 2);
            g.setColour(en && active ? copper : muted.withAlpha(en ? .7f : .3f));
            if (role == "power")
            {
                juce::Path symbol; symbol.addCentredArc(xx, cy, side * .21f, side * .21f, 0, .6f, juce::MathConstants<float>::twoPi - .6f, true);
                g.strokePath(symbol, juce::PathStrokeType(1.3f)); g.drawLine(xx, cy - side * .3f, xx, cy - side * .02f, 1.4f);
            }
            else g.drawLine(cap.getX() + 5, cy, cap.getRight() - 5, cy, 2);
        }
        if (en && pose.light > 0.f)
        {
            g.setColour(accent.withAlpha(.25f * pose.light));
            if (role == "power") g.drawEllipse(powerKey(bounds).expanded(6.5f), .8f);
            else g.drawRoundedRectangle(r, 3, .8f);
        }
        if (button.hasKeyboardFocus(true)) { g.setColour(accent); g.drawRoundedRectangle(bounds.reduced(.75f), 4, 1.5f); }
        return true;
    }
    void drawButtonText(juce::Graphics& g, juce::TextButton& button, bool over, bool down) override
    {
        const auto role = button.getProperties()["auraButtonRole"].toString();
        const auto r = button.getLocalBounds().toFloat().reduced(5, 2);
        const bool lightFascia = bool(button.getProperties()["auraLegendOnLight"]);
        const auto legend = lightFascia ? juce::Colour(0xff24272a) : ink;
        const auto secondaryLegend = lightFascia ? juce::Colour(0xff5b554b) : muted;
        if (role == "wiring" || role == "restore")
        {
            g.setFont(getTextButtonFont(button, button.getHeight()));
            const auto area = button.getLocalBounds().withTrimmedLeft(32).withTrimmedRight(role == "restore" ? 10 : 23)
                .translated(0, juce::roundToInt(2.f * motion.read(button, over, down).press) - 1);
            glowFittedText(g, button.getButtonText(), area, button.isEnabled() ? juce::Colour(0xffffedcf) : muted,
                juce::Justification::centred, 1, .78f);
            return;
        }
        if (role == "reference")
        {
            const auto& props = button.getProperties();
            const auto labels = r.toNearestInt().withTrimmedTop(10);
            const int zone = juce::jmin(36, juce::roundToInt(r.getWidth() * .28f));
            for (bool right : {false, true})
            {
                const auto area = right ? labels.withLeft(labels.getRight() - zone) : labels.withWidth(zone);
                const auto label = props[right ? "auraSwitchOnLabel" : "auraSwitchOffLabel"].toString();
                const bool selected = bool(props["auraReferenceKnown"]) && button.getToggleState() == right;
                const auto bright = lightFascia ? juce::Colour(right ? 0xff743b12 : 0xff21463e) : (right ? copper : accent);
                const auto dim = lightFascia ? juce::Colour(0xff51483c) : juce::Colour(0xffc0b7a5);
                const auto colour = selected ? bright : dim.withAlpha(button.isEnabled() ? .93f : .62f);
                screenText(g, label, area, selected ? 15.f : 13.f, colour, juce::Justification::centred, 1);
            }
            return;
        }
        if (role == "power" || role == "mute" || role == "preset")
        {
            g.setFont(getTextButtonFont(button, button.getHeight()));
            g.setColour(legend.withAlpha(button.isEnabled() ? 1.0f : lightFascia ? .80f : .56f));
            const float left = role == "preset" ? 19.0f
                : role == "power" ? powerKey(button.getLocalBounds().toFloat()).expanded(5).getRight() + 8 - r.getX()
                : juce::jmin(30.0f, r.getHeight() - 2) + 12;
            const auto textBox = r.withTrimmedLeft(left).withTrimmedRight(role == "preset" ? 17.0f : 3.0f).toNearestInt();
            glowFittedText(g, button.getButtonText(), textBox,
                legend.withAlpha(button.isEnabled() ? 1.0f : lightFascia ? .80f : .56f),
                juce::Justification::centred, 1, .8f);
            return;
        }
        const auto textColour = button.findColour(button.getToggleState() ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId);
        // Match JUCE's exact fit and insets for both halo and foreground.
        const auto font = getTextButtonFont(button, button.getHeight()); g.setFont(font);
        const int yIndent = juce::jmin(4, button.proportionOfHeight(.3f));
        const int corner = juce::jmin(button.getHeight(), button.getWidth()) / 2;
        const int fontHeight = juce::roundToInt(font.getHeight() * .6f);
        const int left = juce::jmin(fontHeight, 2 + corner / (button.isConnectedOnLeft() ? 4 : 2));
        const int right = juce::jmin(fontHeight, 2 + corner / (button.isConnectedOnRight() ? 4 : 2))
            + int(button.getProperties()["auraTrailingButtonWidth"]);
        if (button.getWidth() > left + right)
            glowFittedText(g, button.getButtonText(),
                {left, yIndent, button.getWidth() - left - right, button.getHeight() - yIndent * 2},
                textColour.withMultipliedAlpha(button.isEnabled() ? 1.0f : .5f), juce::Justification::centred, 2);
        juce::ignoreUnused(over, down);
    }
    void drawToggleButton(juce::Graphics& g, juce::ToggleButton& button, bool over, bool down) override
    {
        const float size = juce::jmin(15.0f, button.getHeight() * .75f), tick = size * 1.1f;
        drawTickBox(g, button, 4, (button.getHeight() - tick) * .5f, tick, tick,
                    button.getToggleState(), button.isEnabled(), over, down);
        g.setFont(size);
        glowFittedText(g, button.getButtonText(), button.getLocalBounds()
            .withTrimmedLeft(juce::roundToInt(tick) + 10).withTrimmedRight(2),
            button.findColour(juce::ToggleButton::textColourId).withMultipliedAlpha(button.isEnabled() ? 1.0f : .5f),
            juce::Justification::centredLeft, 10);
    }
    // Raised key cap on a dark skirt; pressing sinks the cap and inverts its light.
    void drawButtonBackground(juce::Graphics& g, juce::Button& button, const juce::Colour& colour,
                              bool over, bool down) override
    {
        if (drawApparatus(g, button, over, down)) return;
        const auto bounds = button.getLocalBounds();
        if (bounds.getWidth() < 6 || bounds.getHeight() < 6) return;
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(bounds);
        const bool focused = button.hasKeyboardFocus(true), latched = button.getToggleState();
        const bool workspace = button.getProperties()["auraButtonRole"].toString() == "workspace";
        // A constant 2 px margin holds the focus ring, so focus never resizes or moves the cap.
        const auto outer = bounds.toFloat();
        const auto r = outer.reduced(2.0f);
        const float rad = juce::jlimit(3.0f, 6.0f, r.getHeight() * .22f);
        auto drawFocus = [&]
        {
            if (!focused) return;
            g.setColour(accent);
            if (!workspace) { g.drawRoundedRectangle(outer.reduced(.75f), rad + 1.5f, 1.5f); return; }
            // Keyboard cursor brackets never look like another latched page.
            const auto frame = outer.reduced(.75f);
            const float leg = juce::jmin(7.0f, frame.getHeight() * .25f);
            for (const float x : {frame.getX(), frame.getRight()})
                for (const float y : {frame.getY(), frame.getBottom()})
                {
                    g.drawLine(x, y, x + (x == frame.getX() ? leg : -leg), y, 1.5f);
                    g.drawLine(x, y, x, y + (y == frame.getY() ? leg : -leg), 1.5f);
                }
        };
        // The caller's colour keeps its hue and meaning; only its chroma is eased toward satin.
        auto c = colour.withMultipliedSaturation(.85f);
        if (workspace && latched) c = c.interpolatedWith(copper.darker(.55f), .28f);
        const auto drawWorkspaceLamp = [&](juce::Rectangle<float> face, bool enabled)
        {
            if (!workspace || face.getWidth() < 44.0f) return;
            const auto lamp = juce::Rectangle<float>(face.getX() + 5.0f,
                face.getCentreY() - face.getHeight() * .25f, 3.0f, face.getHeight() * .5f);
            g.setColour(juce::Colours::black.withAlpha(.45f)); g.fillRoundedRectangle(lamp.expanded(.7f), 1.5f);
            if (latched)
            {
                if (enabled)
                {
                    g.setColour(copper.withAlpha(.18f)); g.fillRoundedRectangle(lamp.expanded(2.0f), 2.5f);
                    g.setColour(copper.withAlpha(.30f)); g.fillRoundedRectangle(lamp.expanded(1.0f), 2.0f);
                }
                g.setColour(copper.withAlpha(enabled ? 1.0f : .35f)); g.fillRoundedRectangle(lamp, 1.5f);
            }
        };
        // Tiny keys have no room for nested chamfers; keep their body inside the same footprint.
        if (r.getWidth() <= 4.0f || r.getHeight() <= 6.0f)
        {
            g.setColour(button.isEnabled() ? c : c.interpolatedWith(base.withAlpha(c.getFloatAlpha()), .55f));
            g.fillRoundedRectangle(r, rad); drawFocus(); return;
        }
        if (!button.isEnabled())
        {
            // Flush, matte and dark: no light or depth, so the half-alpha label still reads.
            g.setColour(juce::Colours::black.withAlpha(.3f)); g.fillRoundedRectangle(r, rad);
            g.setColour(c.interpolatedWith(base.withAlpha(c.getFloatAlpha()), .55f)); g.fillRoundedRectangle(r.reduced(.5f), rad);
            g.setColour(juce::Colours::white.withAlpha(.07f)); g.drawRoundedRectangle(r.reduced(.5f), rad, 1.0f);
            if (latched)
            { g.setColour(muted.withAlpha(.3f)); g.drawRoundedRectangle(r.reduced(2.0f), juce::jmax(1.0f, rad - 1.5f), 1.0f); }
            drawWorkspaceLamp(r.reduced(.5f), false);
            drawFocus(); return;
        }
        const float depth = 2.0f;
        // Pressed sinks the cap onto its skirt; a latched toggle rests partway down.
        const auto pose = motion.read(button, over, down);
        const float rest = latched ? (workspace ? 1.5f : .75f) : -.55f * pose.light;
        const float sink = rest + (depth - .5f - rest) * pose.press;
        const auto cap = r.withTrimmedBottom(depth).translated(0, sink);
        // Line insets never cross on narrow keys.
        const float edge = juce::jmin(rad, cap.getWidth() * .5f);
        const bool tallEnough = cap.getHeight() > edge * 2.0f + 2.0f;
        // Mounting seam: a dark contact cut around the whole key.
        g.setColour(juce::Colours::black.withAlpha(.55f)); g.fillRoundedRectangle(r, rad);
        // Metal thickness under the cap, lit from the left like the chassis.
        auto body = r.reduced(.5f, 0);
        body = body.withTop(juce::jmin(body.getBottom() - 1.0f, cap.getY() + rad));
        g.setGradientFill(juce::ColourGradient(c.darker(.3f), body.getX(), 0, c.darker(.75f), body.getRight(), 0, false));
        g.fillRoundedRectangle(body, juce::jmin(rad, body.getHeight() * .5f));
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.drawRoundedRectangle(r.reduced(.5f), rad, 1.0f);
        // Opaque enamel face; pressed inverts its fall-off a little.
        juce::ColourGradient face(down ? c.darker(.1f) : c.brighter(.05f), 0, cap.getY(),
                                  down ? c.darker(.02f) : c.darker(.1f), 0, cap.getBottom(), false);
        g.setGradientFill(face); g.fillRoundedRectangle(cap, rad);
        {
            // Quiet broad response from the upper left, gone before the legend centre.
            juce::Graphics::ScopedSaveState faceClip(g);
            juce::Path capPath; capPath.addRoundedRectangle(cap, rad);
            g.reduceClipRegion(capPath);
            const auto wash = down ? juce::Colours::black.withAlpha(.12f)
                               : juce::Colours::white.withAlpha(.045f + .115f * pose.light);
            g.setGradientFill(juce::ColourGradient(wash, cap.getX(), cap.getY(), wash.withAlpha(0.0f),
                cap.getX() + cap.getWidth() * .55f, cap.getBottom(), false));
            g.fillRect(cap);
        }
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawRoundedRectangle(cap.reduced(.5f), rad, 1.0f);
        // Discrete chamfers: lit top and left arrises, shaded right and lower arrises; hover lifts only the light.
        const auto topLight = down ? juce::Colours::black.withAlpha(.25f)
                                   : juce::Colours::white.withAlpha(.19f + .27f * pose.light);
        g.setGradientFill(juce::ColourGradient(topLight, cap.getX(), 0, topLight.withMultipliedAlpha(.2f), cap.getRight(), 0, false));
        g.drawLine(cap.getX() + edge, cap.getY() + 1.5f, cap.getRight() - edge, cap.getY() + 1.5f, 1.0f);
        if (tallEnough)
        {
            if (!down)
            {
                g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(over ? .14f : .1f), 0, cap.getY(),
                    juce::Colours::transparentWhite, 0, cap.getBottom(), false));
                g.drawLine(cap.getX() + 1.5f, cap.getY() + edge, cap.getX() + 1.5f, cap.getBottom() - edge, 1.0f);
            }
            g.setColour(juce::Colours::black.withAlpha(.26f));
            g.drawLine(cap.getRight() - 1.5f, cap.getY() + edge, cap.getRight() - 1.5f, cap.getBottom() - edge, 1.0f);
        }
        g.setColour(juce::Colours::black.withAlpha(down ? .12f : .26f));
        g.drawLine(cap.getX() + edge, cap.getBottom() - 1.5f, cap.getRight() - edge, cap.getBottom() - 1.5f, 1.0f);
        if (latched)
        {
            // Selected: a pale silver inner rim and latch lamp, distinct from the outer focus ring.
            g.setColour(workspace ? copper.withAlpha(.50f) : accent.withAlpha(.35f));
            g.drawRoundedRectangle(cap.reduced(2.0f), juce::jmax(1.0f, rad - 1.5f), 1.0f);
            if (!workspace && cap.getWidth() >= 44.0f)
            {
                g.setColour(accent.withAlpha(.85f));
                g.fillRoundedRectangle(cap.getX() + 4.0f, cap.getCentreY() - cap.getHeight() * .22f,
                                       2.0f, cap.getHeight() * .44f, 1.0f);
            }
        }
        drawWorkspaceLamp(cap, true);
        drawFocus();
    }
    void drawComboBoxTextWhenNothingSelected(juce::Graphics& g, juce::ComboBox& box, juce::Label& display) override
    {
        screenText(g, box.getTextWhenNothingSelected(), display.getBorderSize().subtractedFrom(display.getBounds()),
                   display.getFont().getHeight(), box.findColour(juce::ComboBox::textColourId).withAlpha(.65f), display.getJustificationType());
    }
    void drawComboBox(juce::Graphics& g, int width, int height, bool down, int, int, int, int, juce::ComboBox& box) override
    {
        if (width < 4 || height < 4) return;
        inset(g, {0, 0, width, height});
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(0, 0, width, height);
        // One menu actuator, no fictitious stepped positions; the real name stays in the window.
        const bool en = box.isEnabled(), over = en && box.isMouseOverOrDragging(), pressed = en && down;
        const auto window = juce::Rectangle<float>(0, 0, float(width), float(height));
        const float wrad = juce::jlimit(3.0f, 7.0f, juce::jmin(window.getWidth(), window.getHeight()) * .25f);
        // The cut's lower lip catches the upper-left light; the upper walls already fall into shadow.
        if (width > 2 * wrad + 2 && height >= 6)
        {
            g.setColour(juce::Colours::white.withAlpha(en ? .06f : .03f));
            g.drawLine(wrad, window.getBottom() - 1.5f, window.getRight() - wrad, window.getBottom() - 1.5f, .8f);
        }
        const float x = float(width) - 17, y = float(height) * .5f;
        if (en && box.getComponentID() == "live-machine-choice" && width >= 36 && height >= 22)
        {
            const float cy = y + (pressed ? 1.f : 0.f);
            const auto tint = over || box.hasKeyboardFocus(true) ? hifi::ink : hifi::copper;
            const juce::Rectangle<float> lens{x - 7.f, cy - 7.f, 10.5f, 10.5f};
            const juce::Line<float> stem{x + 2.f, cy + 2.f, x + 7.f, cy + 7.f};
            g.setColour(tint.withAlpha(.16f)); g.drawEllipse(lens, 3.6f); g.drawLine(stem, 3.6f);
            g.setColour(tint); g.drawEllipse(lens, 1.6f); g.drawLine(stem, 1.8f);
            if (box.hasKeyboardFocus(true)) { g.setColour(accent); g.drawRoundedRectangle(window.reduced(1), 6, 1); }
            return;
        }
        if (!en && bool(box.getProperties()["auraLiveInput"]) && width >= 36 && height >= 22)
        {
            juce::Path lock;
            lock.startNewSubPath(x - 4, y);
            lock.lineTo(x - 4, y - 3);
            lock.addCentredArc(x, y - 3, 4.f, 4.f, 0.f, -juce::MathConstants<float>::halfPi,
                juce::MathConstants<float>::halfPi);
            lock.lineTo(x + 4, y);
            hifi::screenPath(g, lock, hifi::muted, 1.6f);
            g.setColour(hifi::muted);
            g.fillRoundedRectangle(x - 6, y - 1, 12.f, 8.f, 2.f);
            g.setColour(juce::Colours::black);
            g.fillEllipse(x - 1, y + 1.5f, 2.f, 2.f);
            return;
        }
        // A menu has one moving chevron. Keep the actual selection and hit
        // target fixed, and request motion only in the recessed end key.
        const bool open = en && box.isPopupActive();
        const auto endKey = juce::Rectangle<int>(juce::jmax(0, width - 32), 0, juce::jmin(32, width), height);
        const auto pose = motion.read(box, over || open || box.hasKeyboardFocus(true),
                                      pressed || open, -1.f, false, endKey);
        const auto centre = juce::Point<float>(width < 32 ? width * .5f : x, y);
        const float side = juce::jlimit(8.f, 22.f, float(juce::jmin(width, height)) - 8.f);
        const auto cap = juce::Rectangle<float>(side, side).withCentre(centre);
        const float radius = juce::jmin(5.f, side * .24f);
        const auto light = pose.light, press = pose.press;
        const auto glow = copper.interpolatedWith(ink, .55f * light);
        g.setColour(juce::Colours::black.withAlpha(.46f));
        g.fillRoundedRectangle(cap.expanded(1.f), radius + 1.f);
        const auto top = cap.translated(0.f, 1.2f * press - .45f * light);
        const auto enamel = en ? juce::Colour(0xff49433a).interpolatedWith(juce::Colour(0xff716048), light)
                               : juce::Colour(0xff333332);
        g.setGradientFill(juce::ColourGradient(enamel, 0.f, top.getY(), enamel.darker(.68f), 0.f, top.getBottom(), false));
        g.fillRoundedRectangle(top, radius);
        g.setColour(glow.withAlpha(en ? .32f + .36f * light : .12f));
        g.drawRoundedRectangle(top.reduced(.5f), radius, 1.f);
        const float span = side * .235f;
        juce::Path arrow;
        arrow.startNewSubPath(-span, -span * .44f);
        arrow.lineTo(0.f, span * .48f);
        arrow.lineTo(span, -span * .44f);
        const auto position = juce::AffineTransform::rotation(juce::MathConstants<float>::pi * press)
            .translated(top.getCentreX(), top.getCentreY());
        const auto stroke = [](float weight) {
            return juce::PathStrokeType(weight, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
        };
        g.setColour(glow.withAlpha(.16f * light));
        if (light > 0.f) g.strokePath(arrow, stroke(4.f), position);
        g.setColour(en ? glow : muted.withAlpha(.64f));
        g.strokePath(arrow, stroke(juce::jlimit(1.25f, 2.f, side * .10f)), position);
        if (box.hasKeyboardFocus(true)) { g.setColour(accent); g.drawRoundedRectangle(window.reduced(1), 6, 1); }
    }
    // NODE output trim: etched -60..+18 dB ring on the card metal, knurled black skirt,
    // spun cap and copper index. Draws control position only; no level or signal claim.
    void drawNodeTrimDial(juce::Graphics& g, juce::Rectangle<float> area, float position,
                          float start, float end, juce::Slider& slider)
    {
        const float r = juce::jmin(area.getWidth(), area.getHeight()) * .5f;
        if (r < 14) return;
        const bool en = slider.isEnabled(), hot = en && slider.isMouseOverOrDragging();
        const float cx = area.getCentreX(), cy = area.getCentreY();
        const float angle = start + juce::jlimit(0.0f, 1.0f, position) * (end - start);
        auto at = [&](double db) { return start + float(slider.valueToProportionOfLength(db)) * (end - start); };
        auto pt = [&](float a, float d) { return juce::Point<float>(cx + std::sin(a) * d, cy - std::cos(a) * d); };
        auto disc = [&](float d) { return juce::Rectangle<float>(cx - d, cy - d, d * 2, d * 2); };
        const auto etch = juce::Colour(0xff2b2d2a).withMultipliedAlpha(en ? 1.0f : .55f);
        const auto lip = juce::Colours::white.withAlpha(en ? .36f : .16f);
        const float ring = .70f * r;
        // Engraved cuts: dark groove with a lit lower lip, the card legends' idiom.
        juce::Path scale; scale.addCentredArc(cx, cy, ring, ring, 0, start, end, true);
        g.setColour(lip); g.strokePath(scale, juce::PathStrokeType(.8f), juce::AffineTransform::translation(0, .7f));
        g.setColour(etch); g.strokePath(scale, juce::PathStrokeType(.8f));
        for (int db = -60; db <= 18; db += 6)
        {
            const bool major = db == -60 || db == -36 || db == -12 || db == 0 || db == 18;
            const auto p0 = pt(at(double(db)), ring), p1 = pt(at(double(db)), ring + (major ? .16f : .09f) * r);
            g.setColour(lip); g.drawLine({p0.translated(0, .6f), p1.translated(0, .6f)}, major ? 1.1f : .7f);
            g.setColour(db == 0 && en ? copper : etch); g.drawLine({p0, p1}, major ? 1.1f : .7f);
        }
        // In the short sidewall the full value sits beside the dial.
        // A clipped -36 or +18 on this scale reads as a different gain.
        if (r >= 28.f)
        {
            const juce::Font font(juce::FontOptions(juce::jmax(6.5f, .21f * r), juce::Font::bold));
            g.setFont(font);
            for (const int db : {-60, -36, -12, 0, 18})
            {
                const auto box = juce::Rectangle<float>(.5f * r, font.getHeight() + 1.0f)
                    .withCentre(pt(at(double(db)), 1.02f * r)).constrainedWithin(area);
                const auto text = juce::String(db > 0 ? "+" : "") + juce::String(db);
                g.setColour(lip); g.drawText(text, box.translated(0, .6f), juce::Justification::centred, false);
                g.setColour(etch); g.drawText(text, box, juce::Justification::centred, false);
            }
        }
        // Black machined skirt; knurl turns with the knob, light stays top-left.
        const float body = .56f * r, face = .42f * r;
        g.setColour(juce::Colours::black.withAlpha(en ? .55f : .3f));
        g.fillEllipse(disc(body + .6f).translated(0, en ? 2.2f : 1.0f));
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff3c3f3d), cx, cy - body, juce::Colour(0xff0c0e0e), cx, cy + body, false));
        g.fillEllipse(disc(body));
        for (int i = 0; i < 48; ++i)
        {
            const float a = angle + juce::MathConstants<float>::twoPi * float(i) / 48;
            const float light = juce::jmax(0.0f, std::cos(a + juce::MathConstants<float>::pi * .25f));
            g.setColour(juce::Colour(0xffd8dad6).withAlpha((en ? .08f + .30f * light : .06f) + (hot ? .05f : 0.0f)));
            g.drawLine({pt(a, face + 1.4f), pt(a, body - .8f)}, .7f);
        }
        // Chamfer lit from above, then the shared spun cap and a copper-inlaid milled index.
        const auto cap = disc(face);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xffe2e3dd), cx, cy - face, juce::Colour(0xff2a2c2a), cx, cy + face, false));
        g.drawEllipse(cap.expanded(.8f), 1.5f);
        turnedCap(g, cap, en);
        g.setColour(juce::Colours::black.withAlpha(en ? .6f : .3f)); g.drawLine({pt(angle, face * .28f), pt(angle, face - 1.0f)}, 2.6f);
        g.setColour(en ? copper : muted.withAlpha(.55f)); g.drawLine({pt(angle, face * .30f), pt(angle, face - 1.5f)}, 1.3f);
        if (en && slider.hasKeyboardFocus(false)) { g.setColour(accent); g.drawEllipse(disc(body + 2.0f), 1.2f); }
    }
    // Knurled skirt around a spun, brushed face; copper pointer only while enabled.
    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height, float position,
                         float start, float end, juce::Slider& slider) override
    {
        if (slider.getComponentID() == "monitor-master-gain")
        {
            drawAnalogMasterDial(g, {float(x), float(y), float(width), float(height)}, position, start, end, slider);
            return;
        }
        if (slider.getProperties()["auraNodeTrimDial"])
        {
            drawNodeTrimDial(g, {float(x), float(y), float(width), float(height)}, position, start, end, slider);
            return;
        }
        drawPanelDial(g, {x,y,width,height}, position, start, end, slider);
    }

    // This layer depends only on the bounds and enabled state. The shadow
    // overlaps the lower arc, so it is composited between the scale and pointer.
    static void drawPanelDialBody(juce::Graphics& g, juce::Rectangle<int> bounds, bool en)
    {
        if (bounds.isEmpty()) return;
        const auto centre = bounds.toFloat().getCentre();
        const auto cx = centre.x, cy = centre.y;
        const float radius = float(juce::jmin(bounds.getWidth(), bounds.getHeight())) * .33f;
        auto point = [&](float a, float r) { return juce::Point<float>(cx + std::sin(a) * r, cy - std::cos(a) * r); };
        const auto body = juce::Rectangle<float>(cx - radius, cy - radius, radius * 2, radius * 2);
        g.setColour(juce::Colours::black.withAlpha(en ? .75f : .4f)); g.fillEllipse(body.expanded(1).translated(0, en ? 3.0f : 1.5f));
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff8f9a9c), cx - radius, cy - radius,
            juce::Colour(0xff22292c), cx + radius, cy + radius, false)); g.fillEllipse(body);
        g.setColour(juce::Colour(0xff0c1012)); g.fillEllipse(body.reduced(1.5f));
        for (int i = 0; i < 60; ++i)
        {
            const float a = juce::MathConstants<float>::twoPi * float(i) / 60;
            const float light = .5f + .5f * std::cos(a + .785f);
            g.setColour((i % 2 ? juce::Colours::black : juce::Colour(0xffb4bcbc)).withAlpha(i % 2 ? .5f : (en ? .12f + .38f * light : .14f)));
            g.drawLine({point(a, radius - 1.8f), point(a, radius - 4.6f)}, .8f);
        }
        auto face = body.reduced(5);
        turnedCap(g, face, en);
        g.setColour(juce::Colours::white.withAlpha(en ? .16f : .07f)); g.drawEllipse(face, .7f);
        g.setColour(juce::Colours::black.withAlpha(.28f)); g.drawEllipse(face.reduced(1.3f), .7f);
    }

    static void drawPanelDial(juce::Graphics& g, juce::Rectangle<int> bounds, float position,
                              float start, float end, juce::Slider& slider,
                              const juce::Image& plate = {}, float scaleFactor = 1.f)
    {
        if (bounds.isEmpty()) return;
        const bool en = slider.isEnabled();
        const auto centre = bounds.toFloat().getCentre();
        const auto cx = centre.x, cy = centre.y;
        const float radius = float(juce::jmin(bounds.getWidth(), bounds.getHeight())) * .33f;
        const float p = juce::jlimit(0.0f, 1.0f, position), angle = start + p * (end - start);
        const bool bipolar = slider.getMinimum() < 0 && slider.getMaximum() > 0;
        const float p0 = bipolar ? juce::jlimit(0.0f, 1.0f, float(slider.valueToProportionOfLength(0.0))) : 0.0f;
        const float lo = juce::jmin(p0, p), hi = juce::jmax(p0, p);
        auto point = [&](float a, float r) { return juce::Point<float>(cx + std::sin(a) * r, cy - std::cos(a) * r); };
        // A silver panel needs dark engravings. Other dials keep their
        // original scale unless the individual control specifies the ink.
        const auto outline = slider.isColourSpecified(juce::Slider::rotarySliderOutlineColourId)
            ? slider.findColour(juce::Slider::rotarySliderOutlineColourId) : muted.withAlpha(.4f);
        const auto progressInk = slider.isColourSpecified(juce::Slider::rotarySliderFillColourId)
            ? slider.findColour(juce::Slider::rotarySliderFillColourId) : accent;
        const bool numbered = radius >= 64.f && bool(slider.getProperties()["auraIntegerScale"]);
        juce::Path scale; scale.addCentredArc(cx, cy, radius + 3, radius + 3, 0, start, end, true);
        g.setColour(outline.withMultipliedAlpha(.4f)); g.strokePath(scale, juce::PathStrokeType(1.2f));
        if (hi - lo > .001f)
        {
            juce::Path progress;
            progress.addCentredArc(cx, cy, radius + 3, radius + 3, 0, start + lo * (end - start), start + hi * (end - start), true);
            g.setColour((en ? progressInk : muted.withAlpha(.55f)).withMultipliedAlpha(.7f)); g.strokePath(progress, juce::PathStrokeType(1.5f));
        }
        for (int i = 0; i <= 16; ++i)
        {
            const float t = float(i) / 16, a = start + (end - start) * t;
            g.setColour(en && t >= lo - .001f && t <= hi + .001f ? progressInk : outline);
            g.drawLine({point(a, radius + 5), point(a, radius + (i % 4 ? (numbered ? 9 : 7) : (numbered ? 13 : 9)))}, i % 4 ? .8f : 1.2f);
            if (numbered && i % 4 == 0)
            {
                const auto at = point(a, radius + 22.f).roundToInt();
                g.setColour(outline);
                g.setFont(juce::Font(juce::FontOptions(12.f)));
                g.drawText(juce::String(juce::roundToInt(slider.proportionOfLengthToValue(t))),
                    at.x - 12, at.y - 8, 24, 16, juce::Justification::centred, false);
            }
        }
        const auto body = juce::Rectangle<float>(cx - radius, cy - radius, radius * 2, radius * 2);
        if (plate.isValid())
        {
            g.setOpacity(1.f);
            g.drawImageTransformed(plate, juce::AffineTransform::scale(1.f / scaleFactor));
        }
        else
            drawPanelDialBody(g, bounds, en);
        const auto a0 = point(angle, radius * .38f), a1 = point(angle, radius * .74f);
        g.setColour(juce::Colours::black.withAlpha(en ? .55f : .3f)); g.drawLine({a0, a1}, 3.6f);
        g.setColour(en ? copper : muted.withAlpha(.55f)); g.drawLine({a0, a1}, 2.2f);
        if (en && slider.hasKeyboardFocus(false))
        { g.setColour(accent); g.drawEllipse(body.expanded(4), 1.3f); }
    }
    static void horizontalFaderCap(juce::Graphics& g, juce::Rectangle<float> cap, bool en)
    {
        if (en) { g.setColour(juce::Colours::black.withAlpha(.6f)); g.fillRoundedRectangle(cap.translated(0, 2.0f), 3); }
        g.setColour(juce::Colour(en ? 0xff1f2427 : 0xff30373a)); g.fillRoundedRectangle(cap, 3);
        auto top = cap.reduced(1.2f).withTrimmedBottom(1.5f);
        if (! en)
        {
            g.setColour(juce::Colour(0xff4a5255)); g.fillRoundedRectangle(top, 2.5f);
            g.setColour(juce::Colours::white.withAlpha(.08f));
            g.drawLine(top.getX() + 2, top.getY() + .6f, top.getRight() - 2, top.getY() + .6f, .7f);
            return;
        }
        juce::ColourGradient dish(juce::Colour(0xffb0b6b5), top.getX(), 0, juce::Colour(0xffb0b6b5), top.getRight(), 0, false);
        dish.addColour(.3, juce::Colour(0xff899193)); dish.addColour(.5, juce::Colour(0xff626b6e)); dish.addColour(.7, juce::Colour(0xff899193));
        g.setGradientFill(dish); g.fillRoundedRectangle(top, 2.5f);
        g.setColour(juce::Colours::white.withAlpha(.32f));
        g.drawLine(top.getX() + 2, top.getY() + .6f, top.getRight() - 2, top.getY() + .6f, .7f);
        g.setColour(juce::Colours::black.withAlpha(.45f));
        g.drawLine(top.getX() + 1, top.getBottom() + .4f, top.getRight() - 1, top.getBottom() + .4f, .8f);
        g.setColour(juce::Colours::black.withAlpha(.7f)); g.drawRoundedRectangle(cap, 3, .8f);
    }
    void drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height, float pos,
                         float minPos, float maxPos, juce::Slider::SliderStyle style, juce::Slider& slider) override
    {
        const bool en = slider.isEnabled();
        if (style == juce::Slider::LinearHorizontal)
        {
            const float cy = float(y) + float(height) * .5f;
            const float left = float(x), right = float(x + width);
            g.setColour(juce::Colour(0xff070a0c)); g.fillRoundedRectangle(left, cy - 3, float(width), 6, 3);
            g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawLine(left + 3, cy - 2.5f, right - 3, cy - 2.5f, .8f);
            g.setColour(muted.withAlpha(.22f)); g.drawLine(left + 3, cy + 3, right - 3, cy + 3, .8f);
            const bool bipolar = slider.getMinimum() < 0 && slider.getMaximum() > 0;
            const float origin = bipolar ? left + float(width) * float(slider.valueToProportionOfLength(0)) : left;
            g.setColour(en ? accent.withAlpha(.65f) : muted.withAlpha(.3f));
            g.drawLine(juce::jmin(origin, pos), cy, juce::jmax(origin, pos), cy, 2);
            if (bool(slider.getProperties()["auraGainFader"]))
            {
                // Engraved output-trim scale, using the same value mapping as
                // the cap. Thin markings and labels on compact hardware faces.
                const bool labels = height >= 30 && width >= 50 && slider.getWidth() >= 30;
                const bool metal = bool(slider.getProperties()["auraGainScaleOnMetal"]);
                float ticked[10], labelled[10]; int nt = 0, nl = 0;
                g.setFont(juce::Font(juce::FontOptions(7.5f)));
                for (const int db : {0, 18, -60, -24, -12, 12, -36, -48, 6, -6})
                {
                    if (db < slider.getMinimum() || db > slider.getMaximum()) continue;
                    const float xx = left + float(width) * float(slider.valueToProportionOfLength(double(db)));
                    const auto clear = [xx](const float* xs, int n, float gap)
                    { for (int i = 0; i < n; ++i) if (std::abs(xs[i] - xx) < gap) return false; return true; };
                    if (!clear(ticked, nt, 5.0f)) continue;
                    ticked[nt++] = xx;
                    const auto legend = metal ? (db == 0 ? juce::Colour(0xff705138) : juce::Colour(0xff4d4b43))
                                              : db == 0 ? accent : muted;
                    const auto colour = legend.withAlpha(en ? (db == 0 ? 1.0f : metal ? .9f : .7f) : .35f);
                    g.setColour(colour);
                    g.drawLine(xx, cy + 4.5f, xx, cy + (db == 0 && !labels ? 9.5f : 7.0f), db == 0 ? 1.4f : .7f);
                    if (db == 0) g.drawLine(xx, cy - 9.5f, xx, cy - 4.5f, 1.4f);
                    if (labels && clear(labelled, nl, 26.0f))
                    {
                        labelled[nl++] = xx;
                        const int top = juce::roundToInt(cy + 8.0f);
                        const int lx = juce::roundToInt(juce::jlimit(0.0f, float(slider.getWidth() - 18), xx - 9.0f));
                        glowText(g, juce::String(db), {lx, top, 18, y + height - top}, g.getCurrentFont(), colour, juce::Justification::centred);
                    }
                }
            }
            else if (bipolar)
            { g.setColour(muted.withAlpha(.7f)); g.drawLine(origin, cy - 7, origin, cy - 4, 1); }
            const auto cap = juce::Rectangle<float>(pos - 6, cy - 7, 12, 14);
            horizontalFaderCap(g, cap, en);
            g.setColour(en ? copper : muted); g.drawLine(pos, cy - 4, pos, cy + 4, 1.3f);
            if (en && slider.hasKeyboardFocus(false))
            { g.setColour(accent); g.drawRoundedRectangle(cap.expanded(2), 4, 1.2f); }
            return;
        }
        if (style != juce::Slider::LinearVertical)
        { juce::LookAndFeel_V4::drawLinearSlider(g, x, y, width, height, pos, minPos, maxPos, style, slider); return; }
        drawVerticalFaderTrack(g, {x, y, width, height}, slider);
        drawVerticalFaderCap(g, float(x) + float(width) * .5f, pos, slider);
    }
    static void drawVerticalFaderTrack(juce::Graphics& g, juce::Rectangle<int> track, juce::Slider& slider)
    {
        const bool en = slider.isEnabled();
        const auto x = track.getX(), y = track.getY(), width = track.getWidth(), height = track.getHeight();
        const float cx = float(x) + float(width) * .5f;
        g.setColour(juce::Colour(0xff070a0c)); g.fillRoundedRectangle(cx - 4, float(y), 8, float(height), 4);
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawLine(cx - 3.5f, float(y) + 4, cx - 3.5f, float(y + height) - 4, 1);
        g.setColour(juce::Colour(0xff4c5558)); g.drawLine(cx + 4, float(y) + 4, cx + 4, float(y + height) - 4, 1);
        if (bool(slider.getProperties()["auraGainFader"]))
        {
            int labelled[10]; int count = 0;
            // The moving 36px cap, its focus ring and the legend halo all
            // need clearance. Shorten the tick beside the digits first.
            const int half = width / 2;
            const int inset = juce::jlimit(22, 32, half - 23);
            const int labelWidth = juce::jmin(22, half - inset - 1);
            const bool right = bool(slider.getProperties()["auraGainScaleRight"]);
            const int labelX = right ? x + width - half + inset : x + half - inset - labelWidth;
            const float nearTick = float(inset - 4), farTick = float(juce::jmin(half - 1, 28));
            g.setFont(juce::Font(juce::FontOptions(12.0f)));
            for (const int db : {0, 18, -60, -24, -12, 12, -36, -48, 6, -6})
            {
                if (db < slider.getMinimum() || db > slider.getMaximum()) continue;
                const float yy = float(y) + float(height) * float(1.0 - slider.valueToProportionOfLength(double(db)));
                const auto colour = (db == 0 ? accent : muted).withAlpha(en ? (db == 0 ? 1.0f : .75f) : .35f);
                g.setColour(colour);
                const auto thickness = db == 0 ? 1.5f : .7f;
                g.drawLine(cx - (right ? farTick : nearTick), yy, cx - 8, yy, thickness);
                g.drawLine(cx + 8, yy, cx + (right ? nearTick : farTick), yy, thickness);
                if (height < 32 || labelWidth < 12) continue;
                // The thumb already reserves space beyond both travel ends.
                // Use that space to line the end labels up with their marks.
                const int centre = juce::roundToInt(y >= 8 ? yy : juce::jlimit(float(y + 8), float(y + height - 8), yy));
                // Keep 12px type plus a pixel of halo on either side. This
                // still fits the +/-6 marks on the 184px compact rack rail.
                bool fits = true;
                for (int i=0;i<count;++i) fits &= std::abs(labelled[i]-centre)>=14;
                if (fits)
                {
                    labelled[count++] = centre;
                    const auto text = db > 0 ? "+" + juce::String(db) : juce::String(db);
                    glowFittedText(g, text, {labelX, centre - 7, labelWidth, 14},
                                   colour, right ? juce::Justification::centredLeft : juce::Justification::centredRight, 1, .6f);
                }
            }
        }
        else for (int i = 0; i <= 10; ++i)
        {
            const float yy = float(y) + float(height) * float(i) / 10;
            g.setColour(muted.withAlpha(.4f)); g.drawLine(cx - 22, yy, cx - 13, yy, 1); g.drawLine(cx + 13, yy, cx + 22, yy, 1);
        }
    }
    void drawVerticalFaderCap(juce::Graphics& g, float cx, float pos, juce::Slider& slider)
    {
        const auto frame = juce::Rectangle<float>(cx - 22, pos - 16, 44, 32);
        if (!g.clipRegionIntersects(frame.getSmallestIntegerContainer())) return;
        const bool enabled = slider.isEnabled();
        const auto scale = g.getInternalContext().getPhysicalPixelScaleFactor();
        {
            juce::Graphics::ScopedSaveState saved(g);
            if (!std::isfinite(scale) || scale <= 0 || scale > 4 || g.getInternalContext().isVectorDevice())
            {
                g.addTransform(juce::AffineTransform::translation(cx, pos));
                paintVerticalGrip(g, enabled);
            }
            else
            {
                // A 44 x 32 frame has integral edges at each quarter step. Where the
                // device and raster match, translate on the pixel grid without filtering.
                const int quarters = juce::jmax(4, juce::roundToInt(scale * 4.f));
                auto& image = enabled ? activeGrip : inactiveGrip;
                if (image.getWidth() != 11 * quarters)
                {
                    juce::Image raster(juce::Image::ARGB, 11 * quarters, 8 * quarters, true, juce::SoftwareImageType());
                    {
                        juce::Graphics surface(raster);
                        surface.addTransform(juce::AffineTransform::scale(float(quarters) * .25f));
                        surface.setOrigin(22, 16);
                        paintVerticalGrip(surface, enabled);
                    }
                    image = juce::NativeImageType{}.convert(raster);
                }
                if (std::abs(float(quarters) - scale * 4.f) < .001f)
                    g.setImageResamplingQuality(juce::Graphics::lowResamplingQuality);
                g.setColour(juce::Colours::white);
                g.drawImage(image, frame);
            }
        }
        if (!enabled) return;
        // The fine index follows the actual value even between physical pixels.
        g.setColour(juce::Colour(0xffffc986));
        g.fillRect(cx - 15.25f, pos - .6f, 30.5f, 1.2f);
        if (slider.hasKeyboardFocus(false))
        {
            g.setColour(accent); g.drawRoundedRectangle(frame.reduced(2, 4), 4, 1.2f);
        }
    }

private:
    // One face per state for this theme, shared by every strip. Values, meter
    // lights, hover and keyboard focus never become part of the cached material.
    juce::Image activeGrip, inactiveGrip;
    static void paintVerticalGrip(juce::Graphics& g, bool enabled)
    {
        using C = juce::Colour;
        using Box = juce::Rectangle<float>;
        const Box cap(-18, -10, 36, 20), face(-17, -9, 34, 16.8f);
        const auto layer = [&](Box box, float radius, juce::uint32 colour)
        {
            g.setColour(C(colour)); g.fillRoundedRectangle(box, radius);
        };
        // A small diffuse shadow sits under the skirt. Keep the outer edge inside the halo.
        if (enabled)
        {
            layer(cap.expanded(1.6f).translated(.4f, 2.7f), 4, 0x23000000);
            layer(cap.expanded(.7f).translated(.2f, 2.5f), 3, 0x39000000);
            layer(cap.translated(0, 2.0f), 2.5f, 0x6d000000);
        }
        layer(cap.expanded(.35f), 2.8f, 0xff07090a);
        layer(cap, 2.5f, 0xff363a3c);
        if (!enabled)
        {
            layer(face, 1.9f, 0xff51595b);
            layer({-14, -1, 28, 2}, .45f, 0xff1a1b19);
            return;
        }
        // A bright rear lip falls into a dark scoop, then catches the lower shoulder.
        juce::ColourGradient saddle(C(0xfffaf6e9), 0, -9, C(0xff555b5c), 0, 7.8f, false);
        saddle.addColour(.07, C(0xffc3c7c5));
        saddle.addColour(.18, C(0xff888d90));
        saddle.addColour(.41, C(0xff4a5155));
        saddle.addColour(.58, C(0xff30373a));
        saddle.addColour(.70, C(0xff737b7c));
        saddle.addColour(.85, C(0xffbfc4c1));
        saddle.addColour(.935, C(0xffe7e7dc));
        g.setGradientFill(saddle); g.fillRoundedRectangle(face, 1.9f);
        juce::ColourGradient edge(C(0xaa141719), -17, 0, C(0xcb101414), 17, 0, false);
        edge.addColour(.035, C(0x7bf8fbf4)); edge.addColour(.09, C(0x00ffffff));
        edge.addColour(.32, C(0x1cfff8ef)); edge.addColour(.67, C(0x05000000));
        edge.addColour(.90, C(0x00000000)); edge.addColour(.955, C(0x73151a1a));
        edge.addColour(.977, C(0x83aeaca4));
        g.setGradientFill(edge); g.fillRoundedRectangle(face, 1.9f);
        // The four fine cuts share a lit upper edge. Keep the index recessed between them.
        for (const float y : { -6.f, -3.6f, 3.6f, 6.f })
        {
            layer({-13, y, 26, .58f}, .29f, 0x93fffef6);
            layer({-13, y - .73f, 26, .83f}, .38f, 0x930d1114);
        }
        layer({-16.5f, -1.73f, 33, 3.46f}, .45f, 0xff151616);
        layer({-15.6f, -.99f, 31.2f, 1.98f}, .38f, 0xffbf7643);
        layer({-15.f, 8.25f, 30, .52f}, .25f, 0x55dae5e2);
    }
};

inline ControlMotion::Pose controlPose(juce::Component& owner, bool over, bool down, float position = -1.f,
                                       juce::Rectangle<int> damage = {})
{
    if (auto* theme = dynamic_cast<LookAndFeel*>(&owner.getLookAndFeel()))
        return theme->motion.read(owner, over, down, position, false, damage);
    return {over ? 1.f : 0.f, down ? 1.f : 0.f, position};
}
}
