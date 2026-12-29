// src/ui/TransparentToneEditor.cpp
#include "TransparentToneEditor.h"
#include "ListeningLegend.h"
#include "ListeningControlSearch.h"
#include "ParameterText.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>

namespace aura
{
namespace
{
juce::String u(const char* s) { return juce::String::fromUTF8(s); }

using Spec = TransparentToneKernel::Descriptor;
const auto& specs = TransparentToneKernel::descriptors();
// Map the visual columns to the original automation and preset indices.
constexpr std::array<int, TransparentToneKernel::controlCount> displayOrder{4, 5, 0, 1, 2, 3};

juce::String shapeName(const Spec& s)
{
    return u(s.type == EqBandType::lowShelf ? "低架" : s.type == EqBandType::highShelf ? "高架" : "钟形");
}

constexpr double plotSpanDb = 36.0; // +/-18 dB

double effectiveHz(const Spec& s, double sr) { return std::min(double(s.frequencyHz), 0.45 * sr); }
double maxPlotHz(double sr) { return juce::jmax(100.0, std::min(20000.0, 0.49 * sr)); }

float xFor(double hz, juce::Rectangle<float> r, double maxHz)
{
    const double t = std::log(juce::jlimit(20.0, maxHz, hz) / 20.0) / std::log(maxHz / 20.0);
    return r.getX() + float(t) * r.getWidth();
}
float yFor(double db, juce::Rectangle<float> r)
{
    const double c = db; // Clip the drawing, never flatten an out-of-range target.
    return r.getBottom() - float((c + plotSpanDb / 2) / plotSpanDb) * r.getHeight();
}

// The EQ still samples every frequency. Avoid stroking hundreds of nearly
// collinear edges, including both halo passes. Each accepted endpoint must
// satisfy the vertical error bounds of every skipped sample.
struct ResponseTrace
{
    explicit ResponseTrace(juce::Path& target) : path(target) {}

    void start(float x, float y)
    {
        path.startNewSubPath(x, y);
        anchor = last = {x, y};
    }

    void append(float x, float y)
    {
        double dx = double(x) - anchor.x, dy = double(y) - anchor.y;
        if (dx <= 0 || dy < low * dx || dy > high * dx)
        {
            path.lineTo(last);
            anchor = last;
            low = -unbounded;
            high = unbounded;
            dx = double(x) - anchor.x;
            dy = double(y) - anchor.y;
        }
        if (dx > 0)
        {
            low = std::max(low, (dy - tolerance) / dx);
            high = std::min(high, (dy + tolerance) / dx);
        }
        last = {x, y};
    }

    void finish() { path.lineTo(last); }

private:
    static constexpr double tolerance = 1.0 / 256.0; // logical pixels
    static constexpr double unbounded = std::numeric_limits<double>::infinity();
    juce::Path& path;
    juce::Point<float> anchor{}, last{};
    double low = -unbounded, high = unbounded;
};

juce::String percentText(double value)
{
    const int tenths = juce::roundToInt(value * 1000.0); // grid .001 == 0.1%
    if (tenths == 0) return "0.0%";
    return juce::String(tenths > 0 ? "+" : "-") + juce::String(std::abs(tenths) / 10.0, 1) + "%";
}
juce::String signedFixed(double v, int decimals)
{
    const double q = std::pow(10.0, -decimals) * 0.5;
    if (std::abs(v) < q) return juce::String(0.0, decimals);
    return juce::String(v > 0 ? "+" : "-") + juce::String(std::abs(v), decimals);
}
juce::String hzText(double f)
{
    return f >= 1000.0 ? juce::String(f / 1000.0, 2) + " kHz" : juce::String(juce::roundToInt(f)) + " Hz";
}

juce::RangedAudioParameter* findParameter(juce::AudioProcessor& p, const juce::String& id)
{
    for (auto* q : p.getParameters())
        if (auto* r = dynamic_cast<juce::RangedAudioParameter*>(q); r && r->getParameterID() == id) return r;
    return nullptr;
}

void toneScrew(juce::Graphics& g, juce::Point<float> c, float angle)
{
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xfff1ead8), c.x - 1.5f, c.y - 1.5f,
                                           juce::Colour(0xff7d7a72), c.x + 4.f, c.y + 4.f, true));
    g.fillEllipse(c.x - 4.5f, c.y - 4.5f, 9.f, 9.f);
    g.setColour(juce::Colour(0xff4a4338).withAlpha(.65f));
    g.drawEllipse(c.x - 4.5f, c.y - 4.5f, 9.f, 9.f, .9f);
    juce::Path slot;
    slot.addRectangle(c.x - 3.2f, c.y - .6f, 6.4f, 1.2f);
    g.setColour(juce::Colour(0xff2f2a22).withAlpha(.85f));
    g.fillPath(slot, juce::AffineTransform::rotation(angle, c.x, c.y));
}

