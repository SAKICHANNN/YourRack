#include "PixelDisplay.h"
#include <array>
#include <type_traits>
#include <cstring>
#include <deque>

#if JUCE_INTEL && JUCE_64BIT
 #include <emmintrin.h>
#endif

namespace aura::hifi
{
#if JUCE_INTEL && JUCE_64BIT
namespace
{
// Same zero outside the mask and per-pass integer rounding as JUCE's
// single-channel shadow. Work along rows, including in the vertical pass.
void blurRow(juce::uint8* dst, const juce::uint8* a, const juce::uint8* b, const juce::uint8* c, int width) noexcept
{
    const auto zero = _mm_setzero_si128();
    const auto one = _mm_set1_epi16(1);
    // Exact unsigned /3 for sums 1..766.
    const auto third = _mm_set1_epi16(21846);
    int i = 0;
    for (; i + 16 <= width; i += 16)
    {
        const auto u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
        const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
        const auto w = _mm_loadu_si128(reinterpret_cast<const __m128i*>(c + i));
        const auto average = [=](__m128i x, __m128i y, __m128i z)
        {
            return _mm_mulhi_epu16(_mm_add_epi16(_mm_add_epi16(x, y), _mm_add_epi16(z, one)), third);
        };
        const auto lo = average(_mm_unpacklo_epi8(u, zero), _mm_unpacklo_epi8(v, zero), _mm_unpacklo_epi8(w, zero));
        const auto hi = average(_mm_unpackhi_epi8(u, zero), _mm_unpackhi_epi8(v, zero), _mm_unpackhi_epi8(w, zero));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_packus_epi16(lo, hi));
    }
    for (; i < width; ++i) dst[i] = juce::uint8((a[i] + b[i] + c[i] + 1) / 3);
}

void blurScreenInk(juce::Image& alpha, int radius)
{
    juce::Image::BitmapData pixels(alpha, juce::Image::BitmapData::readWrite);
    const int w = pixels.width, h = pixels.height;
    jassert(pixels.pixelStride == 1 && w >= 3 && h >= 3);
    juce::HeapBlock<juce::uint8> workspace(size_t(w) * (h + 1));
    auto* temp = workspace.getData();
    auto* outside = temp + w * h;
    std::fill_n(outside, w, juce::uint8{});
    const auto horizontal = [w](juce::uint8* dst, const juce::uint8* src)
    {
        dst[0] = juce::uint8((src[0] + src[1] + 1) / 3);
        blurRow(dst + 1, src, src + 1, src + 2, w - 2);
        dst[w - 1] = juce::uint8((src[w - 2] + src[w - 1] + 1) / 3);
    };
    // Two passes per unit of radius. The second lands back in the mask.
    for (int y = 0; y < h; ++y)
    {
        auto* row = pixels.getLinePointer(y);
        for (int pass = 0; pass < radius; ++pass)
        {
            horizontal(temp, row);
            horizontal(row, temp);
        }
    }
    const auto vertical = [&](juce::uint8* dst, int toStride, const juce::uint8* src, int fromStride)
    {
        for (int y = 0; y < h; ++y)
        {
            const auto* row = src + y * fromStride;
            blurRow(dst + y * toStride, y == 0 ? outside : row - fromStride, row,
                    y + 1 == h ? outside : row + fromStride, w);
        }
    };
    for (int pass = 0; pass < radius; ++pass)
    {
        vertical(temp, w, pixels.data, pixels.lineStride);
        vertical(pixels.data, pixels.lineStride, temp, w);
    }
}

template<int count, typename Pixel>
bool blankPixels(const Pixel* p) noexcept
{
    static_assert((sizeof(Pixel) == 1 || sizeof(Pixel) == 4) && (count == 1 || count == 4));
    const auto* words = reinterpret_cast<const __m128i*>(p);
    auto block = _mm_loadu_si128(words);
    if constexpr (count == 4)
        block = _mm_or_si128(_mm_or_si128(block, _mm_loadu_si128(words + 1)),
                             _mm_or_si128(_mm_loadu_si128(words + 2), _mm_loadu_si128(words + 3)));
    const int zero = _mm_movemask_epi8(_mm_cmpeq_epi8(block, _mm_setzero_si128()));
    constexpr int alphaBytes = sizeof(Pixel) == 1 ? 0xffff : (0x1111 << juce::PixelARGB::indexA);
    return (zero & alphaBytes) == alphaBytes;
}

// This source is an integer-aligned, single-channel mask over an empty
// target. JUCE's software renderer blends the first pixel of each span
// and applies multiplyAlpha to the rest. Preserve the two rounding rules
// and the full-coverage case without building an edge table for every row.
void scaleHaloRow(juce::uint8* out, const juce::uint8* in, int width, juce::uint8 opacity) noexcept
{
    out[0] = juce::uint8(((in[0] + int(in[0] == 255)) * opacity) >> 8);
    const auto zero = _mm_setzero_si128();
    const auto full = _mm_set1_epi8(-1);
    const auto factor = _mm_set1_epi16(short(opacity));
    int x = 1;
    for (; x + 16 <= width; x += 16)
    {
        const auto levels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + x));
        const auto previous = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + x - 1));
        const auto extra = _mm_or_si128(_mm_cmpeq_epi8(levels, previous), _mm_cmpeq_epi8(levels, full));
        // Sign-extend the comparison to -1 before subtracting. The
        // full-coverage lane needs 256, so add the correction in words.
        const auto scale = [factor](__m128i values, __m128i correction)
        {
            return _mm_srli_epi16(_mm_mullo_epi16(_mm_sub_epi16(values, correction), factor), 8);
        };
        const auto lo = scale(_mm_unpacklo_epi8(levels, zero), _mm_unpacklo_epi8(extra, extra));
        const auto hi = scale(_mm_unpackhi_epi8(levels, zero), _mm_unpackhi_epi8(extra, extra));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), _mm_packus_epi16(lo, hi));
    }
    for (; x < width; ++x)
    {
        const int level = in[x];
        const int multiplier = level + int(level == in[x - 1] || level == 255);
        out[x] = juce::uint8((multiplier * opacity) >> 8);
    }
}

