#include "BandLimitEditor.h"
#include "ParameterText.h"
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
    SlopeSelector() = default;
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
        refresh();
    }
    void refresh()
    {
        const auto settings = effect.settings(); const bool on = lowCut ? settings.lowCutEnabled : settings.highCutEnabled;
        enabled.setButtonText(on ? "ON" : "OFF");
        repaint();
    }
    void resized() override
    {
        enabled.setBounds(getWidth() - 78, 7, 64, 26);
        frequency.setBounds(14, 40, getWidth() - 28, 140);
        slope.setBounds(14, 252, getWidth() - 28, 30);
    }
    void paint(juce::Graphics& g) override
    {
        hifi::chassis(g, getLocalBounds());
        hifi::label(g, u(lowCut ? "低切 / HP" : "高切 / LP"), {14, 7, 118, 21}, 14);
        hifi::label(g, u(lowCut ? "削减低频" : "削减高频"), {14, 28, 118, 14}, 10, hifi::muted);
        hifi::label(g, u("斜率 dB/oct"), {14, 234, getWidth() - 28, 16}, 10, hifi::muted);
        const auto settings = effect.settings(); const bool on = lowCut ? settings.lowCutEnabled : settings.highCutEnabled;
        const auto target = lowCut ? settings.lowCutHz : settings.highCutHz;
        const auto prepared = effect.sampleRate(); const auto rate = prepared > 0 ? prepared : 48000;
        const auto effective = BandLimitKernel::effectiveFrequency(target, rate);
        const auto colour = on ? hifi::accent : hifi::muted;
        const juce::Rectangle<int> glass(14, 186, getWidth() - 28, 44);
        hifi::inset(g, glass);
        hifi::screenLabel(g, u("目标 ") + hzText(target), glass.reduced(9, 5).withHeight(17), 10, colour);
        hifi::screenLabel(g, (on ? u("有效 ") : u("启用后 ")) + hzText(effective),
            {glass.getX() + 9, glass.getY() + 23, glass.getWidth() - 18, 16}, 10, colour);
    }