void tonePlate(juce::Graphics& g, juce::Rectangle<int> r)
{
    const auto f = r.toFloat();
    g.setGradientFill(juce::ColourGradient(juce::Colour(0xffe6d8b4), f.getX(), f.getY(),
                                           juce::Colour(0xffc9b68a), f.getX(), f.getBottom(), false));
    g.fillRoundedRectangle(f, 7.f);
    g.setColour(juce::Colours::white.withAlpha(.035f));
    const auto clip = g.getClipBounds().getIntersection(r);
    const int first = r.getY() + 2;
    for (int y = first + 3 * juce::jmax(0, (clip.getY() - first) / 3);
         y < juce::jmin(clip.getBottom(), r.getBottom() - 2); y += 3)
        g.drawHorizontalLine(y, f.getX() + 3.f, f.getRight() - 3.f);
    g.setColour(juce::Colour(0xff7a6845).withAlpha(.85f));
    g.drawRoundedRectangle(f.reduced(.6f), 7.f, 1.3f);
    g.setColour(juce::Colours::white.withAlpha(.4f));
    g.drawRoundedRectangle(f.reduced(2.6f), 5.f, 1.f);
    for (int c = 1; c < 6; ++c)
    {
        const float x = f.getX() + f.getWidth() * float(c) / 6.f;
        g.setColour(juce::Colour(0xff6d5c3b).withAlpha(.28f));
        g.drawVerticalLine(int(x), f.getY() + 18.f, f.getBottom() - 18.f);
        g.setColour(juce::Colours::white.withAlpha(.42f));
        g.drawVerticalLine(int(x) + 1, f.getY() + 18.f, f.getBottom() - 18.f);
    }
    toneScrew(g, {f.getX() + 11.f, f.getY() + 11.f}, .5f);
    toneScrew(g, {f.getRight() - 11.f, f.getY() + 11.f}, 2.1f);
    toneScrew(g, {f.getX() + 11.f, f.getBottom() - 11.f}, 1.2f);
    toneScrew(g, {f.getRight() - 11.f, f.getBottom() - 11.f}, 2.7f);
}
}

void TransparentToneEditor::FaderTheme::drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
    float position, float minimumPosition, float maximumPosition, juce::Slider::SliderStyle style, juce::Slider& slider)
{
    hifi::LookAndFeel::drawLinearSlider(g, x, y, width, height, position, minimumPosition, maximumPosition, style, slider);
    if (style != juce::Slider::LinearVertical) return;
    const float cx = float(x) + float(width) * .5f;
    for (const int percent : {100, 50, 0, -50, -100})
    {
        const float yy = slider.getPositionOfValue(double(percent) / 100.0);
        g.setColour(juce::Colour(0xff5e5037).withAlpha(slider.isEnabled() ? .95f : .45f)); // printed, no glow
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

class TransparentToneEditor::Strip final : public juce::Component
{
public:
    Strip(juce::AudioProcessor& processor, int index)
        : spec(specs[std::size_t(index)]), zh(u(spec.zh)), shortName(zh.startsWith(u("低频")) ? zh.substring(2) : zh)
    {
        parameter = findParameter(processor, spec.id);
        setComponentID("toneStrip:" + juce::String(spec.id));
        slider.setComponentID(spec.id);
        slider.setTitle(zh);
        slider.setSliderStyle(juce::Slider::LinearVertical);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 82, 26);
        slider.setTextBoxIsEditable(true); // single click edits
        slider.setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff171914));
        slider.setColour(juce::Slider::textBoxTextColourId, hifi::accent);
        slider.setColour(juce::Slider::textBoxOutlineColourId, juce::Colour(0xff7e775d));
        slider.setWantsKeyboardFocus(true);
        addAndMakeVisible(slider);
        if (parameter != nullptr)
            attachment = std::make_unique<juce::SliderParameterAttachment>(*parameter, slider);
        else
            slider.setEnabled(false);
        // The attachment installs its own text functions and default; override afterwards.
        configureControlInteraction(slider, 0);
        slider.textFromValueFunction = [](double v) { return percentText(v); };
        slider.valueFromTextFunction = [this](const juce::String& text)
        {
            const auto parsed = parseControlText(text, "%", -100, 100);
            return parsed ? *parsed / 100.0 : slider.getValue();
        };
        slider.updateText();
        addMouseListener(this, true);
    }
    juce::Slider& getSlider() noexcept { return slider; }
    const juce::String& markerName() const noexcept { return shortName; }
    juce::RangedAudioParameter* getParameter() const noexcept { return parameter; }
    void setSelected(bool on)
    {
        if (isSelected == on) return;
        isSelected = on;
        if (!on) setListeningHint(nullptr);
        repaint();
    }
    void setListeningHint(const ListeningRequest* request)
    {
        if (listeningHint == request) return;
        listeningHint = request;
        const auto description = request ? u("试着") + request->action() + u("，") + u(request->purpose) : juce::String();
        slider.setDescription(description);
        slider.setTooltip(description);
        repaint();
    }
    std::function<void()> onTouched;
    void focusOfChildComponentChanged(FocusChangeType) override
    {
        if (!isSelected && slider.hasKeyboardFocus(true) && onTouched) onTouched();
    }
    void mouseDown(const juce::MouseEvent&) override { if (onTouched) onTouched(); }
    void resized() override
    {
        const int top=juce::jlimit(50,58,50+(getHeight()-156)/20);
        slider.setBounds((getWidth()-100)/2,top,100,juce::jmax(1,getHeight()-top-8));
        for (auto* child : slider.getChildren())
            if (auto* value = dynamic_cast<juce::Label*>(child))
            {
                value->setMouseCursor(juce::MouseCursor::IBeamCursor);
                value->setTooltip(u("点击输入百分比，按 Enter 确认。"));
            }
    }
    void paint(juce::Graphics& g) override
    {
        hifi::listeningLegend(g, getLocalBounds(), zh, isSelected);
        const auto lineArea = juce::Rectangle<int>(0, 32, getWidth(), 16);
        if (g.clipRegionIntersects(lineArea.expanded(1)))
        {
            if (listeningHint)
            {
                // The footer still shows frequency, shape and any warnings.
                const bool up = listeningHint->raise;
                g.setColour(juce::Colour(up ? 0xff713e19 : 0xff244b50));
                g.fillRoundedRectangle(lineArea.withSizeKeepingCentre(86, 16).toFloat(), 3.f);
                g.setFont(juce::Font(juce::FontOptions(12.f, juce::Font::bold)));
                g.setColour(juce::Colour(0xfffff2d5));
                g.drawText(u(up ? "↑  试着上推" : "↓  试着下拉"), lineArea, juce::Justification::centred, false);
            }
            else
            {
                const auto line = hzText(spec.frequencyHz) + u(" · ") + shapeName(spec);
                g.setFont(juce::Font(juce::FontOptions(10.f)));
                g.setColour(juce::Colours::white.withAlpha(.4f));
                g.drawText(line, lineArea.translated(0, 1), juce::Justification::centred, true);
                g.setColour(juce::Colour(0xff6a5a3d));
                g.drawText(line, lineArea, juce::Justification::centred, true);
            }
        }
        if (isSelected)
        {
            g.setColour(hifi::copper.withAlpha(.75f));
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(4.f), 6.f, 1.6f);
        }
    }