juce::Image screenHalo(const juce::Image& source, int pad, juce::uint8 opacity)
{
    jassert(source.isSingleChannel());
    juce::Image glow(juce::Image::SingleChannel, source.getWidth() + 2 * pad, source.getHeight() + 2 * pad,
                     true, juce::SoftwareImageType{});
    juce::Image::BitmapData src(source, juce::Image::BitmapData::readOnly);
    juce::Image::BitmapData dst(glow, juce::Image::BitmapData::readWrite);
    for (int y = 0; y < src.height; ++y)
    {
        const auto* in = src.getLinePointer(y);
        auto* out = dst.getLinePointer(y + pad) + pad;
        scaleHaloRow(out, in, src.width, opacity);
    }
    return glow;
}
}
#endif
// JUCE creates Direct2D device pages lazily on the first use of a
// native bitmap. Both layers are always read together. Store them as
// two immutable views on one page while keeping the original alpha,
// sampling transforms and separate tint passes.
static size_t shareInkPage(juce::Image& dots, juce::Image& halo)
{
    const auto width = halo.getWidth(), height = dots.getHeight() + halo.getHeight() + 2;
    if (!dots.isSingleChannel() || !halo.isSingleChannel() || width < dots.getWidth()
        || width > 4096 || height > 4096)
        return 0;

    juce::Image page(juce::Image::SingleChannel, width, height, false, juce::NativeImageType{});
    if (page.isNull() || !page.isSingleChannel()) return 0;
    const int seam = dots.getHeight();
    size_t bytes = 0;
    {
        juce::Image::BitmapData dst(page, juce::Image::BitmapData::writeOnly);
        const juce::Image::BitmapData ink(dots, juce::Image::BitmapData::readOnly);
        const juce::Image::BitmapData haze(halo, juce::Image::BitmapData::readOnly);
        if (dst.pixelStride != 1 || ink.pixelStride != 1 || haze.pixelStride != 1) return 0;
        bytes = size_t(dst.lineStride) * size_t(height);
        // Bilinear sampling at a subimage edge needs the same clamp
        // behaviour as two independent images, even for clipped text.
        for (int y = 0; y < seam; ++y)
        {
            auto* out = dst.getLinePointer(y);
            std::memcpy(out, ink.getLinePointer(y), size_t(ink.width));
            std::memset(out + ink.width, out[ink.width - 1], size_t(width - ink.width));
        }
        std::memcpy(dst.getLinePointer(seam), dst.getLinePointer(seam - 1), size_t(width));
        for (int y = 0; y < haze.height; ++y)
            std::memcpy(dst.getLinePointer(seam + 2 + y), haze.getLinePointer(y), size_t(width));
        std::memcpy(dst.getLinePointer(seam + 1), dst.getLinePointer(seam + 2), size_t(width));
    }
    auto top = page.getClippedImage(dots.getBounds());
    auto bottom = page.getClippedImage(halo.getBounds().translated(0, seam + 2));
    if (top.isNull() || bottom.isNull()) return 0;
    dots = std::move(top);
    halo = std::move(bottom);
    return bytes;
}

