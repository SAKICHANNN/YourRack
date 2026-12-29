#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <cmath>

namespace aura::hifi
{
// Screen graphics share the same weak optical edge as the pixel glyphs.
// Preserve the supplied alpha so stale readings stay dim and unlit cells stay off.
inline void screenPath(juce::Graphics& g, const juce::Path& path, juce::Colour colour, float width)
{
    juce::Graphics::ScopedSaveState save(g);
    g.setColour(colour.withMultipliedAlpha(.04f)); g.strokePath(path, juce::PathStrokeType(width + 3.f));
    g.setColour(colour.withMultipliedAlpha(.10f)); g.strokePath(path, juce::PathStrokeType(width + 1.5f));
    g.setColour(colour); g.strokePath(path, juce::PathStrokeType(width));
}
inline void screenLine(juce::Graphics& g, float x1, float y1, float x2, float y2, juce::Colour colour, float width = 1.f)
{
    juce::Path path; path.startNewSubPath(x1, y1); path.lineTo(x2, y2);
    screenPath(g, path, colour, width);
}
inline void screenBar(juce::Graphics& g, juce::Rectangle<float> box, juce::Colour colour)
{
    if (box.isEmpty()) return;
    juce::Graphics::ScopedSaveState save(g);
    g.setColour(colour.withMultipliedAlpha(.04f)); g.fillRect(box.expanded(1.5f));
    g.setColour(colour.withMultipliedAlpha(.10f)); g.fillRect(box.expanded(.75f));
    g.setColour(colour); g.fillRect(box);
}
// A physical ladder on the meter's own -60..0 dBFS scale, independent of
// the fader's gain marks. The isolated top cell means at/over digital full
// scale; an internal float reading over 1 is not proof of output clipping.
struct MeterLadderCells
{
    int body = 0, lit = 0;
    bool available = false, fullScale = false, over = false;
    bool operator==(const MeterLadderCells&) const = default;
};
inline MeterLadderCells meterLadderCells(juce::Rectangle<int> well, float peak, bool available)
{
    if (well.getWidth() < 2 || well.getHeight() < 9) return {};
    const bool live = available && std::isfinite(peak) && peak >= 0.f;
    const int count = juce::jlimit(1, 64, (well.getHeight() - 4) / 4);
    const float amount = live && peak > 0.f
        ? juce::jlimit(0.f, 1.f, (20.f * std::log10(peak) + 60.f) / 60.f) : 0.f;
    return {count, int(std::ceil(amount * float(count))), live, live && peak >= 1.f, live && peak > 1.f};
}
// The pilot is driven by the current block only. The meter envelope or its
// hold value can still be positive after the source has gone silent.
inline bool subscaleSignal(float rawPeak) noexcept { return rawPeak > 0.f && rawPeak < .001f; }
inline juce::Colour subscaleInk() noexcept { return juce::Colour(0xff67d6e8); }
inline juce::Colour signalLevelColour(float db) noexcept
{
    return juce::Colour(db > 0.f ? 0xffe57464 : db >= -6.f ? 0xffe58d59
                                : db >= -18.f ? 0xffe9b362 : 0xff75c7a2);
}
inline void meterLadder(juce::Graphics& g, juce::Rectangle<int> well, float peak, bool live)
{
    const auto cells = meterLadderCells(well, peak, live);
    if (cells.body == 0) return;
    juce::Graphics::ScopedSaveState save(g);
    g.reduceClipRegion(well);
    const auto ghost = signalLevelColour(-60.f).withAlpha(cells.available ? .09f : .04f);
    const float pitch = float(well.getHeight() - 5) / float(cells.body);
    const auto cell = [&](int y)
    { return juce::Rectangle<float>(float(well.getX()), float(y), float(well.getWidth()), 3.f); };
    const auto bodyCell = [&](int i)
    {
        return cell(juce::roundToInt(float(well.getBottom() - 3) - float(i) * pitch));
    };
    if (cells.fullScale) screenBar(g, cell(well.getY()), signalLevelColour(cells.over ? 1.f : 0.f));
    else { g.setColour(ghost); g.fillRect(cell(well.getY())); }
    for (int i = 0; i < cells.lit; ++i)
    {
        const float db = -60.f + 60.f * float(i + 1) / float(cells.body);
        screenBar(g, bodyCell(i), signalLevelColour(db));
    }
    if (cells.lit == cells.body) return;
    // Dim body cells are disjoint. Paint them together after the lit cells
    // so the overlap with the last lit cell's halo keeps its original order.
    juce::RectangleList<float> dark;
    dark.ensureStorageAllocated(cells.body - cells.lit);
    for (int i = cells.lit; i < cells.body; ++i) dark.addWithoutMerging(bodyCell(i));
    g.setColour(ghost);
    g.fillRectList(dark);
}
// Display pixels are a finite raster, including platform CJK fallback glyphs.
// The text remains on the original accessible control; this only paints its face.
void screenText(juce::Graphics& g, const juce::String& text, juce::Rectangle<int> box,
                float size, juce::Colour colour,
                juce::Justification alignment = juce::Justification::centredLeft, int lines = 1,
                bool rasterOnCpu = true);
}