private:
    const Spec& spec;
    const juce::String zh, shortName;
    const ListeningRequest* listeningHint = nullptr;
    juce::RangedAudioParameter* parameter = nullptr;
    bool isSelected = false;
    juce::Slider slider;                                          // declared before the attachment so
    std::unique_ptr<juce::SliderParameterAttachment> attachment;  // the attachment dies first
};

class TransparentToneEditor::Plot final : public juce::Component
{
public:
    explicit Plot(TransparentToneEditor& o) : owner(o) { setComponentID("toneCurve"); }
    ~Plot() override
    {
        if (active >= 0)
            if (auto* p=owner.strips[std::size_t(active)]->getParameter()) p->endChangeGesture();
    }
    void resized() override
    {
        // A different plot height changes pointer-to-gain geometry. Finish the
        // old gesture without writing a target; a fresh press owns the next one.
        if(active>=0)
            if(auto* p=owner.strips[std::size_t(active)]->getParameter()) p->endChangeGesture();
        active = hover = lastPick = -1;
        setMouseCursor(juce::MouseCursor::NormalCursor);
    }

    void drawScale(juce::Graphics& g, double sampleRate) const
    {
        hifi::inset(g, getLocalBounds());
        const double maxHz = maxPlotHz(sampleRate);
        const auto r = area();

        // Grid and numerical scales.
        for (int db = -18; db <= 18; db += 6)
        {
            const float y = yFor(db, r);
            hifi::screenLine(g,r.getX(),y,r.getRight(),y,hifi::muted.withAlpha(db == 0 ? .5f : .16f));
            if(getHeight()>=130 || db==0 || std::abs(db)==18)
                hifi::screenLabel(g, (db > 0 ? "+" : "") + juce::String(db), {2, juce::roundToInt(y) - 6, 38, 12}, 8,
                                  db == 0 ? hifi::accent : hifi::muted);
        }
        for (const double f : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 20000.0})
        {
            if (f > maxHz) continue;
            const float x = xFor(f, r, maxHz);
            hifi::screenLine(g,x,r.getY(),x,r.getBottom(),hifi::muted.withAlpha(.14f));
            hifi::screenLabel(g, f >= 1000 ? juce::String(f / 1000.0, 0) + "k" : juce::String(int(f)),
                              {juce::roundToInt(x) - 16, juce::roundToInt(r.getBottom()) + 4, 32, 12}, 8, hifi::muted);
        }