void screenText(juce::Graphics& g, const juce::String& text, juce::Rectangle<int> box,
                float size, juce::Colour colour,
                juce::Justification alignment, int lines,
                bool rasterOnCpu)
{
    // A meter can invalidate a tiny part of an otherwise static machine. Do
    // not rasterise its off-clip labels (or evict visible ones) on that pass.
    if (text.isEmpty() || box.isEmpty() || !g.clipRegionIntersects(box.expanded(1))) return;
    const auto bounded = text.substring(0, 384);
    const bool cjk = std::any_of(bounded.begin(), bounded.end(), [](juce::juce_wchar c) { return c >= 0x2e80; });
    const float height = juce::jmax(cjk && box.getHeight() >= 18 ? 13.0f : 8.0f, size);
    const float rasterHeight = cjk ? 48.0f : 32.0f;
    const float pitch = height / rasterHeight;
    const int w = juce::jlimit(1, cjk ? 2880 : 1920, int(std::ceil(box.getWidth() / pitch)));
    const int h = juce::jlimit(1, cjk ? 192 : 128, int(std::ceil(box.getHeight() / pitch)));
    // Keep the optical edge about one logical pixel wide even as display
    // sampling gets denser. Raster resolution must not shrink the halo.
    const int haloRadius = juce::jlimit(2, 16, int(std::round(2.0f / pitch)));
    const int haloPadding = haloRadius + 2;
    struct Raster
    {
        juce::String text;
        int w, h, flags, lines, haloRadius, naturalSpan;
        bool cjk, rasterOnCpu, nativeMasks;
        juce::Point<int> origin;
        juce::Image mask, halo;
        size_t bytes;
    };
    // GUI-thread-only, bounded LRU. Static screens stay hot while changing
    // meter values enter the cache; the byte limit still bounds memory.
    static std::deque<Raster> cache;
    static size_t cachedBytes = 0;
    const int flags = alignment.getFlags();
    // JUCE's Direct2D image-alpha path converts a software image to native
    // storage on every draw. Keep the finished coverage there once, after
    // all CPU edits. Software captures retain their own readback-free entry.
   #if JUCE_WINDOWS
    const auto backend = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
    const bool nativeMasks = rasterOnCpu && backend && backend->getTypeID() == juce::NativeImageType{}.getTypeID();
   #else
    constexpr bool nativeMasks = false;
   #endif
    auto it = std::find_if(cache.begin(), cache.end(), [&](const auto& item)
    {
        if (item.h != h || item.flags != flags || item.lines != lines || item.haloRadius != haloRadius
            || item.cjk != cjk || item.rasterOnCpu != rasterOnCpu || item.nativeMasks != nativeMasks
            || item.text != bounded) return false;
        return item.w == w || (item.naturalSpan > 0 && w >= item.naturalSpan);
    });
    if (it != cache.end() && std::next(it) != cache.end())
    {
        auto recent = std::move(*it); cache.erase(it);
        cache.push_back(std::move(recent)); it = std::prev(cache.end());
    }
    if (it == cache.end())
    {
        // Coverage is read and edited immediately. Keep the intermediate
        // glyphs in CPU memory, including the first render of static text.
        const auto makeRaster = [rasterOnCpu](int width, int height)
        {
            return rasterOnCpu ? juce::Image(juce::Image::ARGB, width, height, true, juce::SoftwareImageType{})
                               : juce::Image(juce::Image::ARGB, width, height, true);
        };
        const juce::Font font(juce::FontOptions(cjk ? juce::Font::getDefaultSansSerifFontName()
                                                    : juce::Font::getDefaultMonospacedFontName(), rasterHeight, juce::Font::bold));
        // Keep JUCE's line fit at the original width and height. A short
        // label can live on a two-line display, leaving megabytes of empty
        // space in its 2x scratch raster. Trim only after shaping.
        // The multilevel display can rasterise white directly into coverage.
        // Keep the binary Latin display in ARGB. JUCE rounds antialiased
        // edges differently by one level, enough to flip a threshold dot.
        const bool alphaGlyphs = rasterOnCpu && cjk;
        const juce::Rectangle<int> full(0, 0, w, h);
        auto region = full;
        juce::GlyphArrangement fitted;
        if (rasterOnCpu && cjk && lines > 0 && lines <= 2 && w >= 720)
        {
            fitted.addFittedText(font, bounded, 0.f, 0.f, float(w), float(h), alignment, lines, .8f);
            const auto ink = fitted.getBoundingBox(0, -1, true);
            if (!ink.isEmpty())
            {
                const auto padded = ink.getSmallestIntegerContainer().expanded(int(rasterHeight) + haloPadding);
                const auto visible = full.getIntersection(padded);
                if (!visible.isEmpty() && visible.getWidth() * visible.getHeight() < w * h * 3 / 4)
                    region = visible;
            }
        }
        juce::Image mask, halo;
        juce::Rectangle<int> work;
        for (;;)
        {
            auto glyphs = alphaGlyphs
                ? juce::Image(juce::Image::SingleChannel, region.getWidth() * 2, region.getHeight() * 2,
                              true, juce::SoftwareImageType{})
                : makeRaster(region.getWidth() * 2, region.getHeight() * 2);
            {
                juce::Graphics raster(glyphs);
                raster.setOrigin(-2 * region.getX(), -2 * region.getY());
                raster.addTransform(juce::AffineTransform::scale(2));
                raster.setColour(juce::Colours::white);
                raster.setFont(font);
                if (fitted.getNumGlyphs()) fitted.draw(raster);
                else raster.drawFittedText(bounded, full, alignment, lines, .8f);
            }
            juce::Image::BitmapData src(glyphs, juce::Image::BitmapData::readOnly);
            int left = src.width, top = src.height, right = 0, bottom = 0;
            const auto findEdges = [&]<typename Glyph>()
            {
                for (int y = 0; y < src.height; ++y)
                {
                    const auto* line = reinterpret_cast<const Glyph*>(src.getLinePointer(y));
                    // Only the outside edges of a row can expand the ink box.
                    // Skip blank margins in blocks, then finish at
                    // the exact source pixel, including any fallback overhang.
                    int first = 0, last = src.width;
                    #if JUCE_INTEL && JUCE_64BIT
                    constexpr int block = 16 / int(sizeof(Glyph));
                    while (first + 4 * block <= last && blankPixels<4>(line + first)) first += 4 * block;
                    while (first + block <= last && blankPixels<1>(line + first)) first += block;
                    #endif
                    while (first < last && !line[first].getAlpha()) ++first;
                    if (first == last) continue;
                    #if JUCE_INTEL && JUCE_64BIT
                    while (last - first >= 4 * block && blankPixels<4>(line + last - 4 * block)) last -= 4 * block;
                    while (last - first >= block && blankPixels<1>(line + last - block)) last -= block;
                    #endif
                    while (!line[last - 1].getAlpha()) --last;
                    left = std::min(left, first); right = std::max(right, last);
                    top = std::min(top, y); bottom = y + 1;
                }
            };
            if (alphaGlyphs) findEdges.template operator()<juce::PixelAlpha>();
            else findEdges.template operator()<juce::PixelARGB>();
            // Revert to the full raster once for an unusual fallback font or
            // overhang. Keep both the glow margin and the original two-pixel grid.
            const int margin = 2 * haloPadding;
            if (region != full && (right <= left || bottom <= top
                || (region.getX() && left < margin) || (region.getY() && top < margin)
                || (region.getRight() < w && right + margin > src.width)
                || (region.getBottom() < h && bottom + margin > src.height)))
            {
                region = full;
                continue;
            }
            if (right > left && bottom > top)
            {
                // Keep transparent pixels for the blur and resampling, and
                // align the crop with the existing two-pixel display grid.
                const int guard = haloRadius + 2;
                const int x0 = std::max(0, left / 2 - guard), y0 = std::max(0, top / 2 - guard);
                const int x1 = std::min(region.getWidth(), (right + 1) / 2 + guard);
                const int y1 = std::min(region.getHeight(), (bottom + 1) / 2 + guard);
                work = {x0 * 2, y0 * 2, (x1 - x0) * 2, (y1 - y0) * 2};
                // The CPU blur reads only coverage. Emit single-channel
                // dots directly, with the same rounded alpha as the ARGB
                // path. Narrow and platform-rendered shadows keep ARGB.
                #if JUCE_INTEL && JUCE_64BIT
                const bool coverageOnly = rasterOnCpu && work.getWidth() >= 18 && work.getHeight() > 2;
                #else
                constexpr bool coverageOnly = false;
                #endif
                mask = coverageOnly ? juce::Image(juce::Image::SingleChannel, work.getWidth(), work.getHeight(),
                                                  true, juce::SoftwareImageType{})
                                    : makeRaster(work.getWidth(), work.getHeight());
                juce::Image::BitmapData dst(mask, juce::Image::BitmapData::writeOnly);
                static const auto cellPixels = []
                {
                    std::array<std::array<juce::PixelARGB, 3>, 16> cells{};
                    for (size_t i = 0; i < cells.size(); ++i)
                    {
                        const auto on = juce::Colours::white.withAlpha(float(i) / 15.f);
                        cells[i] = {on.getPixelARGB(), on.withMultipliedAlpha(.90f).getPixelARGB(),
                                    on.withMultipliedAlpha(.70f).getPixelARGB()};
                    }
                    return cells;
                }();
                const auto alpha = [](const auto& pixel) { return pixel.getAlpha() / 255.f; };
                const auto drawCells = [&]<typename Glyph, typename Pixel>()
                {
                    const auto dot = [](juce::PixelARGB pixel) -> Pixel
                    {
                        if constexpr (std::is_same_v<Pixel, juce::uint8>) return pixel.getAlpha();
                        else return pixel;
                    };
                    for (int y = 0; y < work.getHeight(); y += 2)
                    {
                        const auto* topRow = reinterpret_cast<const Glyph*>(src.getLinePointer(work.getY() + y)) + work.getX();
                        const auto* bottomRow = reinterpret_cast<const Glyph*>(src.getLinePointer(work.getY() + y + 1)) + work.getX();
                        auto* first = reinterpret_cast<Pixel*>(dst.getLinePointer(y));
                        auto* second = reinterpret_cast<Pixel*>(dst.getLinePointer(y + 1));
                        for (int x = 0; x < work.getWidth(); x += 2)
                        {
                            const int sum = topRow[x].getAlpha() + topRow[x + 1].getAlpha()
                                          + bottomRow[x].getAlpha() + bottomRow[x + 1].getAlpha();
                            if (sum < (cjk ? 102 : 347)) continue;
                            size_t intensity = 15;
                            if (cjk)
                            {
                                // Four bytes span exactly fifteen levels of
                                // 68. Only half-step ties (including the .10
                                // threshold) can depend on float addition order.
                                intensity = size_t((sum + 34) / 68);
                                if (sum % 68 == 34)
                                {
                                    const auto value = (alpha(topRow[x]) + alpha(topRow[x + 1])
                                                      + alpha(bottomRow[x]) + alpha(bottomRow[x + 1])) * .25f;
                                    if (value < .10f) continue;
                                    intensity = size_t(std::round(value * 15.f));
                                }
                            }
                            const auto& cell = cellPixels[intensity];
                            first[x] = dot(cell[0]);
                            first[x + 1] = second[x] = dot(cell[1]);
                            second[x + 1] = dot(cell[2]);
                        }
                    }
                };
                const auto emit = [&]<typename Glyph>()
                {
                    if (coverageOnly) drawCells.template operator()<Glyph, juce::uint8>();
                    else drawCells.template operator()<Glyph, juce::PixelARGB>();
                };
                if (alphaGlyphs) emit.template operator()<juce::PixelAlpha>();
                else emit.template operator()<juce::PixelARGB>();
            }
            work.translate(2 * region.getX(), 2 * region.getY());
            break;
        } // Commit native-image pixel writes before DropShadow or drawImage reads.
        if (mask.isValid())
        {
            const auto ink = juce::Colours::white.withAlpha(.18f);
           #if JUCE_INTEL && JUCE_64BIT
            if (mask.isSingleChannel())
            {
                auto alpha = mask.createCopy();
                blurScreenInk(alpha, haloRadius);
                halo = screenHalo(alpha, haloPadding, ink.getAlpha());
            }
            else
           #endif
            {
                halo = makeRaster(mask.getWidth() + 2 * haloPadding, mask.getHeight() + 2 * haloPadding);
                juce::Graphics haze(halo);
                juce::DropShadow(ink, haloRadius, {haloPadding, haloPadding}).drawForImage(haze, mask);
            }
        }
        // With the generic shadow renderer keep the ARGB path through the
        // blur, then compact both finished layers just as on the fast path.
        if (rasterOnCpu && mask.isValid() && halo.isValid() && !mask.isSingleChannel())
        {
            auto dots = mask.convertedToFormat(juce::Image::SingleChannel);
            auto haze = halo.convertedToFormat(juce::Image::SingleChannel);
            if (dots.isValid() && haze.isValid())
            {
                mask = std::move(dots);
                halo = std::move(haze);
            }
        }
        const auto pageBytes = nativeMasks && mask.isValid() && halo.isValid() ? shareInkPage(mask, halo) : 0;
        if (!pageBytes && nativeMasks && mask.isValid() && halo.isValid())
        {
            const juce::NativeImageType native;
            auto dots = native.convert(mask);
            auto haze = native.convert(halo);
            if (dots.isValid() && haze.isValid())
            {
                mask = std::move(dots);
                halo = std::move(haze);
            }
        }
        // Account for padded rows, the native surface and its CPU backup.
        // Retain full cost if an image backend kept the ARGB format.
        const auto storage = [](const juce::Image& layer) -> size_t
        {
            if (!layer.isValid()) return 0;
            const size_t row = size_t(layer.getWidth()) * (layer.isSingleChannel() ? 1u : 4u);
            return ((row + 3) & ~size_t(3)) * size_t(layer.getHeight());
        };
        const size_t bytes = pageBytes ? 2 * pageBytes : (storage(mask) + storage(halo)) * (nativeMasks ? 2u : 1u);
        while (!cache.empty() && (cache.size() >= 256 || cachedBytes + bytes > 64u * 1024u * 1024u))
        {
            cachedBytes -= cache.front().bytes;
            cache.pop_front();
        }
        int naturalSpan = 0;
        // A wider piece of glass doesn't move the dots on a left-aligned,
        // uncompressed line. Other alignments can change the subpixel phase
        // of individual glyphs, even after a whole-dot translation.
        if (rasterOnCpu && lines > 0 && alignment.getOnlyHorizontalFlags() == juce::Justification::left
            && mask.isValid() && work.getRight() < 2 * w && !bounded.containsAnyOf("\r\n\t"))
        {
            // JUCE tries one line first even when wrapping is allowed.
            // Keep the original fit near the boundary, including fallback,
            // overhang and the full optical edge.
            const int span = juce::GlyphArrangement::getStringWidthInt(font, bounded)
                + 2 * (int(rasterHeight) + haloPadding);
            if (w >= span) naturalSpan = std::max(span, work.getRight() / 2 + 1);
        }
        cachedBytes += bytes;
        cache.push_back({bounded, w, h, flags, lines, haloRadius, naturalSpan, cjk, rasterOnCpu, nativeMasks,
                         work.getPosition(), mask, halo, bytes});
        it = std::prev(cache.end());
    }
    if (!it->mask.isValid()) return;
    juce::Graphics::ScopedSaveState save(g); g.reduceClipRegion(box.expanded(1));
    g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
    if (colour.getARGB() == 0xffeee8da) colour = juce::Colour(0xfff0dcae);
    g.setColour(colour);
    const auto rasterBox = juce::Rectangle<float>(float(w) * pitch, float(h) * pitch);
    const auto placed = rasterBox.withPosition(
        alignment.testFlags(juce::Justification::horizontallyCentred) ? float(box.getCentreX()) - rasterBox.getWidth() * .5f : float(box.getX()),
        float(box.getCentreY()) - rasterBox.getHeight() * .5f);
    // Every display glyph emits its own colour, including dim and bypassed ink.
    // The caller's alpha dims both the halo and the crisp foreground together.
    const auto crop = juce::AffineTransform::translation(it->origin.toFloat());
    const juce::RectanglePlacement fit(juce::RectanglePlacement::stretchToFit);
    const juce::Rectangle<float> fullMask(0, 0, float(w * 2), float(h * 2));
    const auto fullHalo = fullMask.expanded(float(haloPadding)).withZeroOrigin();
    const auto haloTarget = placed.expanded(float(haloPadding) * pitch * .5f);
    g.drawImageTransformed(it->halo, crop.followedBy(fit.getTransformToFit(fullHalo, haloTarget)), true);
    g.drawImageTransformed(it->mask, crop.followedBy(fit.getTransformToFit(fullMask, placed)), true);
}
}
