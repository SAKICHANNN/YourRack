// src/ui/IntuitiveEditor.cpp
#include "IntuitiveEditor.h"
#include "IntuitiveDirections.h"
#include "ListeningLegend.h"
#include "ListeningControlSearch.h"
#include "ParameterText.h"
#include <algorithm>
#include <cmath>
#include <string_view>

namespace aura
{
namespace
{
juce::String u(const char *value) { return value ? juce::String::fromUTF8(value) : juce::String(); }

juce::String bankName(int bank)
{
    static const char *names[] = {"常用", "音色", "低频", "声场", "质感", "活力"};
    return u(names[juce::jlimit(0, 5, bank)]);
}

juce::Colour directionLight(int sign)
{
    return juce::Colour(sign > 0 ? 0xffffcf8d : sign < 0 ? 0xff98d0d9 : 0xffd9cdb7);
}

using voicing::Direction;
using voicing::directionFor;

bool hasDirectionLabels(juce::Rectangle<int> glass, int count)
{
    // One separator per row plus the inner bezel. Use the same cutoff for
    // the glass and the footer so a resize can never hide both sets of cues.
    return count > 0 && glass.getWidth() >= 348 && glass.getHeight() >= 16 + 121 * count;
}

// Share the exact A/B rectangles between drawing and damage calculation.
// A moving fader only dirties its own readout, even with a very tall drawer.
struct ComparisonLayout
{
    juce::Rectangle<int> name, directions;
    std::array<juce::Rectangle<int>, 2> lines;
    bool tall, large;
    ComparisonLayout(juce::Rectangle<int> row, bool guide)
        : tall(row.getHeight() >= 92), large(guide && row.getWidth() >= 480 && row.getHeight() >= 210)
    {
        if (tall)
        {
            const int height = juce::jmin(large ? 342 : 188, row.getHeight() - 8);
            row = row.withSizeKeepingCentre(row.getWidth() - 12, height);
            name = row.removeFromTop(height / (guide ? 4 : 3));
            if (guide) { directions = row.removeFromTop(height / 5); row.removeFromTop(1); }
        }
        else name = row.removeFromLeft(juce::jlimit(100, 180, row.getWidth() / 3));
        lines[0] = row.removeFromTop(row.getHeight() / 2);
        lines[1] = row;
        for (auto& line : lines)
            line = line.withSizeKeepingCentre(line.getWidth(), juce::jmin(38, line.getHeight()));
    }
};

juce::String noteFor(const juce::String &id)
{
    if (id == "depth") return u("纵向声场 = 前后纵深 / Depth = front-to-back distance");
    if (id == "height") return u("高度为感知反射滤波，不保证物理抬升 / Perceptual reflection filtering, not physical elevation");
    return {};
}

juce::String percentText(double value)
{
    const int tenths = juce::roundToInt(value * 1000.0); // control grid is .001 == 0.1%
    if (tenths == 0) return "0.0%";
    return juce::String(tenths > 0 ? "+" : "-") + juce::String(std::abs(tenths) / 10.0, 1) + "%";
}

// Greedy wrap that works for CJK (breaks anywhere) and Latin (prefers spaces).
// Widths are measured with a plain font and padded because the pixel screen
// font may be wider; overflow is truncated with an ellipsis, never shrunk.
juce::StringArray wrapLines(const juce::String &text, float fontSize, float maxWidth, int maxLines)
{
    const juce::Font font{juce::FontOptions(fontSize)};
    constexpr float safety = 1.25f;
    juce::StringArray lines;
    juce::String line;
    int lastSpace = -1;
    for (int i = 0; i < text.length(); ++i)
    {
        const auto c = text[i];
        if (c == '\n') { lines.add(line); line = {}; lastSpace = -1; continue; }
        const auto test = line + juce::String::charToString(c);
        if (!line.isEmpty() && juce::GlyphArrangement::getStringWidth(font, test) * safety > maxWidth)
        {
            if (c != ' ' && lastSpace > 0)
            {
                lines.add(line.substring(0, lastSpace).trimEnd());
                line = line.substring(lastSpace + 1) + juce::String::charToString(c);
            }
            else
            {
                lines.add(line);
                line = c == ' ' ? juce::String() : juce::String::charToString(c);
            }
            lastSpace = -1;
            continue;
        }
        if (c == ' ') lastSpace = line.length();
        line = test;
    }
    if (line.isNotEmpty()) lines.add(line);
    if (lines.size() > maxLines)
    {
        lines.removeRange(maxLines, lines.size() - maxLines);
        lines.set(maxLines - 1, lines[maxLines - 1].dropLastCharacters(1).trimEnd() + u("…"));
    }
    return lines;
}

void drawScrew(juce::Graphics &g, juce::Point<float> c, float angle)
{
    juce::ColourGradient head(juce::Colour(0xfff1ead8), c.x - 1.5f, c.y - 1.5f, juce::Colour(0xff7d7a72), c.x + 4.f, c.y + 4.f, true);
    g.setGradientFill(head);
    g.fillEllipse(c.x - 4.5f, c.y - 4.5f, 9.f, 9.f);
    g.setColour(juce::Colour(0xff4a4338).withAlpha(.65f));
    g.drawEllipse(c.x - 4.5f, c.y - 4.5f, 9.f, 9.f, .9f);
    juce::Path slot;
    slot.addRectangle(c.x - 3.2f, c.y - .6f, 6.4f, 1.2f);
    g.setColour(juce::Colour(0xff2f2a22).withAlpha(.85f));
    g.fillPath(slot, juce::AffineTransform::rotation(angle, c.x, c.y));
}

void drawPlate(juce::Graphics &g, juce::Rectangle<int> r, int strips)
{
    const auto f = r.toFloat();
    const auto top = hifi::modern() ? juce::Colour(0xffe0e5e8) : juce::Colour(0xffe6dac0);
    const auto lower = hifi::modern() ? juce::Colour(0xffaab5be) : juce::Colour(0xffb9a887);
    g.setGradientFill(juce::ColourGradient(top, f.getX(), f.getY(), lower, f.getX(), f.getBottom(), false));
    g.fillRoundedRectangle(f, 7.f);
    const auto field = f.reduced(3.f);
    hifi::detail::textureFill(g, hifi::modern() ? hifi::detail::beadTile() : hifi::detail::brushTile(), field, .30f);
    hifi::detail::machineFaceLight(g, field, hifi::modern() ? 2 : 1);
    g.setColour(juce::Colour(0xff7a6845).withAlpha(.85f));
    g.drawRoundedRectangle(f.reduced(.6f), 7.f, 1.3f);
    g.setColour(juce::Colours::white.withAlpha(.4f));
    g.drawRoundedRectangle(f.reduced(2.6f), 5.f, 1.f);
    // Engraved cell dividers: dark groove with a light lip.
    for (int c = 1; c < strips; ++c)
    {
        const float x = f.getX() + f.getWidth() * float(c) / float(strips);
        g.setColour(juce::Colour(0xff6d5c3b).withAlpha(.28f));
        g.drawVerticalLine(int(x), f.getY() + 18.f, f.getBottom() - 18.f);
        g.setColour(juce::Colours::white.withAlpha(.42f));
        g.drawVerticalLine(int(x) + 1, f.getY() + 18.f, f.getBottom() - 18.f);
    }
    drawScrew(g, {f.getX() + 11.f, f.getY() + 11.f}, .5f);
    drawScrew(g, {f.getRight() - 11.f, f.getY() + 11.f}, 2.1f);
    drawScrew(g, {f.getX() + 11.f, f.getBottom() - 11.f}, 1.2f);
    drawScrew(g, {f.getRight() - 11.f, f.getBottom() - 11.f}, 2.7f);
}
}

// A bank is one row of interlocking keys. Only its outside corners are
// rounded. A depressed key and a pilot light also distinguish selection
// when the colours of the two metals are hard to tell apart.
void IntuitiveEditor::FaderTheme::drawButtonBackground(juce::Graphics& g, juce::Button& button,
    const juce::Colour& colour, bool over, bool down)
{
    if (!button.isEnabled() && (button.getComponentID() == "voicingNeutral" ||
        button.getComponentID() == "voicingCompareCopy" || button.getComponentID() == "voicingDifferences")) return;
    if (!button.isConnectedOnLeft() && !button.isConnectedOnRight())
        return hifi::LookAndFeel::drawButtonBackground(g, button, colour, over, down);

    const auto r = button.getLocalBounds().toFloat();
    if (r.getWidth() < 8 || r.getHeight() < 8) return;
    const bool chosen = button.getToggleState();
    const bool left = !button.isConnectedOnLeft(), right = !button.isConnectedOnRight();
    const auto cut = [&](juce::Rectangle<float> rect, float corner)
    {
        juce::Path outline;
        outline.addRoundedRectangle(rect.getX(), rect.getY(), rect.getWidth(), rect.getHeight(),
                                    corner, corner, left, right, left, right);
        g.fillPath(outline);
    };
    g.setColour(juce::Colour(0xff161716));
    cut(r, 5.f);
    auto cap = r.reduced(.6f, 1.3f);
    const auto touch = motion.read(button, over, down);
    const float recess = chosen ? 1.4f + .6f * touch.press : 2.f * touch.press;
    cap = cap.withTrimmedBottom(2.f).translated(0, recess);
    const auto top = chosen ? juce::Colour(0xffefcf95) : juce::Colour(0xff44494b);
    const auto bottom = chosen ? juce::Colour(0xffd5ae6f) : juce::Colour(0xff272b2e);
    const auto finish = [&](juce::Colour metal)
    {
        return metal.brighter(.12f * touch.light * (1.f - touch.press)).darker(.16f * touch.press);
    };
    g.setGradientFill(juce::ColourGradient(finish(top), 0, cap.getY(),
                                          finish(bottom), 0, cap.getBottom(), false));
    cut(cap, 4.f);
    g.setColour(juce::Colours::white.withAlpha(.22f - .13f * touch.press));
    g.drawHorizontalLine(int(cap.getY()) + 1, cap.getX() + (left ? 4.f : 1.f),
                                              cap.getRight() - (right ? 4.f : 1.f));
    if (chosen && !button.getComponentID().startsWith("voicingBank"))
    {
        const auto lamp = juce::Rectangle<float>(cap.getCentreX() - 7, cap.getBottom() - 3, 14, 1.7f);
        g.setColour(juce::Colour(0xff734220));
        g.fillRoundedRectangle(lamp.expanded(.75f), 1.5f);
        g.setColour(juce::Colour(0xffffecd0));
        g.fillRoundedRectangle(lamp, 1.f);
    }
    if (button.hasKeyboardFocus(true))
    {
        g.setColour(chosen ? juce::Colour(0xff5b3b1e) : hifi::accent);
        g.drawRoundedRectangle(cap.reduced(2), 2, 1.3f);
    }
}

void IntuitiveEditor::FaderTheme::drawButtonText(juce::Graphics& g, juce::TextButton& button, bool over, bool down)
{
    const bool connected = button.isConnectedOnLeft() || button.isConnectedOnRight();
    const auto id = button.getComponentID();
    const bool action = id == "voicingNeutral" || id == "voicingCompareCopy" || id == "voicingDifferences";
    if (!connected && !action)
        return hifi::LookAndFeel::drawButtonText(g, button, over, down);

    const bool lit = connected && button.getToggleState();
    const int offset = lit ? 0 : juce::roundToInt(2.f * motion.read(button, over, down).press);
    const auto area = button.getLocalBounds().reduced(4, 2).translated(0, offset - 1);
    auto text = button.getButtonText();
    if (id == "voicingDifferences")
        text = button.isEnabled() ? text.fromFirstOccurrenceOf("A/B ", false, false) : u("两组相同");
    g.setFont(juce::Font(juce::FontOptions(connected ? 15.f : 14.f)));
    if (!button.isEnabled() && (hifi::modern() || action))
        return hifi::glowFittedText(g, text, area, hifi::muted, juce::Justification::centred, 1, .82f);
    if (lit || !button.isEnabled())
    {
        g.setColour(juce::Colours::white.withAlpha(.42f));
        g.drawFittedText(text, area.translated(0, 1), juce::Justification::centred, 1);
        g.setColour(juce::Colour(lit ? 0xff32200f : 0xff514a40));
        g.drawFittedText(text, area, juce::Justification::centred, 1);
        return;
    }
    hifi::glowFittedText(g, text, area, hifi::ink, juce::Justification::centred, 1, .82f);
}

void IntuitiveEditor::FaderTheme::drawComboBox(juce::Graphics& g, int w, int h, bool down,
    int x, int y, int width, int height, juce::ComboBox& box)
{
    // An empty counter is a readout, not a list with something to open.
    if (!box.isEnabled()) return hifi::lacquerGlass(g, box.getLocalBounds().toFloat(), 3.f);
    hifi::LookAndFeel::drawComboBox(g, w, h, down, x, y, width, height, box);
}

void IntuitiveEditor::FaderTheme::drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
    float position, float minimumPosition, float maximumPosition, juce::Slider::SliderStyle style, juce::Slider& slider)
{
    if (style != juce::Slider::LinearVertical)
    {
        hifi::LookAndFeel::drawLinearSlider(g, x, y, width, height, position, minimumPosition, maximumPosition, style, slider);
        return;
    }
    const float cx = float(x) + float(width) * .5f;
    drawVerticalFaderTrack(g, {x, y, width, height}, slider);
    const float zero = slider.getPositionOfValue(0.);
    const int tenths = juce::roundToInt(slider.getValue() * 1000.);
    if (tenths != 0)
    {
        // Light only the slot between neutral and the actual cap. The cap
        // hides the end of the light, and the A/B pointer stays on the right.
        const auto slot = juce::Rectangle<float>(cx - 1.5f, juce::jmin(position, zero), 3.f, std::abs(position - zero));
        hifi::screenBar(g, slot, directionLight(tenths).withAlpha(slider.isEnabled() ? .88f : .32f));
    }
    drawVerticalFaderCap(g, cx, position, slider);
    for (const int percent : {100, 50, 0, -50, -100})
    {
        // Public Slider geometry, identical to the thumb's actual range/skew.
        const float yy = slider.getPositionOfValue(double(percent) / 100.0);
        const auto colour = juce::Colour(0xff403b32).withAlpha(slider.isEnabled() ? (std::abs(percent) == 50 ? .60f : .92f) : .45f);
        g.setColour(colour);
        g.setFont(juce::Font(juce::FontOptions(percent == 0 ? 9.f : 8.2f,
            percent == 0 ? juce::Font::bold : juce::Font::plain)));
        g.drawText((percent > 0 ? "+" : "") + juce::String(percent),
            juce::Rectangle<float>(cx - 48, yy - 8, 22, 16), juce::Justification::centredRight, false);
        if (percent == 0)
        {
            g.drawLine(cx - 25, yy, cx - 19, yy, 1.4f);
            g.drawLine(cx + 19, yy, cx + 25, yy, 1.4f);
        }
    }
}