        hifi::screenLine(g, 46, 14, 70, 14, hifi::accent, 1.6f);
        hifi::screenLabel(g, u("音色曲线"), {78, 6, 92, 16}, 11, hifi::accent);
        hifi::screenLine(g, 174, 14, 198, 14, hifi::muted.withAlpha(.55f));
        hifi::screenLabel(g, u("预留余量后"), {206, 6, 130, 16}, 11, hifi::muted);
    }

    void paint(juce::Graphics& g) override
    {
        refreshCurve();
        const auto info = tipBounds();
        if (g.clipRegionIntersects(info))
        {
            const auto right = juce::Justification::centredRight;
            if (active >= 0)
            {
                // Keep CJK glyphs out of the moving masks. Fixed columns also
                // stop the band name shifting as the sign and digits change.
                const auto gain = drawnSettings[std::size_t(active)];
                auto rest = info;
                const auto db = rest.removeFromRight(84);
                const auto percent = rest.removeFromRight(76);
                hifi::screenText(g, u(specs[std::size_t(active)].zh), rest, 12, hifi::ink, right);
                hifi::screenText(g, percentText(gain), percent, 12, hifi::ink, right, 1, true);
                hifi::screenText(g, signedFixed(double(gain) * 3., 2) + " dB", db, 12, hifi::ink, right, 1, true);
            }
            else
            {
                const auto hint = hover >= 0 ? u("拖动调整   ·   双击归零   ·   Shift 精调")
                                             : u("拖动名称或圆点调整   ·   Shift 精调");
                hifi::screenText(g, hint, info, 12, hifi::accent, right);
            }
        }
        if (g.getClipBounds().getBottom() <= 22) return;
        const auto r = area();
        const double maxHz = maxPlotHz(drawnRate);
        {
            juce::Graphics::ScopedSaveState state(g);
            g.reduceClipRegion(r.getSmallestIntegerContainer());
            if (curveArea != r)
            {
                curveArea = r;
                beforePad.clear();
                afterPad.clear();
                ResponseTrace tone(beforePad), padded(afterPad);
                const int steps = juce::jmax(2, juce::roundToInt(r.getWidth() / 2.f));
                for (int i = 0; i <= steps; ++i)
                {
                    const double t = double(i) / steps;
                    const double f = 20.0 * std::pow(maxHz / 20.0, t);
                    const float x = r.getX() + float(t) * r.getWidth();
                    const double response = preDbAt(f);
                    const float yp = yFor(response, r), ya = yFor(response + drawnPad, r);
                    if (i == 0) { tone.start(x, yp); padded.start(x, ya); }
                    else { tone.append(x, yp); padded.append(x, ya); }
                }
                tone.finish();
                padded.finish();
                // Only shade the signed tone change. Headroom is a separate, true dB trace.
                toneArea = beforePad;
                toneArea.lineTo(r.getRight(), r.getCentreY());
                toneArea.lineTo(r.getX(), r.getCentreY());
                toneArea.closeSubPath();
            }
            if (activeBands > 0)
            {
                const auto boost = juce::Colour(0xffffc579), cut = juce::Colour(0xff82c5bf);
                juce::ColourGradient shade(boost.withAlpha(.30f), 0, r.getY(),
                                           cut.withAlpha(.30f), 0, r.getBottom(), false);
                shade.addColour(.49, boost.withAlpha(.14f));
                shade.addColour(.51, cut.withAlpha(.14f));
                g.setGradientFill(shade);
                {
                    juce::Graphics::ScopedSaveState fill(g);
                    g.reduceClipRegion(toneArea.getBounds().expanded(1.f).getSmallestIntegerContainer());
                    g.fillPath(toneArea);
                }
                // JUCE allocates a software edge table for the full clip height
                // on each glow pass. Keep it local to the trace and its halo.
                juce::Graphics::ScopedSaveState trace(g);
                g.reduceClipRegion(afterPad.getBounds().expanded(4.f).getSmallestIntegerContainer());
                hifi::screenPath(g, afterPad, hifi::muted.withAlpha(.75f), 1.2f);
            }
            g.reduceClipRegion(beforePad.getBounds().expanded(4.f).getSmallestIntegerContainer());
            hifi::screenPath(g, beforePad, hifi::accent, 1.6f);
        }

        for (const int i : displayOrder)
        {
            const auto box = captions[std::size_t(i)];

            const bool current = i == owner.selected;
            const auto& label = owner.strips[std::size_t(i)]->markerName();
            if (current || i == hover)
            {
                g.setColour(hifi::copper.withAlpha(current ? .24f : .14f));
                g.fillRoundedRectangle(box.toFloat(), 4.f);
            }
            hifi::screenText(g, label, box, 14.f, current ? hifi::ink : hifi::accent,
                             juce::Justification::centred);
        }
        for (const int i : displayOrder)
            if (i != owner.selected) drawMarker(g, markers[std::size_t(i)], false);
        drawMarker(g, markers[std::size_t(owner.selected)], true);
    }

    void mouseMove(const juce::MouseEvent& e) override
    {
        refreshCurve();
        setHover(pick(e.position));
    }
    void mouseExit(const juce::MouseEvent&) override { if (active < 0) setHover(-1); }
    void mouseDown(const juce::MouseEvent& e) override
    {
        if (!e.mods.isLeftButtonDown() || active >= 0) return;
        refreshCurve();
        const auto direct = captionAt(e.position);
        const int i = direct >= 0 ? direct : e.getNumberOfClicks() == 2 && lastPick >= 0
            && markers[std::size_t(lastPick)].getDistanceFrom(e.position) <= 18.f ? lastPick : pick(e.position, true);
        if (i < 0) return;
        active = lastPick = i;
        setHover(i);
        repaint(tipBounds());
        owner.select(i);
        auto& strip = *owner.strips[std::size_t(i)];
        startY = lastY = e.position.y;
        startValue = strip.getSlider().getValue();
        fineDrag = e.mods.isShiftDown();
        strip.getParameter()->beginChangeGesture();
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (active < 0) return;
        auto& slider = owner.strips[std::size_t(active)]->getSlider();
        if (fineDrag != e.mods.isShiftDown())
        {
            startY = lastY;
            startValue = slider.getValue();
            fineDrag = e.mods.isShiftDown();
        }
        lastY = e.position.y;
        // The plot spans +/-18 dB, but a shelf has only 1.5 dB at its
        // marker. Mapping pixels to that slope exhausted the whole control
        // in 3 pixels on a laptop. Match the physical fader travel instead.
        const auto span = std::abs(slider.getPositionOfValue(slider.getMaximum())
                                 - slider.getPositionOfValue(slider.getMinimum()));
        const auto travel = juce::jlimit(48., 160., .5 * span);
        const double delta = double(startY - e.position.y) / travel * (fineDrag ? .1 : 1.);
        slider.setValue(juce::jlimit(slider.getMinimum(), slider.getMaximum(), startValue + delta), juce::sendNotificationSync);
    }
    void mouseUp(const juce::MouseEvent& e) override
    {
        if (active < 0) return;
        auto& strip = *owner.strips[std::size_t(active)];
        if (e.getNumberOfClicks() == 2 && !e.mouseWasDraggedSinceMouseDown())
            strip.getSlider().setValue(strip.getSlider().getDoubleClickReturnValue(), juce::sendNotificationSync);
        strip.getParameter()->endChangeGesture();
        active = -1;
        refreshCurve();
        setHover(pick(e.position));
        repaint(tipBounds());
    }

    double previewHeadroomDb() const
    {
        refreshCurve();
        return drawnPad;
    }

    // Number of other markers within a few pixels of marker i.
    int coincident(int i) const
    {
        refreshCurve();
        int n = 0;
        const auto p = markers[std::size_t(i)];
        for (int k = 0; k < toneCount; ++k)
            if (k != i && markers[std::size_t(k)].getDistanceFrom(p) < overlapDistance) ++n;
        return n;
    }