private:
    BandLimitProcessor& effect;
    const bool lowCut;
    juce::Slider frequency;
    juce::TextButton enabled;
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
    setSize(920, 416); startTimerHz(15);
}
BandLimitEditor::~BandLimitEditor()
{
    endDrag(); stopTimer(); for (auto& cut : cuts) cut.reset(); setLookAndFeel(nullptr);
}
void BandLimitEditor::timerCallback() { for (auto& cut : cuts) cut->refresh(); repaint(); }
double BandLimitEditor::displayRate() const noexcept { const auto rate = effect.sampleRate(); return rate > 0 ? rate : 48000; }
juce::Rectangle<float> BandLimitEditor::plot() const { return {301,124,float(getWidth()-584),174}; }
juce::Point<float> BandLimitEditor::cutPoint(int index) const
{
    const auto area=plot(); const auto s=effect.settings(); const double top=std::min(20000.,.45*displayRate());
    const double hz=std::min(double(index==0?s.lowCutHz:s.highCutHz),top);
    const bool enabled=index==0?s.lowCutEnabled:s.highCutEnabled;
    const double db=enabled?BandLimitKernel::responseDb(s,displayRate(),hz):0;
    return {area.getX()+float(std::log(hz/20)/std::log(top/20))*area.getWidth(),
        juce::jlimit(area.getY()+6,area.getBottom()-6,area.getY()+float(-juce::jlimit(-60.,0.,db)/60)*area.getHeight())};
}
void BandLimitEditor::endDrag()
{
    if(dragging>=0) if(auto* p=parameter(effect,dragging==0?"lowCutHz":"highCutHz"))p->endChangeGesture();
    dragging=-1; setMouseCursor(juce::MouseCursor::NormalCursor);
}
void BandLimitEditor::mouseDown(const juce::MouseEvent& e)
{
    endDrag(); if(!e.mods.isLeftButtonDown())return;
    float nearest=19;
    for(int i=0;i<2;++i)if(const auto distance=e.position.getDistanceFrom(cutPoint(i));distance<nearest)
    {nearest=distance;dragging=i;}
    if(dragging>=0)if(auto* p=parameter(effect,dragging==0?"lowCutHz":"highCutHz"))
    {p->beginChangeGesture();setMouseCursor(juce::MouseCursor::DraggingHandCursor);}
}
void BandLimitEditor::mouseDrag(const juce::MouseEvent& e)
{
    if(dragging<0)return;
    const auto area=plot(); const double top=std::min(20000.,.45*displayRate());
    const float hz=float(20*std::pow(top/20,juce::jlimit(0.,1.,double((e.position.x-area.getX())/area.getWidth()))));
    if(auto* p=parameter(effect,dragging==0?"lowCutHz":"highCutHz"))p->setValueNotifyingHost(p->convertTo0to1(hz));
    repaint();
}
void BandLimitEditor::mouseUp(const juce::MouseEvent&) { endDrag(); }
void BandLimitEditor::mouseDoubleClick(const juce::MouseEvent& e)
{
    endDrag();
    for(int i=0;i<2;++i)if(e.position.getDistanceFrom(cutPoint(i))<19)
    {
        if(auto* p=parameter(effect,i==0?"lowCutHz":"highCutHz"))
        {p->beginChangeGesture();p->setValueNotifyingHost(p->convertTo0to1(i==0?20.f:20000.f));p->endChangeGesture();}
        repaint();break;
    }
}
void BandLimitEditor::resized()
{
    cuts[0]->setBounds(28, 58, 216, 292);
    cuts[1]->setBounds(getWidth() - 244, 58, 216, 292);
}
void BandLimitEditor::paint(juce::Graphics& g)
{
    g.fillAll(hifi::base); hifi::machineShell(g, getLocalBounds().reduced(8), hifi::MachineFinish::aluminium);
    hifi::label(g, "YourRack / BAND LIMIT", {594, 24, 280, 18}, 10, juce::Colour(0xff41494c));
    hifi::label(g, u("带宽滤波"), {46, 18, 350, 30}, 22, juce::Colour(0xff232a2c));
    const juce::Rectangle<int> glass(256, 58, getWidth() - 512, 292);
    hifi::inset(g, glass);
    hifi::screenLabel(g, u("目标响应 · 非实测"), glass.reduced(18, 12).withHeight(19), 11, hifi::accent);
    const double rate = displayRate(), maxHz = std::min(20000., .45 * rate);
    hifi::screenLabel(g, juce::String(rate / 1000, 1) + u(effect.sampleRate() > 0 ? " kHz · 处理采样率" : " kHz · 预览采样率"),
        {272, 91, glass.getWidth() - 36, 17}, 10, hifi::muted);
    const auto area=plot();
    const auto x = [&](double hz) { return area.getX() + area.getWidth() * float(std::log(hz / 20) / std::log(maxHz / 20)); };
    const auto y = [&](double db) { return area.getY() + area.getHeight() * float(-juce::jlimit(-60., 0., db) / 60.); };
    for (const int db : {0, -12, -24, -48, -60})
    {
        const auto py = y(db); hifi::screenLine(g, area.getX(), py, area.getRight(), py, hifi::muted.withAlpha(.17f));
        hifi::screenLabel(g, juce::String(db), {265, int(py) - 6, 31, 14}, 10, hifi::muted);
    }
    for (const double hz : {20., 100., 1000., 10000.})
    {
        const auto px = x(hz); hifi::screenLine(g, px, area.getY(), px, area.getBottom(), hifi::muted.withAlpha(.13f));
        hifi::screenLabel(g, hz < 1000 ? juce::String(int(hz)) : juce::String(int(hz / 1000)) + "k", {int(px) - 5, 306, 39, 15}, 10, hifi::muted);
    }
    hifi::screenLabel(g, "dB", {270, 109, 27, 14}, 10, hifi::muted);
    hifi::screenLabel(g, "Hz", {int(area.getRight()) - 14, 311, 25, 14}, 10, hifi::muted);
    const auto settings = effect.settings(); juce::Path response;
    for (int i = 0; i <= 400; ++i)
    {
        const double hz = 20 * std::pow(maxHz / 20, double(i) / 400);
        const auto db = BandLimitKernel::responseDb(settings, rate, hz);
        const float py = y(std::isnan(db) ? -60 : db), px = x(hz);
        if (i == 0) response.startNewSubPath(px, py); else response.lineTo(px, py);
    }
    hifi::screenPath(g, response, hifi::accent, 1.8f);
    for(int i=0;i<2;++i)
    {
        const auto point=cutPoint(i); const auto colour=(i==0?settings.lowCutEnabled:settings.highCutEnabled)?hifi::accent:hifi::muted;
        g.setColour(colour.withAlpha(.12f));g.fillEllipse(point.x-12,point.y-12,24,24);
        g.setColour(colour);g.drawEllipse(point.x-5,point.y-5,10,10,1.5f);
        hifi::screenLabel(g,i==0?"L":"H",{int(point.x)-5,int(point.y)+9,18,16},9,colour);
    }
    const bool crossed = settings.lowCutEnabled && settings.highCutEnabled
        && BandLimitKernel::effectiveFrequency(settings.lowCutHz, rate) >= BandLimitKernel::effectiveFrequency(settings.highCutHz, rate);
    hifi::screenLabel(g, crossed ? u("截止已交叠 · 两端衰减叠加，设置保持") : "20 — " + juce::String(int(maxHz)) + " Hz",
        {272, 331, glass.getWidth() - 36, 15}, 10, crossed ? hifi::copper : hifi::muted);
    const juce::Rectangle<int> strip(28, 358, getWidth() - 56, 40); hifi::inset(g, strip);
    hifi::screenLabel(g, u(settings.lowCutEnabled ? "低切 开" : "低切 关") + "  /  " + u(settings.highCutEnabled ? "高切 开" : "高切 关")
        , {46, 362, getWidth() - 230, 17}, 11, hifi::accent);
    hifi::screenLabel(g, "Butterworth", {getWidth() - 180, 363, 134, 15}, 10, hifi::muted);
    const bool capped = (settings.lowCutEnabled && BandLimitKernel::effectiveFrequency(settings.lowCutHz, rate) != settings.lowCutHz)
        || (settings.highCutEnabled && BandLimitKernel::effectiveFrequency(settings.highCutHz, rate) != settings.highCutHz);
    hifi::screenLabel(g, capped ? u("截止受采样率限制 · 以各端有效频率为准")
        : u("拖 L / H 调截止 · 双击复位 · 开关与斜率保持"),
        {46, 381, getWidth() - 92, 14}, 10, hifi::muted);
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