class IntuitiveEditor::Knob final : public juce::Component, private juce::KeyListener
{
public:
    Knob(juce::RangedAudioParameter &parameter, const IntuitiveKernel::Descriptor &d)
        : id(u(d.id)), zh(u(d.zh)), en(u(d.en)), directions(directionFor(d.id))
    {
        setComponentID("voicing-fader:" + id);
        slider.setComponentID(id);
        slider.setTitle(zh + " / " + en);
        const auto hint = directions.hint();
        slider.setDescription(hint);
        slider.setTooltip(zh + " / " + en + "\n" + hint + "\n" + u("别名 / Aliases: ") + u(d.aliases) + "\n" + u(d.operation) + "\n" + noteFor(id) + "\n"
                          + u("上下拖动实时调整，双击归零。点下方数字输入 −100% 到 +100%。A/B 对照时，蓝色标记指向另一组的位置。"));
        slider.setSliderStyle(juce::Slider::LinearVertical);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 82, 26);
        slider.setTextBoxIsEditable(true);
        slider.setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff171914));
        slider.setColour(juce::Slider::textBoxTextColourId, hifi::accent);
        slider.setColour(juce::Slider::textBoxOutlineColourId, juce::Colour(0xff7e775d));
        slider.setWantsKeyboardFocus(true);
        addAndMakeVisible(slider);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        // The attachment installs its own text functions and default; override afterwards.
        configureControlInteraction(slider, 0);
        slider.setMouseCursor(juce::MouseCursor::UpDownResizeCursor);
        slider.textFromValueFunction = [](double v) { return percentText(v); };
        slider.valueFromTextFunction = [this](const juce::String &text)
        {
            const auto parsed = parseControlText(text, "%", -100, 100);
            return parsed ? *parsed / 100.0 : slider.getValue();
        };
        slider.updateText();
        sign = currentSign();
        slider.onValueChange = [this]
        {
            const int next = currentSign();
            if (next != sign)
            {
                sign = next;
                if (isSelected && isVisible() && getHeight() >= 280 && !hasRailLabels()) repaint(legendBounds().expanded(2));
            }
            if (onValueEdited) onValueEdited();
        };
        // JUCE brackets wheel and numeric edits as well as pointer drags.
        // Parameter attachments also set values, but never start a user gesture.
        slider.onDragStart = [this] { matchFaderTravel(slider); touch(); };
        slider.addKeyListener(this);
        addMouseListener(this, true);
    }
    ~Knob() override
    {
        slider.removeKeyListener(this);
        removeMouseListener(this);
    }
    void setOnPanel(bool shown)
    {
        // Keep all slider attachments current. A recall shouldn't announce
        // parameter changes on a different page to a screen reader.
        if (shown) setAccessible(true);
        setVisible(shown);
        if (!shown) { preview(false); setAccessible(false); }
    }
    void setSelected(bool on) { if (isSelected != on) { isSelected = on; repaint(); } }
    void setListeningHint(const ListeningRequest* request)
    {
        if (listeningHint == request) return;
        listeningHint = request;
        // A suggestion is independent of the current sign and the A/B marker.
        // Changing the query must not change the slider, range, or attachment.
        const auto prefix = request ? u("试着") + request->action() + u("，") + u(request->purpose) + u("。") : juce::String();
        slider.setDescription(prefix + directions.hint());
        if (plainTooltip.isEmpty()) plainTooltip = slider.getTooltip();
        slider.setTooltip(prefix.isEmpty() ? plainTooltip : prefix + "\n" + plainTooltip);
    }
    const ListeningRequest* suggestion() const noexcept { return listeningHint; }
    void setReference(int bank, float value)
    {
        if (referenceBank == bank && (bank < 0 || referenceValue == value)) return;
        if (referenceBank >= 0 && isVisible()) repaint(referenceBounds().expanded(2));
        referenceBank = bank;
        referenceValue = value;
        if (referenceBank >= 0 && isVisible()) repaint(referenceBounds().expanded(2));
    }
    void paintOverChildren(juce::Graphics& g) override
    {
        if (referenceBank < 0) return;
        const auto r = referenceBounds();
        if (!g.clipRegionIntersects(r.expanded(1))) return;
        const float x = float(r.getX()), y = float(r.getCentreY());
        const auto ink = juce::Colour(0xff32525a);
        juce::Path mark;
        mark.addTriangle(x, y, x + 6.f, y - 3.8f, x + 6.f, y + 3.8f);
        g.setColour(juce::Colours::white.withAlpha(.48f));
        g.fillPath(mark, juce::AffineTransform::translation(0, 1.f));
        g.setColour(ink);
        g.fillPath(mark);
        g.setFont(juce::Font(juce::FontOptions(10.f, juce::Font::bold)));
        g.drawText(referenceBank ? "B" : "A", r.withTrimmedLeft(7), juce::Justification::centred, false);
    }
    void focusOfChildComponentChanged(FocusChangeType) override
    {
        if (slider.hasKeyboardFocus(true)) touch();
    }
    int tenths() const { return juce::roundToInt(slider.getValue() * 1000.); }
    void moveTo(int position)
    {
        juce::Slider::ScopedDragNotification gesture(slider);
        slider.setValue(position * .001, juce::sendNotificationSync);
    }
    void focusSlider() { slider.grabKeyboardFocus(); }
    bool inUse() const { return slider.isMouseButtonDown() || isControlTextBeingEdited(slider); }
    bool hasRailLabels() const { return FaderTheme::roomForDirections(slider); }
    juce::String valueText() const { return percentText(slider.getValue()); }
    const juce::String &idText() const { return id; }
    const juce::String &zhText() const { return zh; }
    const juce::String &enText() const { return en; }
    std::function<void()> onTouched, onValueEdited;
    std::function<void(bool)> onPreview;
    void mouseDown(const juce::MouseEvent &) override { touch(); }
    void mouseEnter(const juce::MouseEvent&) override { preview(true); }
    void mouseExit(const juce::MouseEvent& event) override
    {
        // Moving from the rail to its value editor stays in the same strip.
        if (!getLocalBounds().toFloat().contains(event.getEventRelativeTo(this).position)) preview(false);
    }
    void resized() override
    {
        // Make room for the second legend with new space as the drawer
        // grows. Switching it on at 280 must not shorten the fader by 20px.
        const int top = juce::jlimit(32, 52, getHeight() - 228);
        // At the 800-pixel drawer width the outside readouts share the
        // same X as the mounting screws. Reserve the full lower metal lip.
        slider.setBounds((getWidth() - 96) / 2, top, 96, juce::jmax(1, getHeight() - top - 18));
        for (auto* child : slider.getChildren())
            if (auto* value = dynamic_cast<juce::Label*>(child))
            {
                value->setMouseCursor(juce::MouseCursor::IBeamCursor);
                value->setTooltip(u("点击输入百分比，按 Enter 确认。"));
            }
    }
    void paint(juce::Graphics &g) override
    {
        if (g.clipRegionIntersects({0, 5, getWidth(), getHeight() >= 280 ? 46 : 27}))
        {
            if (isSelected && getHeight() >= 280 && !hasRailLabels())
            {
                const auto plate = legendBounds();
                const auto cue = sign > 0 ? u("＋ ") + u(directions.up)
                               : sign < 0 ? u("− ") + u(directions.down) : u("0  中性");
                hifi::lacquerGlass(g, plate.toFloat(), 4.f);
                hifi::screenText(g, zh, plate.withHeight(24).reduced(3, 1), 15.f,
                                 juce::Colour(0xffffd79b), juce::Justification::centred);
                hifi::screenText(g, cue, plate.withTrimmedTop(23).reduced(2, 1), 13.f,
                                 directionLight(sign), juce::Justification::centred);
            }
            else hifi::listeningLegend(g, getLocalBounds(), zh, isSelected);
            if (!isSelected && previewDirections && !hasRailLabels())
            {
                g.setColour(juce::Colour(0xff975121));
                g.fillRoundedRectangle(float(getWidth()) * .5f - 17.f, 29.f, 34.f, 2.f, 1.f);
            }
            if ((!isSelected || hasRailLabels()) && getHeight() >= 280)
            {
                const auto enArea = juce::Rectangle<int>(0, 34, getWidth(), 16);
                g.setFont(juce::Font(juce::FontOptions(9.f)));
                g.setColour(juce::Colours::white.withAlpha(.4f));
                g.drawText(en.toUpperCase(), enArea.translated(0, 1), juce::Justification::centred, true);
                g.setColour(juce::Colour(0xff6a5a3d));
                g.drawText(en.toUpperCase(), enArea, juce::Justification::centred, true);
            }
        }
        // In a short drawer there is no space beyond the stops for the
        // rail legends. Etch the suggested motion outside the A/B marker.
        if (isSelected && listeningHint && !hasRailLabels() && getWidth() - slider.getRight() >= 26)
        {
            const bool up = listeningHint->raise;
            const auto x = float(slider.getRight() + 9);
            const auto y = float(slider.getY()) + slider.getPositionOfValue(0);
            const float dy = up ? -1.f : 1.f;
            juce::Path arrow;
            arrow.addArrow({x, y - 8.f * dy, x, y + 10.f * dy}, 2.6f, 11.f, 7.5f);
            g.setColour(juce::Colours::white.withAlpha(.62f));
            g.fillPath(arrow, juce::AffineTransform::translation(0, 1.f));
            g.setColour(juce::Colour(up ? 0xff713e19 : 0xff244b50));
            g.fillPath(arrow);
        }
        if ((isSelected || previewDirections) && FaderTheme::roomForDirections(slider))
        {
            for (const bool up : {true, false})
            {
                const auto area = directionBounds(up);
                if (!g.clipRegionIntersects(area)) continue;
                g.setFont(juce::Font(juce::FontOptions(13.f, juce::Font::bold)));
                const bool pick = listeningHint && listeningHint->raise == up;
                if (pick)
                {
                    const auto slot = area.toFloat().reduced(0, .5f);
                    g.setColour(juce::Colour(0x60ffffff));
                    g.fillRoundedRectangle(slot.translated(0, .5f), 3.f);
                    g.setColour(juce::Colour(up ? 0xff713e19 : 0xff244b50));
                    g.fillRoundedRectangle(slot, 3.f);
                }
                g.setColour(juce::Colour(pick ? 0xfffff2d5 : up ? 0xff734019 : 0xff244b50));
                g.drawText(up ? upLabel : downLabel, area, juce::Justification::centred, false);
            }
        }
        if (isSelected)
        {
            g.setColour(hifi::copper.withAlpha(.75f));
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(4.f), 6.f, 1.6f);
        }
    }