private:
    static void drawMarker(juce::Graphics& g, juce::Point<float> p, bool selected)
    {
        const auto light = selected ? juce::Colour(0xffffc579) : hifi::accent;
        const float radius = selected ? 13.f : 10.f;
        g.setGradientFill(juce::ColourGradient(light.withAlpha(selected ? .55f : .30f), p.x, p.y,
                                                light.withAlpha(0.f), p.x + radius, p.y, true));
        g.fillEllipse(p.x - radius, p.y - radius, 2.f * radius, 2.f * radius);
        g.setColour(selected ? light : juce::Colour(0xff171914));
        g.fillEllipse(p.x - 5.f, p.y - 5.f, 10.f, 10.f);
        g.setColour(light);
        const float ring = selected ? 7.f : 5.f;
        g.drawEllipse(p.x - ring, p.y - ring, 2.f * ring, 2.f * ring, 1.4f);
    }

    void refreshCurve() const
    {
        const auto values = owner.effect.settings();
        const auto sr = owner.effect.previewSampleRate();
        const auto r = area();
        if (drawnRate != sr || values != drawnSettings)
        {
            drawnRate = sr;
            drawnSettings = values;
            drawnPad = TransparentToneKernel::headroomDb(values, sr);
            activeBands = 0;
            for (std::size_t n = 0; n < values.size(); ++n)
            {
                if (values[n] == 0.f) continue;
                const auto& d = specs[n];
                coefficients[activeBands++] = ParametricEqKernel::coefficients({d.type, d.frequencyHz, values[n] * 3, d.q}, sr);
            }
        }
        else if (markerArea == r) return;

        curveArea = {};
        markerArea = r;
        for (std::size_t n = 0; n < markers.size(); ++n)
        {
            const double f = effectiveHz(specs[n], sr);
            markers[n] = {xFor(f, r, maxPlotHz(sr)), yFor(preDbAt(f), r)};
        }

        // Lay out from the high end so the rightmost caption always fits. At low
        // sample rates the last two frequencies can be just a few pixels apart.
        juce::Rectangle<int> previous;
        for (auto it = displayOrder.rbegin(); it != displayOrder.rend(); ++it)
        {
            const int i = *it;
            const auto p = markers[std::size_t(i)].roundToInt();
            juce::Rectangle<int> box(juce::jmin(p.x - 26, getWidth() - 56), p.y - 29, 52, 18);
            const auto below = box.withY(p.y + 11);
            if (box.getY() < r.getY() || (previous.intersects(box) && below.getBottom() <= r.getBottom()))
                box = below;
            if (previous.expanded(3).intersects(box))
                box = box.withX(previous.getX() - box.getWidth() - 3);
            previous = box;
            captions[std::size_t(i)] = box;
        }
    }
    juce::Rectangle<int> tipBounds() const { return {getWidth() - 316, 5, 300, 17}; }
    int captionAt(juce::Point<float> p) const
    {
        for (const int i : displayOrder)
            if (captions[std::size_t(i)].toFloat().contains(p)
                && owner.strips[std::size_t(i)]->getParameter()) return i;
        return -1;
    }
    void setHover(int index)
    {
        if (index == hover) return;
        if (hover >= 0) repaint(captions[std::size_t(hover)].expanded(2));
        hover = index;
        if (hover >= 0) repaint(captions[std::size_t(hover)].expanded(2));
        setMouseCursor(hover >= 0 ? juce::MouseCursor::UpDownResizeCursor : juce::MouseCursor::NormalCursor);
        repaint(tipBounds());
    }
    double preDbAt(double hz) const
    {
        if (activeBands == 0) return 0;
        const auto z = std::polar(1., -2 * std::numbers::pi * hz / drawnRate), zz = z * z;
        std::complex<double> response{1, 0};
        for (std::size_t n = 0; n < activeBands; ++n)
        {
            const auto& c = coefficients[n];
            response *= (c.b0 + c.b1 * z + c.b2 * zz) / (1. + c.a1 * z + c.a2 * zz);
        }
        return 20 * std::log10(std::max(1e-12, std::abs(response)));
    }
    juce::Rectangle<float> area() const
    {
        return getLocalBounds().toFloat().withTrimmedLeft(46).withTrimmedRight(14).withTrimmedTop(26).withTrimmedBottom(20);
    }
    // At the minimum sample rate the two high bands share one hit target.
    static constexpr float overlapDistance = 11.f;
    int pick(juce::Point<float> p, bool cycle = false) const
    {
        if (const int direct = captionAt(p); direct >= 0) return direct;
        int closest = -1;
        float best = 18.f;
        for (const int i : displayOrder)
        {
            const auto n = std::size_t(i);
            if (!owner.strips[n]->getParameter()) continue;
            const float distance = markers[n].getDistanceFrom(p);
            if (distance <= best) { best = distance; closest = i; }
        }
        // A shared dot cycles only on another press, never on release or hover.
        if (!cycle && closest >= 0 && lastPick >= 0
            && markers[std::size_t(closest)].getDistanceFrom(markers[std::size_t(lastPick)]) < overlapDistance
            && markers[std::size_t(lastPick)].getDistanceFrom(p) <= 18.f) return lastPick;
        if (cycle && closest >= 0 && closest == lastPick)
            for (const int i : displayOrder)
            {
                const auto n = std::size_t(i);
                if (i != closest && owner.strips[n]->getParameter()
                    && markers[n].getDistanceFrom(markers[std::size_t(closest)]) < overlapDistance
                    && markers[n].getDistanceFrom(p) <= 18.f)
                    return i;
            }
        return closest;
    }

    TransparentToneEditor& owner;
    int active = -1, lastPick = -1, hover = -1;
    float startY = 0, lastY = 0;
    double startValue = 0;
    bool fineDrag = false;
    mutable juce::Rectangle<float> curveArea, markerArea;
    juce::Path beforePad, afterPad, toneArea;
    mutable TransparentToneProcessor::Settings drawnSettings{};
    mutable std::array<EqCoefficients, toneCount> coefficients{};
    mutable std::size_t activeBands = 0;
    mutable std::array<juce::Point<float>, toneCount> markers{};
    mutable std::array<juce::Rectangle<int>, toneCount> captions{};
    mutable double drawnRate=0,drawnPad=0;
};

