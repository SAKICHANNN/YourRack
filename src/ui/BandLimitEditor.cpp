#include "BandLimitEditor.h"
#include "ParameterText.h"
#include "PanelSwitch.h"
#include <cmath>

namespace aura
{
namespace
{
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
juce::RangedAudioParameter* parameter(BandLimitProcessor& owner, const juce::String& id)
{
    for (auto* value : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(value); ranged && ranged->getParameterID() == id)
            return ranged;
    return nullptr;
}
juce::String hzText(double hz)
{
    return juce::String(hz, hz == std::floor(hz) ? 0 : 1) + " Hz";
}
class SlopeSelector final : public juce::Component, private juce::KeyListener
{
public:
    std::function<void()> onChange;
    void paintOverChildren(juce::Graphics& g) override
    {
        const auto rail = getLocalBounds().withHeight(5);
        if (!g.clipRegionIntersects(rail)) return;
        const auto pose = hifi::controlPose(*this, false, false, float(selected), rail);
        const auto pitch = float(keys[1].getX() - keys[0].getX());
        const auto start = float(keys[0].getBounds().getCentreX());
        const auto head = start + pose.position * pitch;
        const auto tail = start + pose.trailing * pitch;
        const juce::Rectangle<float> lamp(juce::jmin(head, tail) - 8.f, 1.f, std::abs(head - tail) + 16.f, 2.f);
        g.setColour(hifi::copper.withAlpha(.24f));
        g.fillRoundedRectangle(lamp.expanded(2.f, 1.f), 2.f);
        g.setColour(hifi::copper);
        g.fillRoundedRectangle(lamp, 1.f);
    }
    ~SlopeSelector() override
    {
        attachment.reset();
        for (auto& key : keys) key.removeKeyListener(this);
    }
    void connect(juce::RangedAudioParameter* value, const juce::String& prefix, const juce::String& title)
    {
        setComponentID(prefix + "Slope"); setTitle(title);
        for (size_t i = 0; i < keys.size(); ++i)
        {
            auto& key = keys[i]; key.setButtonText(juce::String(slopes[i]));
            key.setComponentID(prefix + "Slope" + juce::String(slopes[i]));
            key.setTitle(title + " " + juce::String(slopes[i]) + " dB/oct");
            key.setTooltip(u("斜率决定截止外的衰减速度，会改变相位与瞬态；不是品质档位。左右方向键可换档。"));
            key.setToggleable(true); key.setClickingTogglesState(false); key.setWantsKeyboardFocus(true);
            key.addKeyListener(this); key.onClick = [this, i] { select(int(i)); };
            addAndMakeVisible(key);
        }
        if (value)
        {
            attachment = std::make_unique<juce::ParameterAttachment>(*value, [this](float index)
            {
                selected = juce::jlimit(0, 2, juce::roundToInt(index));
                for (size_t i = 0; i < keys.size(); ++i)
                    keys[i].setToggleState(int(i) == selected, juce::dontSendNotification);
                repaint(0, 0, getWidth(), 5);
                if (onChange) onChange();
            });
            attachment->sendInitialUpdate();
        }
    }
    void resized() override
    {
        const int width = (getWidth() - 8) / 3;
        for (size_t i = 0; i < keys.size(); ++i) keys[i].setBounds(int(i) * (width + 4), 0, width, getHeight());
    }
private:
    void select(int index)
    {
        // ParameterAttachment accepts denormalised choice indices (0, 1, 2).
        if (attachment) attachment->setValueAsCompleteGesture(float(index));
    }
    bool keyPressed(const juce::KeyPress& key, juce::Component*) override
    {
        if (key.getKeyCode() != juce::KeyPress::leftKey && key.getKeyCode() != juce::KeyPress::rightKey) return false;
        const int index = juce::jlimit(0, 2, selected + (key.getKeyCode() == juce::KeyPress::leftKey ? -1 : 1));
        select(index); keys[size_t(index)].grabKeyboardFocus(); return true;
    }
    static constexpr std::array<int, 3> slopes{12, 24, 48};
    int selected = 0;
    std::array<juce::TextButton, 3> keys;
    std::unique_ptr<juce::ParameterAttachment> attachment;
};
}
class BandLimitEditor::CutControls final : public juce::Component
{
public:
    CutControls(BandLimitProcessor& owner, bool low) : effect(owner), lowCut(low)
    {
        const juce::String prefix = low ? "lowCut" : "highCut";
        auto* hz = parameter(owner, prefix + "Hz");
        auto* on = parameter(owner, prefix + "Enabled");
        auto* order = parameter(owner, prefix + "Slope");
        frequency.setComponentID(prefix + "Hz");
        frequency.setTitle(u(low ? "低切截止频率" : "高切截止频率"));
        frequency.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        frequency.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        frequency.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 142, 28);
        frequency.setDoubleClickReturnValue(true, low ? 20 : 20000);
        frequency.setTooltip(u(low ? "削减截止以下的声音。关闭低切仍保留频率和斜率；双击恢复20 Hz。"
                                      : "削减截止以上的声音。关闭高切仍保留频率和斜率；双击恢复20000 Hz。"));
        if (hz)
        {
            hzAttachment = std::make_unique<juce::SliderParameterAttachment>(*hz, frequency);
            configureParameterText(frequency, *hz);
        }
        enabled.setComponentID(prefix + "Enabled"); enabled.setClickingTogglesState(true);
        enabled.setTitle(u(low ? "低切开关" : "高切开关")); enabled.setWantsKeyboardFocus(true);
        enabled.setTooltip(u("开关只控制这一端，另一端保持；关闭时保留旋钮和斜率。运行修改约20 ms渐变，不能保证完全无瞬态。"));
        if (on) onAttachment = std::make_unique<juce::ButtonParameterAttachment>(*on, enabled);
        slope.connect(order, prefix, u(low ? "低切斜率" : "高切斜率"));
        for (auto* child : std::array<juce::Component*, 3>{&frequency, &enabled, &slope}) addAndMakeVisible(*child);
        const auto changed = [this]
        {
            if (auto* parent = findParentComponentOfClass<BandLimitEditor>()) parent->refreshResponse();
        };
        frequency.onValueChange = changed;
        enabled.onClick = changed;
        slope.onChange = changed;
        refresh();
    }
    struct Reading
    {
        bool enabled;
        double target, effective;
        bool operator==(const Reading&) const = default;
    };
    Reading reading() const
    {
        const auto state = effect.settings();
        const auto hz = lowCut ? state.lowCutHz : state.highCutHz;
        const auto prepared = effect.sampleRate();
        return {lowCut ? state.lowCutEnabled : state.highCutEnabled, hz,
                BandLimitKernel::effectiveFrequency(hz, prepared > 0 ? prepared : 48000.)};
    }
    juce::Rectangle<int> glassBounds() const { return {12, getHeight() - 105, getWidth() - 24, 44}; }
    void refresh()
    {
        const auto next = reading();
        if (!shown.changed(next)) return;
        enabled.setButtonText(next.enabled ? "ON" : "OFF");
        repaint(glassBounds());
    }
    void resized() override
    {
        enabled.setBounds(getWidth() - 78, 6, 64, 30);
        frequency.setBounds(12, 40, getWidth() - 24, getHeight() - 150);
        slope.setBounds(12, getHeight() - 39, getWidth() - 24, 30);
    }
    void paint(juce::Graphics& g) override
    {
        panel.paint(g, getLocalBounds(), lowCut, [this](juce::Graphics& dest)
        {
            hifi::chassis(dest, getLocalBounds());
            hifi::label(dest, u(lowCut ? "低切 / HP" : "高切 / LP"), {14, 7, getWidth() - 94, 21}, 14);
            hifi::label(dest, u(lowCut ? "高通滤波" : "低通滤波"), {14, 28, getWidth() - 94, 14}, 10, hifi::muted);
            hifi::label(dest, u("斜率 dB/oct"), {14, getHeight() - 58, getWidth() - 28, 16}, 11, hifi::muted);
            hifi::inset(dest, glassBounds());
        });
        const auto glass = glassBounds();
        if (!g.clipRegionIntersects(glass)) return;
        const auto current = reading();
        shown.painted(current);
        const auto [on, target, effective] = current;
        const auto colour = on ? (lowCut ? juce::Colour(0xffedb97d) : juce::Colour(0xff97d9de)) : hifi::muted;
        if (target != effective)
        {
            hifi::screenLabel(g, u("受采样率限制"), glass.reduced(9, 4).withHeight(17), 11, hifi::muted);
            hifi::screenLabel(g, (on ? u("实际 ") : u("启用后 ")) + hzText(effective),
                {glass.getX() + 9, glass.getY() + 22, glass.getWidth() - 18, 18}, 12, colour);
        }
        else
        {
            const auto action = !on ? u("已关闭") : lowCut ? u("削减低频") : u("削减高频");
            hifi::screenText(g, action, glass.reduced(6, 0), 14, colour, juce::Justification::centred);
        }
    }
private:
    BandLimitProcessor& effect;
    const bool lowCut;
    juce::Slider frequency;
    hifi::PanelSwitch enabled;
    EditorFaceCache<bool> panel;
    ReadoutChange<Reading> shown;
    SlopeSelector slope;
    std::unique_ptr<juce::SliderParameterAttachment> hzAttachment;
    std::unique_ptr<juce::ButtonParameterAttachment> onAttachment;
};
BandLimitEditor::BandLimitEditor(BandLimitProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    for (size_t i = 0; i < cuts.size(); ++i)
    {
        cuts[i] = std::make_unique<CutControls>(owner, i == 0);
        addAndMakeVisible(*cuts[i]);
    }
    setSize(920, 400); refreshResponse(); startTimerHz(8);
}
BandLimitEditor::~BandLimitEditor()
{
    endDrag(); stopTimer(); for (auto& cut : cuts) cut.reset(); setLookAndFeel(nullptr);
}
void BandLimitEditor::timerCallback() { refreshResponse(); }
void BandLimitEditor::refreshResponse()
{
    const auto next = response();
    if (!shown.changed(next)) return;
    for (const auto& cut : cuts) if (cut) cut->refresh();
    repaint(display());
    repaint(status());
}
double BandLimitEditor::displayRate() const noexcept { const auto rate = effect.sampleRate(); return rate > 0 ? rate : 48000; }
juce::Rectangle<float> BandLimitEditor::plot() const
{
    const auto glass = display();
    return {float(glass.getX() + 43), float(glass.getY() + 66),
            float(glass.getWidth() - 70), float(glass.getHeight() - 116)};
}
juce::Point<float> BandLimitEditor::cutPoint(int index) const { return cutPoint(index, response()); }
juce::Point<float> BandLimitEditor::cutPoint(int index, const Response& state) const
{
    const auto area=plot(); const auto& s=state.settings; const double top=std::min(20000.,.45*state.rate());
    const double hz=std::min(double(index==0?s.lowCutHz:s.highCutHz),top);
    const bool enabled=index==0?s.lowCutEnabled:s.highCutEnabled;
    const double db=enabled?BandLimitKernel::responseDb(s,state.rate(),hz):0;
    return {area.getX()+float(std::log(hz/20)/std::log(top/20))*area.getWidth(),
        juce::jlimit(area.getY()+6,area.getBottom()-6,area.getY()+float(-juce::jlimit(-60.,0.,db)/60)*area.getHeight())};
}
BandLimitEditor::Handles BandLimitEditor::handles(const Response& state) const
{
    // The cut points may coincide. Keep a separate grab area for each above the plot.
    Handles result{};
    const auto area = plot().toNearestInt();
    constexpr int width = 68, gap = 6;
    for (int i = 0; i < 2; ++i)
    {
        auto& h = result[i];
        h.point = cutPoint(i, state);
        h.label = juce::Rectangle<int>(width, 24).withCentre({juce::roundToInt(h.point.x), area.getY() - 22});
    }
    const int left = result[0].point.x <= result[1].point.x ? 0 : 1;
    auto& a = result[left].label;
    auto& b = result[1 - left].label;
    if (a.getRight() + gap > b.getX())
    {
        const int centre = (a.getCentreX() + b.getCentreX()) / 2;
        a.setX(centre - gap / 2 - width);
        b.setX(centre + gap / 2);
    }
    const auto glass = display().reduced(10);
    a.setX(juce::jlimit(glass.getX(), glass.getRight() - 2 * width - gap, a.getX()));
    b.setX(juce::jlimit(a.getRight() + gap, glass.getRight() - width, b.getX()));
    return result;
}
int BandLimitEditor::hit(juce::Point<float> p, const Handles& pair)
{
    int result = -1;
    float nearest = 19;
    for (int i = 0; i < 2; ++i)
    {
        if (pair[i].label.toFloat().contains(p)) return i;
        if (const float distance = p.getDistanceFrom(pair[i].point); distance < nearest)
        {
            nearest = distance;
            result = i;
        }
    }
    return result;
}
void BandLimitEditor::mouseMove(const juce::MouseEvent& e)
{
    setMouseCursor(hit(e.position, handles(response())) >= 0
        ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::NormalCursor);
}
void BandLimitEditor::mouseExit(const juce::MouseEvent&)
{
    if (dragging < 0) setMouseCursor(juce::MouseCursor::NormalCursor);
}
void BandLimitEditor::endDrag()
{
    if (dragging < 0) return;
    if (auto* p = parameter(effect, dragging == 0 ? "lowCutHz" : "highCutHz")) p->endChangeGesture();
    dragging = -1;
    setMouseCursor(juce::MouseCursor::NormalCursor);
}
void BandLimitEditor::mouseDown(const juce::MouseEvent& e)
{
    endDrag();
    if (!e.mods.isLeftButtonDown()) return;
    const auto state = response();
    const auto pair = handles(state);
    const int index = hit(e.position, pair);
    if (index < 0) return;
    if (auto* p = parameter(effect, index == 0 ? "lowCutHz" : "highCutHz"))
    {
        dragging = index;
        downX = e.position.x;
        originX = pair[index].point.x;
        originalHz = index == 0 ? state.settings.lowCutHz : state.settings.highCutHz;
        p->beginChangeGesture();
        setMouseCursor(juce::MouseCursor::DraggingHandCursor);
    }
}
void BandLimitEditor::mouseDrag(const juce::MouseEvent& e)
{
    if (dragging < 0) return;
    const auto area = plot();
    const double top = std::min(20000., .45 * displayRate());
    const float delta = e.position.x - downX;
    const auto x = juce::jlimit(0.f, 1.f, (originX + delta - area.getX()) / area.getWidth());
    // Preserve the saved target at the origin, including a target above the rate cap.
    const float hz = delta == 0 ? originalHz : float(20 * std::pow(top / 20, double(x)));
    if (auto* p = parameter(effect, dragging == 0 ? "lowCutHz" : "highCutHz"))
        p->setValueNotifyingHost(p->convertTo0to1(hz));
    refreshResponse();
}
void BandLimitEditor::mouseUp(const juce::MouseEvent& e) { endDrag(); mouseMove(e); }
void BandLimitEditor::mouseDoubleClick(const juce::MouseEvent& e)
{
    endDrag();
    const int i = hit(e.position, handles(response()));
    if (i < 0) return;
    if (auto* p = parameter(effect, i == 0 ? "lowCutHz" : "highCutHz"))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost(p->convertTo0to1(i == 0 ? 20.f : 20000.f));
        p->endChangeGesture();
    }
    refreshResponse();
}
void BandLimitEditor::resized()
{
    const auto centre = display();
    cuts[0]->setBounds(28, centre.getY(), sideWidth(), centre.getHeight());
    cuts[1]->setBounds(centre.getRight() + 10, centre.getY(), sideWidth(), centre.getHeight());
}
void BandLimitEditor::paintFace(juce::Graphics& g, const Response& state)
{
    g.fillAll(hifi::base); hifi::machineShell(g, getLocalBounds().reduced(8), hifi::MachineFinish::aluminium);
    hifi::label(g, "YourRack / BAND LIMIT", {getWidth() - 244, 21, 195, 18}, 10, juce::Colour(0xff41494c));
    hifi::label(g, u("带宽滤波"), {44, 15, 328, 30}, 22, juce::Colour(0xff232a2c));
    const auto glass = display();
    hifi::inset(g, glass);
    hifi::screenLabel(g, u("目标响应 · 非实测"), {glass.getX() + 15, glass.getY() + 7, 131, 18}, 11, hifi::accent);
    const double rate = state.rate(), maxHz = std::min(20000., .45 * rate);
    hifi::screenText(g, juce::String(rate / 1000, 1) + u(state.prepared > 0 ? " kHz · 处理" : " kHz · 预览"),
        {glass.getRight() - 147, glass.getY() + 7, 132, 18}, 11, hifi::muted, juce::Justification::centredRight);
    const auto area=plot();
    const auto x = [&](double hz) { return area.getX() + area.getWidth() * float(std::log(hz / 20) / std::log(maxHz / 20)); };
    const auto y = [&](double db) { return area.getY() + area.getHeight() * float(-juce::jlimit(-60., 0., db) / 60.); };
    for (const int db : {0, -12, -24, -48, -60})
    {
        const auto py = y(db); hifi::screenLine(g, area.getX(), py, area.getRight(), py, hifi::muted.withAlpha(.17f));
        hifi::screenLabel(g, db == 0 ? juce::String("0 dB") : juce::String(db),
                          {glass.getX() + 9, int(py) - 6, 33, 14}, 10, hifi::muted);
    }
    for (const double hz : {20., 100., 1000., 10000.})
    {
        if (hz > maxHz) continue;
        const auto px = x(hz); hifi::screenLine(g, px, area.getY(), px, area.getBottom(), hifi::muted.withAlpha(.13f));
        hifi::screenLabel(g, hz == 20 ? juce::String("20 Hz") : hz < 1000 ? juce::String(int(hz)) : juce::String(int(hz / 1000)) + "k", {int(px) - 5, int(area.getBottom()) + 7, 39, 15}, 10, hifi::muted);
    }
    hifi::inset(g, status());
}
void BandLimitEditor::paint(juce::Graphics& g)
{
    const auto state = response();
    face.paint(g, getLocalBounds(), state.prepared, [&](auto& dest) { paintFace(dest, state); });
    const auto glass = display();
    if (!g.clipRegionIntersects(glass) && !g.clipRegionIntersects(status())) return;
    shown.painted(state);
    const auto& settings = state.settings;
    const double rate = state.rate(), maxHz = std::min(20000., .45 * rate);
    if (g.clipRegionIntersects(glass))
    {
        const auto area=plot();
        const auto x = [&](double hz) { return area.getX() + area.getWidth() * float(std::log(hz / 20) / std::log(maxHz / 20)); };
        const auto y = [&](double db) { return area.getY() + area.getHeight() * float(-juce::jlimit(-60., 0., db) / 60.); };
        juce::Path curve;
        for (int i = 0; i <= 400; ++i)
        {
            const double hz = 20 * std::pow(maxHz / 20, double(i) / 400);
            const auto db = BandLimitKernel::responseDb(settings, rate, hz);
            const float py = y(std::isnan(db) ? -60 : db), px = x(hz);
            if (i == 0) curve.startNewSubPath(px, py); else curve.lineTo(px, py);
        }
        hifi::screenPath(g, curve, hifi::accent, 1.8f);
        const auto pair = handles(state);
        for (int i = 0; i < 2; ++i)
        {
            const auto [point, box] = pair[i];
            const bool on = i == 0 ? settings.lowCutEnabled : settings.highCutEnabled;
            const auto colour = on ? (i == 0 ? juce::Colour(0xffedb97d) : juce::Colour(0xff97d9de)) : hifi::muted;
            const float cx = float(box.getCentreX());
            g.setColour(colour.withAlpha(.55f));
            g.drawLine(cx, float(box.getBottom()), point.x, area.getY() - 2);
            g.drawLine(point.x, area.getY() - 2, point.x, point.y - 5);
            g.setColour(colour.withAlpha(.12f));
            g.fillEllipse(point.x - 12, point.y - 12, 24, 24);
            g.fillRoundedRectangle(box.toFloat(), 5);
            g.setColour(colour.withAlpha(.56f));
            g.drawRoundedRectangle(box.toFloat().reduced(.5f), 5, 1);
            g.setColour(colour);
            g.drawEllipse(point.x - 5, point.y - 5, 10, 10, 1.6f);
            for (const int side : {-1, 1})
            {
                const float x0 = cx + float(side * 23), cy = float(box.getCentreY());
                g.drawLine(x0, cy - 3, x0 + side * 3.f, cy, 1.3f);
                g.drawLine(x0, cy + 3, x0 + side * 3.f, cy, 1.3f);
            }
            hifi::screenText(g, u(i == 0 ? "低切" : "高切"), box, 12, colour, juce::Justification::centred);
        }
    }
    const bool crossed = settings.lowCutEnabled && settings.highCutEnabled
        && BandLimitKernel::effectiveFrequency(settings.lowCutHz, rate) >= BandLimitKernel::effectiveFrequency(settings.highCutHz, rate);
    const auto range = crossed ? u("截止已交叠 · 两端衰减叠加") : u("20 — ") + juce::String(int(maxHz)) + " Hz";
    hifi::screenLabel(g, range, glass.withTrimmedTop(glass.getHeight() - 24).reduced(15, 0),
                      11, crossed ? hifi::copper : hifi::muted);
    if (!g.clipRegionIntersects(status())) return;
    const bool capped = (settings.lowCutEnabled && BandLimitKernel::effectiveFrequency(settings.lowCutHz, rate) != settings.lowCutHz)
        || (settings.highCutEnabled && BandLimitKernel::effectiveFrequency(settings.highCutHz, rate) != settings.highCutHz);
    auto row = status().reduced(14, 0);
    hifi::screenText(g, "Butterworth", row.removeFromRight(128), 11, hifi::muted, juce::Justification::centredRight);
    const bool stopped = !settings.lowCutEnabled && !settings.highCutEnabled;
    hifi::screenLabel(g, capped ? u("受采样率限制，旋钮保留原设定。实际截止频率见旋钮下方。")
        : stopped ? u("低切和高切均已关闭，打开旋钮上方的开关即可启用。")
                  : u("左右拖动低切或高切标签调频率，双击复位。"),
        row, 12, stopped || capped ? hifi::accent : hifi::muted);
}
juce::String BandLimitEditor::screenshot(const juce::File& file)
{
    timerCallback();
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create band-limit screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write band-limit screenshot.";
}
}