private:
    void touch() { if (!isSelected && onTouched) onTouched(); }
    juce::Rectangle<int> directionBounds(bool up) const
    {
        const auto end = slider.getPositionOfValue(up ? slider.getMaximum() : slider.getMinimum());
        return {slider.getX() + 2, slider.getY() + juce::roundToInt(end) + (up ? -32 : 14), slider.getWidth() - 4, 18};
    }
    void preview(bool show)
    {
        if (previewDirections == show) return;
        previewDirections = show;
        if (onPreview) onPreview(show);
        if (isSelected) return;
        if (hasRailLabels())
        {
            repaint(directionBounds(true));
            repaint(directionBounds(false));
        }
        else repaint(getWidth() / 2 - 19, 28, 38, 4);
    }
    bool keyPressed(const juce::KeyPress& key, juce::Component* source) override
    {
        // Scrolling a different strip leaves keyboard focus where it was.
        if (source == &slider && !key.getModifiers().isAnyModifierKeyDown()
            && (key == juce::KeyPress::upKey || key == juce::KeyPress::downKey
             || key == juce::KeyPress::leftKey || key == juce::KeyPress::rightKey))
            touch();
        return false; // let the slider handle the key normally
    }
    int currentSign() const
    {
        const int value = tenths();
        return (value > 0) - (value < 0);
    }
    juce::Rectangle<int> legendBounds() const
    {
        const int width = juce::jlimit(1, 112, getWidth() - 32);
        return {(getWidth() - width) / 2, 6, width, 44};
    }
    juce::Rectangle<int> referenceBounds() const
    {
        const int y = slider.getY() + juce::roundToInt(slider.getPositionOfValue(referenceValue));
        return {slider.getBounds().getCentreX() + 25, y - 7, 17, 14};
    }
    int referenceBank = -1;
    float referenceValue = 0;
    juce::String id, zh, en;
    const Direction& directions;
    const ListeningRequest* listeningHint = nullptr;
    juce::String plainTooltip;
    const juce::String upLabel = u("↑  ") + u(directions.up);
    const juce::String downLabel = u("↓  ") + u(directions.down);
    int sign = 0;
    bool isSelected = false, previewDirections = false;
    juce::Slider slider;                                           // declared before the attachment so
    std::unique_ptr<juce::SliderParameterAttachment> attachment;   // the attachment dies first
};