TransparentToneEditor::TransparentToneEditor(TransparentToneProcessor& owner)
    : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    setOpaque(true);
    for (int column = 0; column < toneCount; ++column)
    {
        const int i = displayOrder[std::size_t(column)];
        auto strip = std::make_unique<Strip>(effect, i);
        strip->setExplicitFocusOrder(column + 1);
        strip->onTouched = [this, i] { select(i); };
        // JUCE notifies SliderParameterAttachment first, including numeric edits.
        strip->getSlider().onValueChange = [this] { refreshReadouts(); };
        addAndMakeVisible(*strip);
        strips[std::size_t(i)] = std::move(strip);
    }
    plot = std::make_unique<Plot>(*this);
    addAndMakeVisible(*plot);
    neutral.setComponentID("toneNeutral");
    neutral.setExplicitFocusOrder(toneCount + 1);
    updateNeutralButton(effect.settings());
    neutral.onClick = [this] { resetAllToNeutral(); };
    addAndMakeVisible(neutral);
    setSize(900, 700);
    setResizable(true,false);setResizeLimits(900,460,2400,1600);
    select(displayOrder.front());
    startTimerHz(15);
}

TransparentToneEditor::~TransparentToneEditor()
{
    stopTimer();
    neutral.onClick = nullptr;
    for (auto& s : strips) s->getSlider().onValueChange = nullptr;
    removeAllChildren();
    plot.reset();
    for (auto& s : strips) s.reset(); // attachments and sliders first
    setLookAndFeel(nullptr);
}

juce::Component* TransparentToneEditor::revealControl(const juce::String& id, const juce::String& query, bool takeFocus)
{
    for (std::size_t i = 0; i < specs.size(); ++i)
        if (id == specs[i].id && strips[i])
        {
            select(int(i));
            const auto* request = listeningRequest(query);
            strips[i]->setListeningHint(request && id == request->control ? request : nullptr);
            if (takeFocus && isShowing()) strips[i]->getSlider().grabKeyboardFocus();
            return strips[i].get();
        }
    return nullptr;
}

void TransparentToneEditor::select(int index)
{
    if (selected == index) return;
    selected = juce::jlimit(0, toneCount - 1, index);
    for (int i = 0; i < toneCount; ++i)
        if (strips[std::size_t(i)]) strips[std::size_t(i)]->setSelected(i == selected);
    repaint(footerBounds());
    if (plot) plot->repaint();
}

void TransparentToneEditor::resetAllToNeutral()
{
    if (recalling) return;
    const auto prior = effect.settings();
    const bool requestedRestore = canRestore;
    updateNeutralButton(prior);
    if (requestedRestore && !canRestore) return;
    const auto next = canRestore ? beforeNeutral : TransparentToneProcessor::Settings{};
    if (next == prior) return;
    {
        const juce::ScopedValueSetter<bool> hold(recalling, true);
        if (!effect.recallCurve(next)) return;
        if (!canRestore) beforeNeutral = prior;
        canRestore = !canRestore;
        restoreRevision = effect.curveRevision();
    }
    refreshReadouts();
}

void TransparentToneEditor::updateNeutralButton(const TransparentToneProcessor::Settings& values)
{
    const bool changed = values != TransparentToneProcessor::Settings{};
    if (changed || effect.curveRevision() != restoreRevision) canRestore = false;
    const auto caption = u(canRestore ? "撤销归零" : "全部归零");
    if (!neutral.setAction(caption, changed || canRestore)) return;
    neutral.setTooltip(u(canRestore ? "恢复刚才的六个推子。继续调音后取消这次撤销。"
                                   : "将这六个推子归零。再次点击可恢复。"));
}

void TransparentToneEditor::refreshReadouts()
{
    if (recalling) return;
    const auto values = effect.settings();
    updateNeutralButton(values);
    const auto sr = effect.preparedSampleRate();
    const auto fault = effect.processingFailed();
    const bool statusChanged = !statusKnown || sr != previousRate || fault != previousFault;
    if (!statusChanged && values == previousValues) return;
    previousValues = values;
    previousRate = sr;
    previousFault = fault;
    statusKnown = true;

    if (plot) plot->repaint();
    const auto header = headerBounds();
    repaint(statusChanged ? header : juce::Rectangle<int>(header.getX() + 508, header.getY() + 6, 188, 22));
    repaint(statusChanged ? footerBounds() : footerBounds().withHeight(30));
}

void TransparentToneEditor::resized()
{
    neutral.setBounds(headerBounds().getRight() - 150, headerBounds().getY() + 9, 134, 38);
    plot->setBounds(plotBounds());
    const auto plate = plateBounds();
    for (int i = 0; i < toneCount; ++i)
    {
        const int left = plate.getX() + i * plate.getWidth() / toneCount;
        const int right = plate.getX() + (i + 1) * plate.getWidth() / toneCount;
        const int index = displayOrder[std::size_t(i)];
        strips[std::size_t(index)]->setBounds(left, plate.getY(), right - left, plate.getHeight());
    }
}