IntuitiveEditor::IntuitiveEditor(IntuitiveProcessor &owner) : AudioProcessorEditor(owner), effect(owner)
{
    // The plate, glass and chassis cover the entire editor. A transparent
    // Windows peer would repaint the other seven strips on every drag.
    setOpaque(true);
    setLookAndFeel(&theme);
    const auto &d = IntuitiveKernel::descriptors();
    std::array<int, bankCount> used{};
    for (std::size_t i = 0; i < controlCount; ++i)
    {
        const int bank = d[i].bank >= 0 && d[i].bank < bankCount ? d[i].bank : int(i / 8);
        bankOf[i] = bank;
        slotOf[i] = used[std::size_t(bank)]++;
        const auto id = u(d[i].id);
        for (auto *p : owner.getParameters())
            if (auto *ranged = dynamic_cast<juce::RangedAudioParameter *>(p); ranged && ranged->getParameterID() == id)
            { parameters[i] = ranged; break; }
        jassert(parameters[i] != nullptr);
        if (!parameters[i]) continue;
        knobs[i] = std::make_unique<Knob>(*parameters[i], d[i]);
        knobs[i]->onTouched = [this, i] { selectControl(i); };
        knobs[i]->onPreview = [this, i](bool over)
        {
            if (!over && previewControl != i) return;
            previewControl = over ? i : controlCount;
            if (selected != i && (!comparing || !knobs[i]->hasRailLabels())) repaint(footerBounds());
        };
        knobs[i]->onValueEdited = [this]
        {
            // A panel recall notifies all 48 parameters synchronously. The
            // attachments still update every fader; compare only the final pair.
            if (recallingTargets) return;
            neutralRecallAvailable = false;
            copyUndo.reset();
            refreshComparison();
            refreshNeutralAction();
        };
        addChildComponent(*knobs[i]);
    }
    for (int b = 0; b < bankCount; ++b)
    {
        auto &button = bankButtons[std::size_t(b)];
        button.setComponentID("voicingBank" + juce::String(b));
        button.setButtonText(bankName(b));
        button.setTitle(u("参数页 ") + juce::String(b + 1) + u(" · ") + bankName(b));
        button.setTooltip(u("第 ") + juce::String(b + 1) + u(" 组 · ") + bankName(b) + u(" · 8 个推子"));
        button.setWantsKeyboardFocus(true);
        button.setRadioGroupId(7311);
        button.setClickingTogglesState(true);
        button.onClick = [this, b] { showBank(b); };
        addAndMakeVisible(button);
    }
    browse.setComponentID("voicingBrowse");
    browse.setWantsKeyboardFocus(true);
    browse.setColour(juce::TextButton::textColourOffId, juce::Colour(0xffffd398));
    browse.onClick = [this]
    {
        if (!browse.isVisible() || searchEditor.getText().trim().isNotEmpty()) return;
        if (browsing) { backFromSearch(); return; }
        searchEditor.setText({}, false);
        updateResults(Review::none, {}, true);
        if (isShowing()) topicButtons.front().grabKeyboardFocus();
    };
    addChildComponent(browse);
    static constexpr const char* names[]{"人声", "低音", "高音", "声场", "音色", "鼓点", "乐器", "超低频"};
    for (std::size_t i = 0; i < topicButtons.size(); ++i)
    {
        auto& button = topicButtons[i];
        button.setComponentID("voicingTopic" + juce::String(int(i)));
        button.setButtonText(u(names[i]));
        button.setTitle(u("选择听感 · ") + button.getButtonText());
        button.setWantsKeyboardFocus(true);
        button.onClick = [this, i]
        {
            if (!topicButtons[i].isVisible() || searchEditor.getText().isNotEmpty()) return;
            searchEditor.setText(topicButtons[i].getButtonText(), false);
            updateResults(Review::none, {}, true);
            if (isShowing()) questionButtons.front().grabKeyboardFocus();
        };
        addChildComponent(button);
    }
    for (std::size_t i = 0; i < questionButtons.size(); ++i)
    {
        auto& button = questionButtons[i];
        button.setComponentID("voicingQuestion" + juce::String(int(i)));
        button.getProperties().set("auraButtonRole", "workspace");
        button.setWantsKeyboardFocus(true);
        button.setTooltip(u("只显示对应推子和建议方向，不会改动声音。Esc 返回上一步。"));
        addChildComponent(button);
    }
    const auto connectKeys = [](auto& keys)
    {
        for (std::size_t i = 0; i < keys.size(); ++i)
            keys[i].setConnectedEdges((i ? juce::Button::ConnectedOnLeft : 0)
                | (i + 1 < keys.size() ? juce::Button::ConnectedOnRight : 0));
    };
    connectKeys(bankButtons);
    connectKeys(topicButtons);
    connectKeys(questionButtons);
    compareA.setConnectedEdges(juce::Button::ConnectedOnRight);
    compareB.setConnectedEdges(juce::Button::ConnectedOnLeft);
    neutral.setComponentID("voicingNeutral");
    neutral.setButtonText(u("全部归零 / NEUTRAL"));
    neutral.setTitle(u("全部归零"));
    neutral.setTooltip(u("仅将这 48 个推子逐个恢复为 0；不改变其他处理器、设备或总音量。"));
    neutral.onClick = [this] { resetAllToNeutral(); };
    addAndMakeVisible(neutral);

    comparisonTools.setComponentID("voicingComparisonTools");
    comparisonTools.setButtonText(u("A/B 对照"));
    comparisonTools.setWantsKeyboardFocus(true);
    comparisonTools.setTooltip(u("展开两套调音，比较差异或复制到另一组。展开和收起都保留当前声音。"));
    comparisonTools.onClick = [this] { showComparison(!comparing); };
    addAndMakeVisible(comparisonTools);
    compareA.setComponentID("voicingCompareA"); compareB.setComponentID("voicingCompareB");
    differences.setComponentID("voicingDifferences");
    differences.setTooltip(u("并排查看 A 和 B 数值不同的推子，包括当前为 0 的推子。切换或调到相同值时保持位置，返回后重新统计。"));
    differences.onClick = [this]
    {
        if (differences.getToggleState()) clearSearch();
        else updateResults(Review::differences);
    };
    addChildComponent(differences);
    copyComparison.setComponentID("voicingCompareCopy");
    compareA.setTitle(u("调音 A")); compareB.setTitle(u("调音 B"));
    for (auto* button : {&compareA, &compareB})
    {
        button->setColour(juce::TextButton::buttonOnColourId, juce::Colour(0xfff4cb84));
        button->setColour(juce::TextButton::textColourOnId, juce::Colour(0xff342211));
        button->setColour(juce::TextButton::textColourOffId, juce::Colour(0xffbad5dc));
    }
    const auto comparisonTip = u("两套完整调音，涵盖全部48个推子，不只当前页。切换前记住当前设定；收起面板和保存机架均保留两套及当前A/B。旧预设载入为两套相同的A起点；沿用参数平滑，不自动匹配响度或限制峰值。");
    for (juce::TextButton* button : std::array<juce::TextButton*, 3>{&compareA, &compareB, &copyComparison})
    { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
    compareA.setTooltip(comparisonTip); compareB.setTooltip(comparisonTip);
    const auto selectVoicing = [this](int bank)
    {
        if (effect.voicingComparisonSelection() != bank)
        {
            const juce::ScopedValueSetter<bool> recall(recallingTargets, true);
            if (effect.selectVoicingComparison(bank))
            {
                neutralRecallAvailable = false;
                copyUndo.reset();
            }
        }
        refreshComparison(); refreshNeutralAction(); refreshAdjustedBanks();
    };
    compareA.onClick = [selectVoicing] { selectVoicing(0); };
    compareB.onClick = [selectVoicing] { selectVoicing(1); };
    copyComparison.onClick = [this]
    {
        if (copyUndo) { effect.undoVoicingCopy(*copyUndo); copyUndo.reset(); }
        else
        {
            copyUndo = effect.copyVoicingComparison();
            if (copyUndo) neutralRecallAvailable = false;
        }
        refreshComparison(); refreshNeutralAction();
    };
    compareA.setVisible(false);
    compareB.setVisible(false);
    refreshComparison();

    searchEditor.setComponentID("voicingSearch");
    searchEditor.setTitle(u("搜索听感或问题"));
    searchEditor.setTooltip(u("输入「人声」或「低音」再选听感，也可直接搜「低音轰头」。多个听感词用空格分开。回车聚焦第一项，Esc 退一步。"));
    searchEditor.setFont(juce::Font(juce::FontOptions(15.f)));
    // Keep the hint visible while the field is focused. The glass and
    // magnifier sit behind the editor so the entire face remains clickable.
    searchEditor.setBorder(juce::BorderSize<int>(1, 25, 1, 1));
    searchEditor.setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
    searchEditor.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
    searchEditor.setColour(juce::TextEditor::focusedOutlineColourId, hifi::copper.withAlpha(.72f));
    searchEditor.setColour(juce::TextEditor::textColourId, hifi::ink);
    searchEditor.setSelectAllWhenFocused(true);
    searchEditor.onTextChange = [this]
    {
        const auto text = searchEditor.getText();
        if (reviewing && text.isEmpty()) return;
        // A queued notification for unchanged text must not discard the return path.
        if ((browsing || chosenQuestion.isNotEmpty()) && text == (chosenQuestion.isEmpty() ? topicText : chosenQuestion)) return;
        updateResults();
    };
    searchEditor.onReturnKey = [this]
    {
        if (browsing && searchEditor.getText().isEmpty())
        {
            if (isShowing()) topicButtons.front().grabKeyboardFocus();
            return;
        }
        if (topicText.isNotEmpty() && searchEditor.getText() == topicText)
        {
            if (isShowing()) questionButtons.front().grabKeyboardFocus();
            return;
        }
        const auto matches = reviewing ? matchesOnRack : searchMatches(searchEditor.getText());
        if (matches.empty()) { updateResults(); return; }
        results.setSelectedId(int(matches.front()) + 1, juce::dontSendNotification);
        locate(matches.front());
    };
    searchEditor.onEscapeKey = [this] { backFromSearch(); };
    addAndMakeVisible(searchEditor);
    const auto contact = [this](ReversibleButton& key, const char* id, int sign, const char* hint)
    {
        key.setComponentID(id);
        key.setTooltip(u(hint));
        key.setWantsKeyboardFocus(true);
        key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        key.onClick = [this, sign] { stepBy(sign); };
        addChildComponent(key);
    };
    contact(less, "voicingStepDown", -1, "向下微调当前推子。可还原到按键前的位置。");
    contact(more, "voicingStepUp", 1, "向上微调当前推子。可还原到按键前的位置。");
    contact(restoreStep, "voicingStepRestore", 0, "还原这次连续微调前的位置，保留其他推子的设置。");
    clearQuery.setComponentID("voicingClearSearch");
    clearQuery.onClick = [this] { if (clearQuery.isVisible()) backFromSearch(); };
    addChildComponent(clearQuery);

    results.setComponentID("voicingResults");
    results.setTitle(u("搜索结果"));
    results.onChange = [this]
    {
        const int id = results.getSelectedId();
        if (id <= 0 || !results.isVisible()) return;
        if (!filtered && searchEditor.getText().trim().isEmpty())
            results.setSelectedId(0, juce::dontSendNotification);
        locate(std::size_t(id - 1));
    };
    addAndMakeVisible(results);
    review.setComponentID("voicingReview");
    review.setWantsKeyboardFocus(true);
    review.onClick = [this]
    {
        if (!review.isVisible()) return;
        if (reviewing) clearSearch();
        else if (searchEditor.getText().isEmpty()) updateResults(Review::adjusted);
    };
    addChildComponent(review);
    stateLabel.setComponentID("voicingState"); stateLabel.setInterceptsMouseClicks(false, false);
    stateLabel.getProperties().set("auraPixelDisplay", true);
    stateLabel.setFont(juce::Font(juce::FontOptions(11.f))); stateLabel.setBorderSize({0, 0, 0, 0});
    addAndMakeVisible(stateLabel);

    updateResults();
    setSize(960, 672);
    setResizable(true, false); setResizeLimits(800, 350, 2400, 1600);
    showBank(0);
    selectControl(0);
    timerCallback();
    startTimerHz(12);
}

IntuitiveEditor::~IntuitiveEditor()
{
    stopTimer();
    for (auto &knob : knobs) knob.reset(); // attachments go before the LookAndFeel
    setLookAndFeel(nullptr);
}

void IntuitiveEditor::showBank(int bank)
{
    if (filtered || browsing) clearSearch();
    currentBank = juce::jlimit(0, bankCount - 1, bank);
    refreshBank();
}

void IntuitiveEditor::refreshBank()
{
    for (std::size_t i = 0; i < controlCount; ++i)
        if (knobs[i]) knobs[i]->setOnPanel(bankOf[i] == currentBank && slotOf[i] < 8);
    for (int b = 0; b < bankCount; ++b)
        bankButtons[std::size_t(b)].setToggleState(b == currentBank, juce::dontSendNotification);
    if (selected >= controlCount || bankOf[selected] != currentBank)
        for (std::size_t i = 0; i < controlCount; ++i)
            if (bankOf[i] == currentBank && knobs[i]) { selectControl(i); break; }
    resized();
    repaint(faderBounds().expanded(0, 8));
    repaint(footerBounds());
}

void IntuitiveEditor::selectControl(std::size_t index)
{
    if (index > controlCount || (index < controlCount && !knobs[index])) return;
    selected = index;
    previewControl = controlCount;
    if (filtered && results.getSelectedId() && index < controlCount)
        results.setSelectedId(int(index) + 1, juce::dontSendNotification);
    for (std::size_t i = 0; i < controlCount; ++i)
        if (knobs[i]) knobs[i]->setSelected(i == selected);
    repaint(footerBounds());
}

void IntuitiveEditor::locate(std::size_t index, bool takeFocus)
{
    if (index >= controlCount || !knobs[index]) return;
    if (filtered)
    {
        const auto pos = std::find(matchesOnRack.begin(), matchesOnRack.end(), index);
        if (pos == matchesOnRack.end()) return;
        const auto offset = std::size_t(pos - matchesOnRack.begin()) / 8 * 8;
        if (offset != firstMatch) { firstMatch = offset; arrangeResults(index); }
        else selectControl(index);
    }
    else { showBank(bankOf[index]); selectControl(index); }
    if (takeFocus && isShowing()) knobs[index]->focusSlider();
}

juce::Component* IntuitiveEditor::revealControl(const juce::String& id, const juce::String& query, bool takeFocus)
{
    if (id.isEmpty())
    {
        // Preserve an ambiguous listening request in the existing results
        // selector. Do not pick a bank for the listener or carry machine names.
        if (query.isEmpty() || searchMatches(query).size() < 2) return nullptr;
        searchEditor.setText(query, false);
        updateResults();
        if (takeFocus && isShowing()) results.grabKeyboardFocus();
        return &results;
    }
    const auto& descriptors = IntuitiveKernel::descriptors();
    for (std::size_t i = 0; i < descriptors.size(); ++i)
        if (id == descriptors[i].id && knobs[i])
        {
            if (const auto* request = listeningRequest(query); request && id == request->control)
            {
                searchEditor.setText(query.trim(), false);
                updateResults();
            }
            else if (filtered && (topicText.isNotEmpty() || knobs[i]->suggestion()
                || std::find(matchesOnRack.begin(), matchesOnRack.end(), i) == matchesOnRack.end()))
                clearSearch();
            locate(i, takeFocus);
            return knobs[i].get();
        }
    return nullptr;
}

std::vector<std::size_t> IntuitiveEditor::searchMatches(const juce::String &query) const
{
    std::vector<std::size_t> found;
    const auto* topic = listeningTopic(query);
    const auto needle = topic ? listeningPhrase(query) : query.trim().toLowerCase();
    if (needle.isEmpty()) return found;
    if (const auto* request = listeningRequest(needle))
    {
        const auto& controls = IntuitiveKernel::descriptors();
        for (std::size_t i=0; i<controls.size(); ++i)
            if (std::string_view(controls[i].id) == request->control) return {i};
    }
    if (needle == u("已调") || needle == "changed")
    {
        const auto values = effect.settings();
        for (std::size_t i = 0; i < controlCount; ++i)
            if (values[i] != 0.0f) found.push_back(i);
        return found;
    }
    auto words = juce::StringArray::fromTokens(needle, u(" \t\r\n　 "), {});
    words.removeEmptyStrings();
    if (words.isEmpty()) return found;
    const auto phrase = words.joinIntoString(" ");
    std::vector<std::size_t> partial, alternatives;
    std::vector<bool> seen(std::size_t(words.size()));
    const auto &d = IntuitiveKernel::descriptors();
    for (std::size_t i = 0; i < controlCount; ++i)
    {
        const auto zh = u(d[i].zh), en = u(d[i].en), id = u(d[i].id);
        if (zh == phrase || en.equalsIgnoreCase(phrase) || id.equalsIgnoreCase(phrase))
            found.push_back(i);
        else
        {
            const auto terms = zh + " " + en + " " + id + " " + u(d[i].aliases);
            int hits = 0;
            for (int word = 0; word < words.size(); ++word)
                if (terms.containsIgnoreCase(words[word])) { seen[std::size_t(word)] = true; ++hits; }
            if (hits == words.size()) partial.push_back(i);
            else if (hits) alternatives.push_back(i);
        }
    }
    found.insert(found.end(), partial.begin(), partial.end());
    // Prefer a single shared descriptor ("Bass Weight"). If each word
    // names a control but no fader matches them all, offer their union.
    if (found.empty() && std::all_of(seen.begin(), seen.end(), [](bool hit) { return hit; }))
        found = std::move(alternatives);
    // Keep all literal alternatives (e.g. bass). For a noun with no aliases
    // show the distinct real faders behind the questions, without a direction.
    if (found.empty() && topic)
    {
        const auto related = matchListeningTopic(*topic, "intuitive-voicing", false);
        for (const auto& option : related.controls.options)
            for (std::size_t i = 0; i < d.size(); ++i)
                if (option.id == d[i].id) { found.push_back(i); break; }
    }
    return found;
}

void IntuitiveEditor::chooseQuestion(std::size_t i)
{
    // TextEditor notifications may still be queued when a key is clicked.
    if (!questionButtons[i].isVisible() || searchEditor.getText() != (chosenQuestion.isEmpty() ? topicText : chosenQuestion))
        return;
    const auto phrase = questionButtons[i].getButtonText();
    if (phrase == chosenQuestion || !listeningRequest(phrase)) return;
    searchEditor.setText(phrase, false);
    updateResults(Review::none, topicText, browsing);
}

void IntuitiveEditor::backFromSearch()
{
    juce::Component* focus = &searchEditor;
    if (chosenQuestion.isNotEmpty() && searchEditor.getText() == chosenQuestion)
    {
        if (browsing)
            for (auto& button : questionButtons)
                if (button.getToggleState()) focus = &button;
        searchEditor.setText(topicText, false);
        updateResults(Review::none, {}, browsing);
    }
    else if (browsing && topicText.isNotEmpty() && searchEditor.getText() == topicText)
    {
        for (auto& button : topicButtons)
            if (button.getButtonText() == topicText) focus = &button;
        searchEditor.setText({}, false);
        updateResults(Review::none, {}, true);
    }
    else
    {
        if (browsing) focus = &browse;
        clearSearch();
    }
    if (focus->isShowing() && !focus->hasKeyboardFocus(false)) focus->grabKeyboardFocus();
}

void IntuitiveEditor::updateQuestions(const juce::String& text, const juce::String& fromTopic)
{
    // Only a question key carries an origin. Direct typing, rack navigation
    // and comparison views all start a fresh search, even for the same phrase.
    const bool refined = fromTopic.isNotEmpty();
    const auto& origin = refined ? fromTopic : text;
    const auto* topic = listeningTopic(origin);
    const bool newTopic = topic && origin != topicText;
    topicText = topic ? origin : juce::String();
    chosenQuestion = refined ? text : juce::String();
    const bool menu = browsing && text.isEmpty();
    for (auto& button : bankButtons) button.setVisible(!topic && !menu);
    for (auto& button : topicButtons) button.setVisible(menu);
    browse.setButtonText(u(menu ? "返回" : "按听感找"));
    browse.setTitle(u(menu ? "返回推子页" : "按听感找推子"));
    for (std::size_t i = 0; i < questionButtons.size(); ++i)
    {
        auto& button = questionButtons[i];
        button.setVisible(topic != nullptr);
        if (!topic) { button.setToggleState(false, juce::dontSendNotification); continue; }
        const auto phrase = u(topic->questions[i]);
        if (newTopic)
        {
            button.setButtonText(phrase);
            button.setTitle(u("选择听感 · ") + phrase);
            button.onClick = [this, i, origin] { if (origin == topicText) chooseQuestion(i); };
        }
        button.setToggleState(phrase == chosenQuestion, juce::dontSendNotification);
    }
    clearQuery.setButtonText(u(refined || browsing ? "返回" : "清空"));
    clearQuery.setTitle(refined ? u("返回「") + topicText + u("」") : u(browsing ? "返回全部听感" : "清空搜索并返回原页"));
    clearQuery.setTooltip(refined || browsing ? u("返回上一步，重新选择听感") : u("返回搜索前的推子页，保留当前调音"));
}

void IntuitiveEditor::updateResults(Review mode, juce::String fromTopic, bool viaTopics)
{
    const bool compare = mode == Review::differences;
    std::vector<std::size_t> matches;
    if (compare)
    {
        const auto pair = effect.voicingComparisonTargets();
        for (std::size_t i = 0; i < controlCount; ++i)
            if (pair[0][i] != pair[1][i]) matches.push_back(i);
        if (matches.empty()) return;
        searchEditor.setText({}, false);
    }
    const auto text = searchEditor.getText();
    if (stepQuery != text) { stepQuery = text; stepRecall.reset(); }
    const auto query = text.trim();
    browsing = viaTopics;
    updateQuestions(text, fromTopic);
    if (!compare) matches = searchMatches(query.isEmpty() ? u("已调") : query);
    reviewing = mode != Review::none && query.isEmpty() && !matches.empty();
    differences.setToggleState(compare, juce::dontSendNotification);
    differences.setEnabled(compare || differenceCount > 0);
    const bool changedOnly = query.isEmpty() && !reviewing;
    const auto &d = IntuitiveKernel::descriptors();
    const auto* suggestion = matches.size() == 1 ? listeningRequest(query) : nullptr;
    if (suggestion && std::string_view(d[matches.front()].id) != suggestion->control) suggestion = nullptr;
    for (std::size_t i = 0; i < controlCount; ++i)
        if (knobs[i]) knobs[i]->setListeningHint(suggestion && matches.front() == i ? suggestion : nullptr);
    results.clear(juce::dontSendNotification);
    for (const auto i : matches)
        results.addItem(u(d[i].zh) + " / " + u(d[i].en) + u("   ·   ") + bankName(bankOf[i]), int(i) + 1);
    if (!reviewing) results.setTitle(u(changedOnly ? "已调推子" : "搜索结果"));
    results.setTooltip(u(reviewing ? "选择这组推子中的一支，跳到它的位置。"
        : changedOnly ? "查看当前 A/B 调音中所有非零推子，选择后跳到该推子。"
        : "选择一个搜索结果，跳到对应推子。"));
    if (!reviewing)
    {
        const auto count = juce::String(int(matches.size()));
        if (changedOnly) results.setTextWhenNothingSelected(u("已调推子 · ") + count);
        else if (suggestion)
            results.setTextWhenNothingSelected(u("试着") + suggestion->action() + u("「") + u(d[matches.front()].zh) + u("」"));
        else
            results.setTextWhenNothingSelected(matches.empty() ? u("无匹配 / NO MATCH") : count + u(" 个匹配 / MATCHES"));
    }
    results.setEnabled(!matches.empty());
    results.setSelectedId(0, juce::dontSendNotification);
    const bool changedLayout = refreshNavigation();
    // The menu tracks nonzero values. The review holds only their identities
    // until exit, so crossing zero cannot move a slider under the pointer.
    const bool next = !changedOnly && query != u("已调") && !query.equalsIgnoreCase("changed");
    if (next)
    {
        if (!filtered) savedSelection = selected;
        filtered = true;
        firstMatch = 0;
        matchesOnRack = matches;
        arrangeResults(matches.size() == 1 ? matches.front() : controlCount);
    }
    else if (filtered)
    {
        filtered = false;
        matchesOnRack.clear();
        firstMatch = 0;
        selectControl(savedSelection);
        refreshBank();
    }
    else if (changedLayout) resized();
}

bool IntuitiveEditor::refreshNavigation()
{
    const bool showClear = searchEditor.getText().trim().isNotEmpty();
    const bool showBrowse = !showClear && !reviewing;
    const auto count = results.getNumItems();
    // For one answer the entire strip is already in front of the listener.
    const bool showResults = comparing ? (!browsing || showClear)
                                       : (showClear || reviewing) && count > 1;
    const bool showReview = !showClear && !browsing && count > 0;
    if (reviewing)
    {
        const auto title = differences.getToggleState() ? u("差异快照") : !comparing ? u("已调推子")
            : u(count == 1 ? "A/B 对照" : "并排推子");
        results.setTitle(title);
        results.setTextWhenNothingSelected(count == 1 ? title : title + u(" · ") + juce::String(count));
    }
    const bool changed = showClear != clearQuery.isVisible() || showReview != review.isVisible()
        || showBrowse != browse.isVisible() || showResults != results.isVisible();
    browse.setVisible(showBrowse);
    results.setVisible(showResults);
    clearQuery.setVisible(showClear);
    review.setVisible(showReview);
    review.setButtonText(reviewing ? u("返回") : !comparing ? u("已调 · ") + juce::String(count)
        : u(count == 1 ? "对照" : "并排"));
    review.setTitle(reviewing ? u("返回原推子页") : !comparing ? u("查看已调推子") :
        u(count == 1 ? "对照已调推子的 A/B 数值" : "并排调节已调推子"));
    review.setTooltip(u(reviewing ? "回到原页，保留所有调整。"
        : comparing && count == 1 ? "同时查看这支推子的 A、B 两个数值。"
        : "只显示调过的推子。推回零点时，推子位置保持不变。"));
    refreshNeutralAction();
    return changed;
}

void IntuitiveEditor::showComparison(bool show)
{
    if (comparing == show || results.isPopupActive()
        || std::any_of(knobs.begin(), knobs.end(), [](const auto& knob) { return knob && knob->inUse(); })) return;
    const bool focusWasHere = hasKeyboardFocus(true);
    comparing = show;
    comparisonTools.setToggleState(comparing, juce::dontSendNotification);
    comparisonTools.setButtonText(u(comparing ? "收起对照" : "A/B 对照"));
    for (auto* button : {&compareA, &compareB, &differences}) button->setVisible(comparing);
    // A differences snapshot only belongs to the comparison. Ordinary
    // searches and adjusted strips keep their exact projection, even at zero.
    if (!comparing && differences.getToggleState()) clearSearch();
    refreshBankCaptions();
    targetBank = -1; // also refresh hidden reference markers on pages not in view
    refreshComparison();
    refreshNavigation();
    resized();
    repaint(headerBounds().expanded(3));
    repaint(faderBounds());
    repaint(footerBounds());
    if (focusWasHere && isShowing() && !hasKeyboardFocus(true)) comparisonTools.grabKeyboardFocus();
}

void IntuitiveEditor::clearSearch()
{
    if (!filtered && !browsing && searchEditor.getText().isEmpty()) return;
    searchEditor.setText({}, false);
    updateResults();
}

bool IntuitiveEditor::keyPressed(const juce::KeyPress& key)
{
    if (key == juce::KeyPress::leftKey || key == juce::KeyPress::rightKey)
    {
        const auto moveFocus = [&](auto& buttons)
        {
            for (std::size_t i = 0; i < buttons.size(); ++i)
                if (buttons[i].hasKeyboardFocus(false))
                {
                    const auto step = key == juce::KeyPress::leftKey ? buttons.size() - 1 : 1;
                    buttons[(i + step) % buttons.size()].grabKeyboardFocus();
                    return true;
                }
            return false;
        };
        if (moveFocus(topicButtons) || moveFocus(questionButtons)) return true;
        for (int i = 0; i < bankCount; ++i)
            if (bankButtons[std::size_t(i)].hasKeyboardFocus(false))
            {
                const int step = key == juce::KeyPress::leftKey ? bankCount - 1 : 1;
                const int next = (i + step) % bankCount;
                showBank(next);
                bankButtons[std::size_t(next)].grabKeyboardFocus();
                return true;
            }
    }
    // A nested numeric editor consumes its own Escape before bubbling here.
    if (key == juce::KeyPress::escapeKey && (browsing || reviewing || searchEditor.getText().isNotEmpty()))
    {
        backFromSearch();
        return true;
    }
    if (key == juce::KeyPress::escapeKey && comparing)
    {
        showComparison(false);
        return true;
    }
    return AudioProcessorEditor::keyPressed(key);
}

void IntuitiveEditor::arrangeResults(std::size_t focus)
{
    // Only the projection changes. The actual sliders, parameter attachments
    // and A/B memories stay in place, including for controls on other pages.
    stripCount = juce::jmin(8, int(matchesOnRack.size() - firstMatch));
    std::array<bool, controlCount> shown{};
    for (int n = 0; n < stripCount; ++n) shown[matchesOnRack[firstMatch + std::size_t(n)]] = true;
    for (std::size_t i = 0; i < controlCount; ++i)
        if (knobs[i]) knobs[i]->setOnPanel(shown[i]);
    for (auto& button : bankButtons) button.setToggleState(false, juce::dontSendNotification);
    selectControl(focus);
    resized();
    refreshTargets();
    repaint(faderBounds().expanded(0, 8));
}

void IntuitiveEditor::refreshComparison()
{
    const int selectedVoicing = effect.voicingComparisonSelection();
    if (filtered && selected == controlCount && compareB.getToggleState() != (selectedVoicing == 1))
        repaint(footerBounds());
    refreshTargets();
    compareA.setToggleState(selectedVoicing == 0, juce::dontSendNotification);
    compareB.setToggleState(selectedVoicing == 1, juce::dontSendNotification);
    const bool fault = effect.processingFailed();
    const bool prepared = effect.isPrepared();
    const auto status = fault ? u("处理故障") : comparing
        ? (prepared ? u("正在调 ") : u("未开始处理 · 调 ")) + (selectedVoicing == 1 ? "B" : "A")
        : u(prepared ? "正在调音" : "未开始处理") + (selectedVoicing == 1 ? u(" · B 组") : juce::String());
    if (stateLabel.getText() != status)
    {
        stateLabel.setText(status, juce::dontSendNotification);
        stateLabel.setColour(juce::Label::textColourId, fault ? hifi::copper : directionLight(1));
        stateLabel.setTooltip(fault ? u("处理器报告故障，实际运行与恢复状态见主界面。")
            : comparing ? u("金色按键是正在调节的一组。推子旁的蓝色字母标出另一组的位置。")
                        : u("拖动推子调音，双击归零。点击数字可以直接输入。"));
    }
    if (copyUndo && !effect.canUndoVoicingCopy(*copyUndo)) copyUndo.reset();
    const auto caption = u(copyUndo ? "撤销复制" : selectedVoicing == 0 ? "A 复制到 B" : "B 复制到 A");
    if (!copyComparison.setAction(caption, copyUndo.has_value() || differenceCount > 0)) return;
    copyComparison.setTooltip(u(copyUndo
        ? "恢复另一套调音，当前听到的声音保持。继续调音或切换 A/B 后结束这次撤销。"
        : "把全部 48 个推子复制到另一套。当前声音保持，复制后可在这里撤销。"));
}

void IntuitiveEditor::refreshNeutralAction()
{
    const bool changed = effect.settings() != IntuitiveProcessor::Settings{};
    if (neutralRecallAvailable && (changed
        || effect.voicingComparisonSelection() != neutralRecallBank)) neutralRecallAvailable = false;
    const auto caption = u(neutralRecallAvailable ? "撤销归零" : "全部归零");
    const bool showTools = changed || differenceCount > 0 || neutralRecallAvailable || copyUndo.has_value();
    const bool wasVisible = neutral.isVisible();
    neutral.setVisible(comparing ? showTools : (reviewing && changed) || neutralRecallAvailable);
    if (!comparing && neutral.isVisible() != wasVisible) resized();
    copyComparison.setVisible(comparing && showTools);
    if (!neutral.setAction(caption, changed || neutralRecallAvailable)) return;
    neutral.setTooltip(u(neutralRecallAvailable
        ? "恢复本面板刚才归零前的全部48个推子；继续调音、切换或复制A/B后取消此恢复。"
        : "将全部48个推子恢复为0，可立即再次点击撤销归零；不改变其他处理器、设备或总音量。"));
}

void IntuitiveEditor::refreshAdjustedBanks()
{
    const auto values = effect.settings();
    std::array<bool, controlCount> active{};
    for (std::size_t i = 0; i < controlCount; ++i) active[i] = values[i] != 0.0f;
    if (active == adjustedFaders) return;
    adjustedFaders = active;
    refreshBankCaptions();
    const auto query = searchEditor.getText().trim().toLowerCase();
    if (!reviewing && !browsing && (query.isEmpty() || query == u("已调") || query == "changed")) updateResults();
}

void IntuitiveEditor::refreshBankCaptions()
{
    std::array<int, bankCount> counts{};
    for (std::size_t i = 0; i < controlCount; ++i)
        if (adjustedFaders[i] && knobs[i]) ++counts[std::size_t(bankOf[i])];
    for (int bank = 0; bank < bankCount; ++bank)
    {
        const auto count = counts[std::size_t(bank)];
        auto& button = bankButtons[std::size_t(bank)];
        button.setButtonText(bankName(bank) + (comparing && count ? u(" · ") + juce::String(count) : juce::String()));
        button.setTitle(bankName(bank) + u(" · ") + juce::String(count) + u(" 个已调推子"));
    }
}

void IntuitiveEditor::resetAllToNeutral()
{
    const bool requestedRestore = neutralRecallAvailable;
    refreshNeutralAction();
    if (requestedRestore && !neutralRecallAvailable) return;
    const bool restore = neutralRecallAvailable;
    const auto prior = effect.settings();
    const auto target = restore ? beforeNeutral : IntuitiveProcessor::Settings{};
    // Leave the other bank's undo intact on a no-op. Even recalling an
    // unchanged set would send 48 gestures and advance its revision.
    if (prior != target)
    {
        const juce::ScopedValueSetter<bool> recall(recallingTargets, true);
        const auto bank = effect.voicingComparisonSelection();
        if (effect.recallVoicing(target))
        {
            if (!restore) { beforeNeutral = prior; neutralRecallBank = bank; }
            copyUndo.reset();
            neutralRecallAvailable = !restore;
        }
    }
    refreshComparison();
    refreshNeutralAction();
    refreshAdjustedBanks();
}

void IntuitiveEditor::timerCallback()
{
    refreshComparison();
    refreshNeutralAction();
    refreshAdjustedBanks();
    // Labels/buttons repaint their own changes; slider attachments update the
    // touched fader. The footer describes the selected control and is dirtied
    // by selectControl(), not by its numeric value. A header/footer bounding
    // union would needlessly invalidate the entire eight-fader bank here.
}

void IntuitiveEditor::resized()
{
    auto controls = headerBounds().withHeight(30);
    auto bankRow = headerBounds().withY(46).withHeight(30);
    const int breathingRoom = juce::jlimit(0, 20, (controls.getWidth() - 776) / 8);
    const int utility = 78 + breathingRoom;
    const int memory = 38 + breathingRoom / 3;
    // The switch, faders and meter never move between the two views.
    // Leave the listening field still while editing or changing result counts.
    comparisonTools.setBounds(controls.removeFromRight(88 + breathingRoom));
    controls.removeFromRight(6);
    if (comparing)
    {
        compareB.setBounds(controls.removeFromRight(memory));
        compareA.setBounds(controls.removeFromRight(memory)); controls.removeFromRight(10);
        copyComparison.setBounds(controls.removeFromRight(utility)); controls.removeFromRight(10);
        neutral.setBounds(controls.removeFromRight(utility)); controls.removeFromRight(6);
        differences.setBounds(bankRow.removeFromRight(88 + breathingRoom)); bankRow.removeFromRight(6);
    }
    else
    {
        review.setBounds(controls.removeFromRight(88 + breathingRoom)); controls.removeFromRight(6);
        if (neutral.isVisible())
        {
            neutral.setBounds(bankRow.removeFromRight(88 + breathingRoom)); bankRow.removeFromRight(6);
        }
    }
    const auto action = controls.removeFromRight((comparing ? 86 : 108) + breathingRoom / 2);
    browse.setBounds(action);
    clearQuery.setBounds(action);
    controls.removeFromRight(6);
    const int title = juce::jmax(controls.getWidth() - 530, juce::jlimit(124, 220, controls.getWidth() - 276));
    titleBounds = controls.removeFromLeft(title);
    stateLabel.setBounds(titleBounds.withTrimmedTop(18).withHeight(14).reduced(6, 0));
    searchEditor.setBounds(controls.withTrimmedLeft(10));
    if (results.isVisible())
    {
        auto navigator = bankRow.removeFromRight(juce::jmin(220, bankRow.getWidth() * 3 / 10));
        if (comparing && review.isVisible()) { review.setBounds(navigator.removeFromRight(56)); navigator.removeFromRight(5); }
        results.setBounds(navigator);
        bankRow.removeFromRight(8);
    }
    const auto placeKeys = [&](auto& buttons)
    {
        for (std::size_t i = 0; i < buttons.size(); ++i)
            buttons[i].setBounds(bankRow.removeFromLeft(bankRow.getWidth() / int(buttons.size() - i)));
    };
    if (topicButtons.front().isVisible()) placeKeys(topicButtons);
    else if (questionButtons.front().isVisible()) placeKeys(questionButtons);
    else placeKeys(bankButtons);
    stripArea = faderBounds();
    targetArea = {};
    if (!filtered) stripCount = 8;
    else if (stripCount <= 4)
    {
        const int column = juce::jlimit(96, 180, juce::jmin(stripArea.getWidth() / 5,
            (stripArea.getWidth() - 364) / juce::jmax(1, stripCount)));
        stripArea.setWidth(column * stripCount);
        targetArea = faderBounds().withLeft(stripArea.getRight() + (stripCount ? 10 : 0));
    }
    const auto place = [&](std::size_t i, int position)
    {
        if (!knobs[i]) return;
        const int left = stripArea.getX() + position * stripArea.getWidth() / stripCount;
        const int right = stripArea.getX() + (position + 1) * stripArea.getWidth() / stripCount;
        knobs[i]->setBounds(left, stripArea.getY(), right - left, stripArea.getHeight());
    };
    if (filtered)
    {
        for (int n = 0; n < stripCount; ++n) place(matchesOnRack[firstMatch + std::size_t(n)], n);
    }
    else
        for (std::size_t i = 0; i < controlCount; ++i)
            if (bankOf[i] == currentBank && slotOf[i] < 8) place(i, slotOf[i]);
    layoutSteps();
}

juce::Rectangle<int> IntuitiveEditor::targetRow(int n) const
{
    const auto area = targetArea.reduced(14, 8);
    const int top = area.getY() + n * area.getHeight() / stripCount;
    const int bottom = area.getY() + (n + 1) * area.getHeight() / stripCount;
    return {area.getX(), top, area.getWidth(), bottom - top};
}

juce::Rectangle<int> IntuitiveEditor::stepArea() const
{
    return targetArea.withSizeKeepingCentre(juce::jmin(670, targetArea.getWidth() - 56),
                                            juce::jmin(200, targetArea.getHeight() - 52));
}

void IntuitiveEditor::layoutSteps()
{
    const auto next = filtered && !comparing && !reviewing && matchesOnRack.size() == 1
        && targetArea.getWidth() >= 432 && targetArea.getHeight() >= 188
        ? matchesOnRack.front() : controlCount;
    if (next != stepIndex) stepRecall.reset();
    stepIndex = next;
    const bool show = stepIndex < controlCount;
    less.setVisible(show);
    more.setVisible(show);
    if (!show) { restoreStep.setVisible(false); return; }

    auto panel = stepArea();
    auto pads = panel.removeFromBottom(juce::jlimit(44, 60, panel.getHeight() / 3));
    less.setBounds(pads.removeFromLeft(pads.getWidth() / 2).withTrimmedRight(5));
    more.setBounds(pads.withTrimmedLeft(5));
    auto recall = panel.removeFromRight(150);
    recall.setHeight(juce::jmax(36, (recall.getHeight() - 8) / 2));
    restoreStep.setBounds(recall.withSizeKeepingCentre(150, 36));
    const auto* cue = knobs[stepIndex]->suggestion();
    for (auto* key : {&less, &more})
    {
        const bool up = key == &more;
        const bool suggested = cue && cue->raise == up;
        key->setColour(juce::TextButton::buttonColourId, !suggested ? juce::Colour(0xff343a3d)
            : juce::Colour(up ? 0xff674324 : 0xff224750));
        key->setColour(juce::TextButton::textColourOffId, juce::Colour(up ? 0xffffdfb8 : 0xffbcf6ff));
    }
    refreshSteps();
}

void IntuitiveEditor::refreshSteps()
{
    if (stepIndex >= controlCount) return;
    const auto& knob = *knobs[stepIndex];
    const auto& signs = directionFor(IntuitiveKernel::descriptors()[stepIndex].id);
    const int here = knob.tenths();
    const auto set = [&](ReversibleButton& key, bool up)
    {
        const int amount = juce::jmin(20, up ? 1000 - here : 1000 + here);
        const auto delta = amount > 0 ? percentText((up ? amount : -amount) * .001) : u(up ? "上限" : "下限");
        if (key.setAction(u(up ? "↑  " : "↓  ") + u(up ? signs.up : signs.down) + "    " + delta, amount > 0))
            key.setDescription(knob.zhText() + u(up ? "，上推 " : "，下拉 ") + delta);
    };
    set(less, false);
    set(more, true);
    if (stepRecall && (stepRecall->after != here || stepRecall->bank != effect.voicingComparisonSelection()))
        stepRecall.reset();
    if (stepRecall) restoreStep.setAction(u("还原至 ") + percentText(stepRecall->before * .001));
    restoreStep.setVisible(stepRecall.has_value());
}

void IntuitiveEditor::stepBy(int sign)
{
    if (stepIndex >= controlCount || comparing || reviewing || !filtered || searchEditor.getText() != stepQuery
        || !isShowing() || !isEnabled() || isCurrentlyBlockedByAnotherModalComponent()) return;
    const auto index = stepIndex;
    auto& knob = *knobs[index];
    auto& key = sign == 0 ? restoreStep : (sign < 0 ? less : more);
    if (!key.isShowing() || !key.isEnabled() || !knob.isShowing() || knob.inUse()) return;
    const int memory = effect.voicingComparisonSelection(), here = knob.tenths();
    // Ignore a queued click during an external recall until the attachment catches up.
    if (memory != targetBank || here != juce::roundToInt(effect.settings()[index] * 1000.f)) return;
    refreshSteps();
    if (!sign && !stepRecall) return;
    const int origin = stepRecall ? stepRecall->before : here;
    const int next = sign ? juce::jlimit(-1000, 1000, here + sign * 20) : origin;
    if (here == next) return;
    const juce::ScopedValueSetter<bool> moving(stepping, true);
    knob.moveTo(next);
    if (index != stepIndex || knob.tenths() != next || memory != effect.voicingComparisonSelection()) return;
    if (origin != next) stepRecall = StepRecall{memory, origin, next};
    else stepRecall.reset();
    refreshSteps();
    if (!key.isEnabled() || !key.isShowing()) knob.focusSlider();
}

void IntuitiveEditor::paintSteps(juce::Graphics& g) const
{
    auto area = stepArea().withBottom(less.getY() - 8);
    if (!g.clipRegionIntersects(area)) return;
    const auto& knob = *knobs[stepIndex];
    const auto* cue = knob.suggestion();
    auto title = area.removeFromTop(juce::jmax(36, area.getHeight() / 2));
    title = title.withRight(restoreStep.getX() - 8);
    const bool large = area.getWidth() >= 540;
    const auto label = knob.zhText() + (large ? u("   /   ") + knob.enText() : juce::String());
    hifi::screenLabel(g, label, title, large ? 21.f : 17.f, hifi::ink);
    if (cue)
        hifi::screenLabel(g, u("试着") + cue->action() + u("，") + u(cue->purpose), area,
                          large ? 16.f : 14.f, directionLight(cue->raise ? 1 : -1));
    else
        hifi::screenLabel(g, u("每按一次微调 2%"), area, 15.f, hifi::muted);
}

void IntuitiveEditor::refreshTargets()
{
    const int bank = effect.voicingComparisonSelection();
    const auto now = effect.voicingComparisonTargets();
    int count = 0;
    for (std::size_t i = 0; i < controlCount; ++i)
    {
        const bool differs = now[0][i] != now[1][i];
        count += int(differs);
        if (knobs[i] && (bank != targetBank || now[0][i] != targets[0][i] || now[1][i] != targets[1][i]))
            knobs[i]->setReference(comparing && differs ? 1 - bank : -1, now[std::size_t(1 - bank)][i]);
    }
    if (count != differenceCount)
    {
        differenceCount = count;
        differences.setButtonText(u("A/B 差异 ") + juce::String(count));
        differences.setTitle(u("A/B 不同的推子 · ") + juce::String(count));
        differences.setEnabled(count > 0 || differences.getToggleState());
    }
    for (int n = 0; !targetArea.isEmpty() && n < stripCount; ++n)
    {
        const auto i = matchesOnRack[firstMatch + std::size_t(n)];
        if (targetBank == bank && now[0][i] == targets[0][i] && now[1][i] == targets[1][i]) continue;
        if (stepIndex == i)
        {
            if (!stepping) refreshSteps();
            continue; // The fader owns the only numeric readout on this page.
        }
        const ComparisonLayout layout(targetRow(n).withTrimmedTop(n ? 1 : 0), hasDirectionLabels(targetArea, stripCount));
        if (!comparing)
        {
            if (targetBank != bank || now[std::size_t(bank)][i] != targets[std::size_t(bank)][i])
                repaint(layout.lines[0].getUnion(layout.lines[1]).expanded(2));
        }
        else
        {
            for (std::size_t ab = 0; ab < 2; ++ab)
                if (targetBank != bank || now[ab][i] != targets[ab][i]) repaint(layout.lines[ab].expanded(2));
        }
    }
    targetBank = bank;
    targets = now;
}

void IntuitiveEditor::paintTargets(juce::Graphics& g)
{
    if (targetArea.isEmpty() || !g.clipRegionIntersects(targetArea)) return;
    if (stepIndex < controlCount) { paintSteps(g); return; }
    if (!stripCount)
    {
        hifi::screenText(g, u("未找到匹配的推子"), targetArea, 17.f, hifi::accent, juce::Justification::centred);
        return;
    }
    const auto& descriptors = IntuitiveKernel::descriptors();
    for (int n = 0; n < stripCount; ++n)
    {
        auto row = targetRow(n);
        if (!g.clipRegionIntersects(row)) continue;
        if (n) { g.setColour(hifi::muted.withAlpha(.2f)); g.fillRect(row.removeFromTop(1)); }
        const auto i = matchesOnRack[firstMatch + std::size_t(n)];
        const auto& descriptor = descriptors[i];
        const bool guide = hasDirectionLabels(targetArea, stripCount);
        const ComparisonLayout layout(row, guide);
        const bool large = layout.large;
        const auto* cue = knobs[i] ? knobs[i]->suggestion() : nullptr;
        const int left = large ? 76 : 24, right = large ? 118 : 88;
        if (g.clipRegionIntersects(layout.name.expanded(2)))
        {
            auto heading = u(descriptor.zh);
            if (layout.tall) heading += "   /   " + u(descriptor.en);
            auto name = layout.name;
            if (cue && name.getHeight() >= 42)
            {
                const auto purpose = name.removeFromBottom(name.getHeight() * 2 / 5);
                hifi::screenLabel(g, u(cue->purpose), purpose, large ? 17.f : 13.f, hifi::ink);
            }
            hifi::screenLabel(g, heading, name, large ? 24.f : layout.tall ? 15.f : 14.f, hifi::ink);
        }
        if (guide && g.clipRegionIntersects(layout.directions.expanded(2)))
        {
            const auto& signs = directionFor(descriptor.id);
            const auto labels = layout.directions;
            const int half = labels.getWidth() / 2;
            const bool down = cue && !cue->raise, up = cue && cue->raise;
            hifi::screenLabel(g, u(down ? "试着下拉  ↓  " : "下拉  −  ") + u(signs.down), labels.withWidth(half),
                              large ? 18.f : 14.f, down ? directionLight(-1) : hifi::ink);
            hifi::screenText(g, u(up ? "试着上推  ↑  " : "上推  +  ") + u(signs.up), labels.withTrimmedLeft(half),
                             large ? 18.f : 14.f, up ? directionLight(1) : hifi::ink, juce::Justification::centredRight);
            g.setColour(hifi::muted.withAlpha(.34f));
            g.fillRect(labels.getX(), labels.getBottom(), labels.getWidth(), 1);
        }
        if (!comparing)
        {
            // A listening request has only one live setting. Keep its scale
            // centred on the zero detent and use the fader's own value.
            auto scale = layout.lines[0].getUnion(layout.lines[1]);
            if (!g.clipRegionIntersects(scale.expanded(2))) continue;
            const float value = targets[std::size_t(juce::jlimit(0, 1, targetBank))][i];
            const auto light = directionLight(value > 0.f ? 1 : value < 0.f ? -1 : 0);
            if (!guide && scale.getHeight() >= 48)
            {
                const auto& signs = directionFor(descriptor.id);
                auto keys = scale.removeFromTop(21);
                hifi::screenLabel(g, u("↓  ") + u(signs.down), keys.removeFromLeft(keys.getWidth() / 2), 13.f, directionLight(-1));
                hifi::screenText(g, u("↑  ") + u(signs.up), keys, 13.f, directionLight(1), juce::Justification::centredRight);
            }
            hifi::screenText(g, percentText(value), scale.removeFromRight(right), large ? 22.f : 15.f, light,
                             juce::Justification::centredRight, 1, true);
            scale.reduce(4, 0);
            const int mid = scale.getCentreX(), y = scale.getCentreY();
            const int indicator = mid + juce::roundToInt(float(scale.getWidth()/2) * value);
            if (scale.getHeight() >= 32)
            {
                g.setColour(hifi::muted.withAlpha(.48f));
                for (int tick = 0; tick <= 40; ++tick)
                {
                    const int length = tick % 10 == 0 ? 9 : tick % 5 == 0 ? 6 : 3;
                    g.fillRect(scale.getX() + tick * scale.getWidth()/40, y - 6 - length, 1, length);
                }
            }
            g.setColour(hifi::muted.withAlpha(.25f));
            g.fillRect(scale.getX(), y - 2, scale.getWidth(), 4);
            g.setColour(light);
            g.fillRect(juce::jmin(mid, indicator), y - 2, std::abs(indicator - mid), 4);
            g.setColour(hifi::ink.withAlpha(.62f)); g.fillRect(mid, y - 6, 1, 12);
            hifi::screenBar(g, {float(indicator - 2), float(y - 6), 4.f, 12.f}, light);
            continue;
        }
        for (int ab = 0; ab < 2; ++ab)
        {
            auto line = layout.lines[std::size_t(ab)];
            if (!g.clipRegionIntersects(line.expanded(2))) continue;
            const float value = targets[std::size_t(ab)][i];
            const bool active = targetBank == ab;
            const auto colour = active ? juce::Colour(0xffffd398) : juce::Colour(0xffa8babd);
            auto letter = line.removeFromLeft(left);
            hifi::screenLabel(g, ab ? "B" : "A", letter.removeFromLeft(24), large ? 23.f : active ? 15.f : 13.f, colour);
            if (large && active) hifi::screenLabel(g, u("当前"), letter, 14.f, colour);
            hifi::screenText(g, percentText(value), line.removeFromRight(right), large ? 19.f : 13.f, colour,
                             juce::Justification::centredRight, 1, true);
            const int y = line.getCentreY(), mid = line.getCentreX();
            const int end = mid + juce::roundToInt(float(line.getWidth() / 2) * value);
            if (guide)
            {
                g.setColour(hifi::muted.withAlpha(.50f));
                for (int tick = 0; tick <= 20; ++tick)
                {
                    const int length = tick % 5 ? 3 : 6;
                    g.fillRect(line.getX() + tick * line.getWidth() / 20, y - 5 - length, 1, length);
                }
            }
            g.setColour(hifi::muted.withAlpha(.25f)); g.fillRect(line.getX(), y - 2, line.getWidth(), 4);
            g.setColour(colour.withAlpha(active ? .95f : .68f));
            g.fillRect(juce::jmin(mid, end), y - 2, std::abs(end - mid), 4);
            g.setColour(hifi::ink.withAlpha(.64f)); g.fillRect(mid, y - 5, 1, 10);
            g.setColour(colour); g.fillRoundedRectangle(float(end - 2), float(y - 4), 4.f, 8.f, 1.f);
        }
    }
}

void IntuitiveEditor::drawFace(juce::Graphics& g) const
{
    const auto plate = stripArea;
    // The opaque plate covers its interior. Keep the chassis beneath its
    // antialiased rim, and anywhere outside it that was damaged.
    if (!plate.reduced(8).contains(g.getClipBounds()) && !targetArea.reduced(8).contains(g.getClipBounds()))
    {
        g.fillAll(hifi::base);
        // The strips span the available width. A second rack with ears
        // underneath used to run through the header keys and value displays.
        hifi::chassis(g, getLocalBounds().reduced(3));
    }
    if (stripCount && g.clipRegionIntersects(plate.expanded(2))) drawPlate(g, plate, stripCount);
    if (!targetArea.isEmpty()) hifi::lacquerGlass(g, targetArea.toFloat(), 6.f);
    if (g.clipRegionIntersects(footerBounds())) hifi::inset(g, footerBounds());
}

void IntuitiveEditor::paint(juce::Graphics& g)
{
    face.paint(g, getLocalBounds(), {stripArea, targetArea, stripCount},
        [this](juce::Graphics& ink) { drawFace(ink); });
    // The controls and their hit areas switch immediately. Only the
    // narrow inlay crosses the gap, following the monitor refresh clock.
    const auto track = headerBounds().withY(bankButtons.front().getBottom())
        .withBottom(faderBounds().getY());
    if (g.clipRegionIntersects(track))
    {
        if (!filtered && bankButtons.front().isVisible())
        {
            const auto pose = theme.motion.read(*this, false, false, float(currentBank) / float(bankCount - 1),
                                                false, track, 210.);
            const float x = float(bankButtons.front().getBounds().getCentreX());
            const float span = float(bankButtons.back().getBounds().getCentreX()) - x;
            const float head = x + pose.position * span, tail = x + pose.trailing * span;
            const float w = .46f * float(bankButtons[std::size_t(currentBank)].getWidth());
            const float mid = float(track.getCentreY());
            const juce::Rectangle<float> lamp(juce::jmin(head, tail) - w * .5f, mid - 1.f,
                                                w + std::abs(head - tail), 2.f);
            g.setColour(hifi::copper.withAlpha(.24f));
            g.fillRoundedRectangle(lamp.expanded(1.f), 2.f);
            g.setColour(hifi::accent);
            g.fillRoundedRectangle(lamp, 1.f);
        }
        else theme.motion.read(*this, false, false, -1.f, true);
        if (track.contains(g.getClipBounds())) return;
    }
    if (!comparing && !review.isVisible() && g.clipRegionIntersects(review.getBounds()))
    {
        const auto cut = review.getBounds().withSizeKeepingCentre(review.getWidth() - 24, 1);
        g.setColour(juce::Colours::white.withAlpha(.12f)); g.fillRect(cut.translated(0, 1));
        g.setColour(juce::Colours::black.withAlpha(.68f)); g.fillRect(cut);
    }
    const auto titleGlass = titleBounds.withHeight(34).expanded(2, 0);
    const auto query = searchEditor.getBounds();
    if (g.clipRegionIntersects(query))
    {
        hifi::lacquerGlass(g, query.toFloat(), 3.f);
        const auto lens = query.toFloat().getTopLeft() + juce::Point<float>(7.f, 7.f);
        g.setColour(hifi::copper);
        g.drawEllipse(lens.x, lens.y, 12.f, 12.f, 1.7f);
        g.drawLine(lens.x + 10.f, lens.y + 10.f, lens.x + 16.f, lens.y + 16.f, 1.8f);
        if (!searchEditor.getTotalNumChars())
            hifi::screenLabel(g, u(query.getWidth() >= 210 ? "搜「人声」或「低音轰头」" : "搜听感，如低音"),
                              query.withTrimmedLeft(32), 14.f, hifi::muted);
    }
    if (g.clipRegionIntersects(titleGlass.expanded(2)))
    {
        hifi::lacquerGlass(g, titleGlass.toFloat());
        hifi::screenLabel(g, u("直觉调音"), titleBounds.withHeight(18).reduced(6, 0), 16, hifi::accent);
    }
    paintTargets(g);

    const auto footer = footerBounds();
    if (!g.clipRegionIntersects(footer.expanded(2))) return;
    // Short rails have no room for end labels. Preview only the footer,
    // without transferring keyboard focus or selecting a search result.
    const bool preview = previewControl < controlCount && knobs[previewControl] && knobs[previewControl]->isVisible()
        && (!comparing || !knobs[previewControl]->hasRailLabels()) && !hasDirectionLabels(targetArea, stripCount);
    const auto described = preview ? previewControl : selected;
    if (described >= controlCount)
    {
        const auto count = int(matchesOnRack.size());
        const auto status = topicText.isNotEmpty() ? u("哪种听感最接近？选上方一项查看推子和方向，声音保持不变。")
            : !count ? u("换一个听感词，或清空搜索返回原页")
            : count > 8 ? u("显示 ") + juce::String(int(firstMatch) + 1) + " – " + juce::String(int(firstMatch) + stripCount)
                + u("  /  共 ") + juce::String(count) + u(" 项，右上角可选择其他结果")
            : !comparing ? u("选择推子查看它的作用")
            : u("调音 ") + juce::String(compareB.getToggleState() ? "B" : "A") + u("   /   选择推子查看它的作用");
        hifi::screenLabel(g, status, footer.reduced(10, 0), 13, hifi::ink);
        return;
    }
    const auto &d = IntuitiveKernel::descriptors();
    const auto &knob = knobs[described];
    if (!knob) return;
    if (!comparing && !hasDirectionLabels(targetArea, stripCount))
    {
        const auto& direction = directionFor(d[described].id);
        auto line = footer.reduced(16, 1);
        const auto division = [&] {
            line.removeFromLeft(12);
            g.setColour(hifi::muted.withAlpha(.27f));
            g.fillRect(line.removeFromLeft(1).reduced(0, 7));
            line.removeFromLeft(18);
        };
        hifi::screenLabel(g, knob->zhText(), line.removeFromLeft(juce::jmin(142, line.getWidth()/5)), 16, hifi::ink);
        division();
        hifi::screenLabel(g, u("↓   下拉   ") + u(direction.down), line.removeFromLeft(juce::jmin(295, line.getWidth()/2 - 18)), 15, directionLight(-1));
        division();
        hifi::screenLabel(g, u("↑   上推   ") + u(direction.up), line, 15, directionLight(1));
        return;
    }
    const int x = footer.getX() + 10, w = footer.getWidth() - 20;
    if (footerTextWidth != w || footerControl != described)
    {
        footerLines = wrapLines(knob->zhText() + u("：") + u(d[described].operation), 12.f, float(w), 2);
        footerTextWidth = w;
        footerControl = described;
    }
    const bool addHint = footerLines.size() == 1 && !knob->hasRailLabels() && !hasDirectionLabels(targetArea, stripCount);
    const int offset = !addHint && footerLines.size() == 1 ? juce::jmax(0, (footer.getHeight() - 17) / 2) : 0;
    if (addHint)
    {
        const auto& direction = directionFor(d[described].id);
        hifi::screenLabel(g, u("↓ 下拉  ") + u(direction.down), {x, footer.getY(), 144, 17}, 13, directionLight(-1));
        hifi::screenLabel(g, u("↑ 上推  ") + u(direction.up), {x + 146, footer.getY(), w - 146, 17}, 13, directionLight(1));
    }
    for (int i = 0; i < footerLines.size(); ++i)
        hifi::screenLabel(g, footerLines[i], {x, footer.getY() + offset + (i + int(addHint)) * 17, w, 17}, 12, hifi::ink);
}

juce::String IntuitiveEditor::screenshot(const juce::File &file)
{
    timerCallback(); // Snapshot the same current targets the next UI refresh shows.
    file.getParentDirectory().createDirectory();
    auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create intuitive screenshot.";
    stream->truncate();
    juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream)
        ? juce::String() : "Cannot write intuitive screenshot.";
}
}