void TransparentToneEditor::drawFace(juce::Graphics& g, double rate) const
{
    g.fillAll(hifi::base);
    hifi::machineShell(g, getLocalBounds().reduced(6), hifi::MachineFinish::champagne, 72);
    const auto header = headerBounds();
    if (g.clipRegionIntersects(header))
    {
        hifi::inset(g, header);
        hifi::screenLabel(g, u("透明音色"), {header.getX() + 16, header.getY() + 8, 260, 22}, 16, hifi::accent);
        hifi::screenLabel(g, "TRANSPARENT TONE", {header.getX() + 16, header.getY() + 32, 260, 16}, 10, hifi::muted);
        hifi::screenLabel(g, u("曲线预览  ") + juce::String(rate / 1000.0, 1) + " kHz", {header.getX() + 290, header.getY() + 31, 210, 16}, 11, hifi::muted);
        hifi::screenLabel(g, u("静态余量 · 无压缩或限幅"), {header.getX() + 510, header.getY() + 31, 184, 16}, 11, hifi::muted);
    }
    if (g.clipRegionIntersects(plot->getBounds()))
    {
        juce::Graphics::ScopedSaveState clip(g);
        g.reduceClipRegion(plot->getBounds());
        g.setOrigin(plot->getPosition());
        plot->drawScale(g, rate);
    }
    if (g.clipRegionIntersects(plateBounds())) tonePlate(g, plateBounds());
    if (g.clipRegionIntersects(footerBounds())) hifi::inset(g, footerBounds());
}

void TransparentToneEditor::paint(juce::Graphics& g)
{
    const double sr = effect.previewSampleRate();
    face.paint(g, getLocalBounds(), sr, [this, sr](juce::Graphics& ink) { drawFace(ink, sr); });
    const auto header = headerBounds();
    if (g.clipRegionIntersects(header))
    {
        const auto pad = plot->previewHeadroomDb();
        const bool prepared = effect.isPrepared(), failed = effect.processingFailed();
        hifi::screenLabel(g, u(failed ? "处理故障" : prepared ? "调节范围  ±3 dB" : "未开始处理 · 可调音"),
                          {header.getX() + 290, header.getY() + 8, 210, 18}, 13, failed ? hifi::copper : hifi::accent);
        hifi::screenLabel(g, u("整体衰减"), {header.getX() + 510, header.getY() + 8, 62, 18}, 13, hifi::ink);
        hifi::screenText(g, juce::String(juce::jmax(0.0, -pad), 1) + " dB",
                         {header.getX() + 572, header.getY() + 8, 100, 18}, 13, hifi::ink,
                         juce::Justification::centredLeft, 1, true);
    }
    const auto footer = footerBounds();
    if (!g.clipRegionIntersects(footer)) return;
    const int x = footer.getX() + 16, w = footer.getWidth() - 32, y = footer.getY() + 7;
    const auto& s = specs[std::size_t(selected)];
    const double value = strips[std::size_t(selected)]->getSlider().getValue();
    const double eff = effectiveHz(s, sr);
    // Separate the moving number from the wide, static Chinese legend.
    // Only the digits and unit need a new mask during a drag.
    hifi::screenLabel(g, u(s.zh), {x, y, 68, 21}, 14, hifi::ink);
    hifi::screenText(g, signedFixed(value * 3.0, 2) + " dB", {x + 72, y, 92, 21}, 14, hifi::ink,
                     juce::Justification::centredLeft, 1, true);
    juce::String line = hzText(eff) + "  " + shapeName(s);
    bool warn = false;
    if (eff < s.frequencyHz - 0.5) { line += u(" · 标称 ") + hzText(s.frequencyHz) + u("，受采样率限制"); warn = true; }
    if (const int n = plot->coincident(selected); n > 0)
    { line += u(" · ") + juce::String(n) + u(" 个标记重合，重复点击切换"); warn = true; }
    hifi::screenLabel(g, line, {x + 166, y, w - 166, 21}, 14, warn ? hifi::copper : hifi::ink);
    static constexpr const char* guidance[toneCount] = {
        "上推增加低中频的暖意，下拉让声音更轻薄。", "上推让人声和乐器更饱满，下拉减轻闷胀感。",
        "上推让人声和拨弦更突出，齿音也可能更明显。", "上推提亮高频尾音，底噪也可能更明显。",
        "上推加强录音中已有的深低频，下拉减轻低频隆隆声。", "上推增加底鼓和贝斯的分量，下拉减轻低频堆积。"
    };
    hifi::screenLabel(g, u(guidance[selected]), {x, y + 23, w, 19}, 12, hifi::accent);
}

juce::String TransparentToneEditor::screenshot(const juce::File& file)
{
    auto image = createComponentSnapshot(getLocalBounds(), true, 1.0f);
    if (!image.isValid()) return "snapshot failed";
    if (file.getParentDirectory().createDirectory().failed()) return "cannot create output directory";
    juce::FileOutputStream stream(file);
    if (!stream.openedOk() || !stream.setPosition(0) || stream.truncate().failed()) return "cannot open output file";
    juce::PNGImageFormat png;
    if (!png.writeImageToStream(image, stream)) return "PNG write failed";
    stream.flush();
    return {};
}
}
