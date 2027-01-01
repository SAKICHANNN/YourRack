#include "ChannelAlignmentEditor.h"
#include "ParameterText.h"
#include "SignalMeterStyle.h"
#include <cmath>

namespace aura
{
namespace
{
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
}
class ChannelAlignmentEditor::Knob final : public juce::Component
{
public:
    Knob(juce::RangedAudioParameter& parameter, ChannelAlignmentProcessor& effect, bool precision)
    {
        title = parameter.getParameterID().contains("Gain") ? u("增益  /  dB") : u("延迟  /  ms");
        slider.setComponentID(parameter.getParameterID()); slider.setTitle(parameter.getName(128));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 112, 26);
        slider.setDoubleClickReturnValue(true, parameter.convertFrom0to1(parameter.getDefaultValue()));
        slider.setTooltip(parameter.getName(128) + u(precision
            ? " · 双击恢复默认值；延迟支持亚采样，调整约20ms淡变，可能暂时改变频响。FIR插值可能提高采样峰值，请保留电平余量。"
            : " · 双击复位。延迟稳定后取最近整采样，约 20 ms 过渡中频响可能短暂变化。"));
        if(parameter.getParameterID().contains("Gain"))
        {
            hifi::installSignalMeter(slider);slider.getProperties().set("auraLocalSignalMeter",true);
            const size_t channel=parameter.getParameterID()=="leftGainDb"?0:1;
            slider.setSignalSource([&effect,channel]
            {
                return MeteredSlider::SignalReading(effect.outputDisplayPeak(channel), effect.outputSamplePeak(channel));
            });
            slider.setTooltip(slider.getTooltip()+u(" · 灯环显示本声道处理后峰值（dBFS），不含机柜输出微调"));
        }
        addAndMakeVisible(slider);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        configureParameterText(slider, parameter);
    }
    void resized() override { slider.setBounds(6, 25, getWidth() - 12, getHeight() - 29); }
    void paint(juce::Graphics& g) override
    { g.setColour(hifi::muted); g.setFont(juce::Font(juce::FontOptions(11))); hifi::glowText(g, title, {0, 0, getWidth(), 22}, g.getCurrentFont(), hifi::muted, juce::Justification::centred); }
private:
    juce::String title;
    MeteredSlider slider;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
};
// A second view of the same parameter. The existing knob owns precise
// numeric entry and the track uses JUCE's usual continuous host gestures.
class ChannelAlignmentEditor::DelayTrack final : public juce::Slider
{
public:
    DelayTrack(juce::RangedAudioParameter& parameter, bool left)
        : light(left ? juce::Colour(0xffefb477) : juce::Colour(0xff8dd4c5))
    {
        setComponentID(parameter.getParameterID() + "Track");
        setTitle(u(left ? "左声道延迟" : "右声道延迟"));
        setTooltip(u("左右拖动调节延迟，双击回到零。也可点击上方旋钮的数值精确输入。"));
        setSliderStyle(LinearHorizontal);
        setTextBoxStyle(NoTextBox, true, 0, 0);
        setScrollWheelEnabled(false);
        setSliderSnapsToMousePosition(false);
        setWantsKeyboardFocus(true);
        setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, *this);
        setDoubleClickReturnValue(true, 0.);
        setTextValueSuffix(" ms");
        setNumDecimalPlacesToDisplay(3);
    }

    void resized() override
    {
        juce::Slider::resized();
        // Relative dragging avoids the first click of a double-click moving
        // the sound. One pixel of travel still follows one pixel of the rail.
        setMouseDragSensitivity(juce::jmax(1, juce::roundToInt(getPositionOfValue(getMaximum())
                                                            - getPositionOfValue(getMinimum()))));
    }

    void mouseEnter(const juce::MouseEvent& e) override { juce::Slider::mouseEnter(e); repaint(); }
    void mouseExit(const juce::MouseEvent& e) override { juce::Slider::mouseExit(e); repaint(); }
    void focusGained(FocusChangeType c) override { juce::Slider::focusGained(c); repaint(); }
    void focusLost(FocusChangeType c) override { juce::Slider::focusLost(c); repaint(); }

    void paint(juce::Graphics& g) override
    {
        const bool focus = hasKeyboardFocus(false);
        const auto t = hifi::controlPose(*this, isMouseOver() || focus, isMouseButtonDown());
        const auto y = getHeight() * .5f;
        const auto from = getPositionOfValue(getMinimum()), to = getPositionOfValue(getMaximum());
        const auto at = getPositionOfValue(getValue());
        for (int tick = 0; tick <= 20; ++tick)
        {
            const auto x = from + (to - from) * float(tick) / 20.f;
            const bool major = tick % 5 == 0;
            g.setColour(hifi::ink.withAlpha(major ? .52f : .22f));
            g.drawLine(x, y - (major ? 9.f : 6.f), x, y + (major ? 9.f : 6.f));
        }
        const juce::Rectangle<float> slot(from, y - 3.f, to - from, 6.f);
        g.setColour(juce::Colour(0xff0a0b0a)); g.fillRoundedRectangle(slot, 3.f);
        g.setColour(hifi::ink.withAlpha(.19f)); g.drawRoundedRectangle(slot, 3.f, 1.f);
        hifi::screenLine(g, from, y, at, y, light, 2.f);
        const auto marker = juce::Rectangle<float>(14.f + 2.f * t.light, 21.f - 3.f * t.press).withCentre({at, y});
        g.setColour(light.withAlpha(.16f + .22f * t.light));
        g.fillRoundedRectangle(marker.expanded(3.f, 2.f), 5.f);
        juce::ColourGradient metal(juce::Colour(0xfff4f2ed), marker.getTopLeft(),
                                   juce::Colour(0xff5b5855), marker.getBottomLeft(), false);
        metal.addColour(.45, juce::Colour(0xff999894));
        g.setGradientFill(metal); g.fillRoundedRectangle(marker, 2.f);
        g.setColour(juce::Colour(0xff242321)); g.fillRect(at - 2.f, y - 7.f, 4.f, 14.f);
        hifi::screenLine(g, at, y - 6.f, at, y + 6.f, light, 1.5f);
        if (focus)
        {
            g.setColour(light);
            g.drawRoundedRectangle(getLocalBounds().reduced(1).toFloat(), 4.f, 1.f);
        }
    }
private:
    const juce::Colour light;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
};

ChannelAlignmentEditor::ChannelAlignmentEditor(ChannelAlignmentProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    for (const auto* id : {"leftGainDb", "leftDelayMs", "rightGainDb", "rightDelayMs"})
        for (auto* p : owner.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == id)
            { auto knob = std::make_unique<Knob>(*ranged, owner, owner.isPrecisionAlignment()); addAndMakeVisible(*knob); knobs.push_back(std::move(knob)); }
    for (size_t ch = 0; ch < 2; ++ch)
    {
        const juce::String delay = ch == 0 ? "leftDelayMs" : "rightDelayMs";
        for (auto* p : owner.getParameters())
            if (auto* parameter = dynamic_cast<juce::RangedAudioParameter*>(p); parameter && parameter->getParameterID() == delay)
            {
                auto& track = timing[ch];
                track = std::make_unique<DelayTrack>(*parameter, ch == 0);
                track->onValueChange = [this, ch] { repaint(delayReading(int(ch)).expanded(2)); };
                addAndMakeVisible(*track);
            }
        const juce::String id = ch == 0 ? "leftInvert" : "rightInvert";
        invert[ch].setComponentID(id); invert[ch].setButtonText(u("反转极性"));
        invert[ch].setTitle(u(ch == 0 ? "反转左声道极性" : "反转右声道极性"));
        invert[ch].setTooltip(u("只反转本声道极性。约 20 ms 平滑过渡。"));
        addAndMakeVisible(invert[ch]);
        for (auto* p : owner.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == id)
                invertAttachments[ch] = std::make_unique<juce::ButtonParameterAttachment>(*ranged, invert[ch]);
    }
    neutral.setComponentID("alignmentNeutral"); neutral.setTooltip(u("两声道增益、延迟及极性恢复直通；不改变混音台或设备设置。"));
    neutral.onClick = [this]
    {
        for (auto* p : effect.getParameters())
        { p->beginChangeGesture(); p->setValueNotifyingHost(p->getDefaultValue()); p->endChangeGesture(); }
    };
    if (!owner.isPrecisionAlignment())
    {
        profile.setComponentID("alignmentProfile");
        profile.setTooltip(u("保存或加载声道校准参数文件（.chn）。文件可用于兼容的 APO 配置准备。"));
        profile.onClick = [this] { showProfileMenu(); };
        addAndMakeVisible(profile);
    }
    displayedRate = owner.preparedSampleRate();
    addAndMakeVisible(neutral); setSize(860, 420); startTimerHz(8);
}
ChannelAlignmentEditor::~ChannelAlignmentEditor()
{
    stopTimer(); for (auto& attachment : invertAttachments) attachment.reset();
    for (auto& track : timing) track.reset();
    knobs.clear(); setLookAndFeel(nullptr);
}
namespace
{
struct CalibrationLayout
{
    using Box = juce::Rectangle<int>;
    Box title, rate, file, clear, channel[2], screen, note;
    explicit CalibrationLayout(Box bounds)
    {
        auto face = bounds.withSizeKeepingCentre(juce::jmin(1180, bounds.getWidth() - 48),
                                                 juce::jmin(540, bounds.getHeight() - 32));
        auto header = face.removeFromTop(34);
        clear = header.removeFromRight(108);
        header.removeFromRight(8);
        file = header.removeFromRight(116);
        title = header.removeFromLeft(162);
        rate = header.withTrimmedRight(8);
        face.removeFromTop(8);
        note = face.removeFromBottom(22);
        face.removeFromBottom(4);
        screen = face.removeFromBottom(juce::jlimit(104, 136, face.getHeight() / 3));
        face.removeFromBottom(8);
        channel[0] = face.removeFromLeft((face.getWidth() - 12) / 2);
        channel[1] = face.withTrimmedLeft(12);
    }
    Box row(int ch) const
    {
        const auto rows = screen.reduced(14, 5).withTrimmedTop(24);
        return rows.withHeight(rows.getHeight() / 2).translated(0, ch * (rows.getHeight() / 2));
    }
    Box track(int ch) const { return row(ch).withTrimmedLeft(56).withTrimmedRight(192); }
    Box reading(int ch) const { return row(ch).withTrimmedLeft(row(ch).getWidth() - 186); }
    Box axis() const { return screen.reduced(14, 5).withHeight(24); }
};
}
juce::Rectangle<int> ChannelAlignmentEditor::delayReading(int channel) const
{
    return CalibrationLayout(getLocalBounds()).reading(channel);
}
void ChannelAlignmentEditor::resized()
{
    const CalibrationLayout p(getLocalBounds());
    profile.setBounds(p.file);
    neutral.setBounds(p.clear);
    for (size_t ch = 0; ch < 2; ++ch)
    {
        auto column = p.channel[ch].reduced(10, 4);
        auto strip = column.removeFromTop(32);
        invert[ch].setBounds(strip.removeFromRight(152));
        auto left = column.removeFromLeft(column.getWidth() / 2);
        if (ch * 2 + 1 < knobs.size())
        {
            knobs[ch * 2]->setBounds(left);
            knobs[ch * 2 + 1]->setBounds(column);
        }
        if (timing[ch]) timing[ch]->setBounds(p.track(int(ch)));
    }
}
void ChannelAlignmentEditor::timerCallback()
{
    const auto rate = effect.preparedSampleRate();
    if (rate == displayedRate) return;
    displayedRate = rate;
    const CalibrationLayout p(getLocalBounds());
    repaint(p.rate);
    for (int ch : {0, 1}) repaint(p.reading(ch));
}
void ChannelAlignmentEditor::paintPanel(juce::Graphics& g)
{
    const CalibrationLayout p(getLocalBounds());
    g.fillAll(hifi::base);
    hifi::chassis(g, getLocalBounds().reduced(10));
    hifi::label(g, u(effect.isPrecisionAlignment() ? "精细时差校准" : "声道校准"), p.title, 21);
    hifi::inset(g, p.screen);
    for (int ch : {0, 1})
    {
        const auto colour = ch == 0 ? juce::Colour(0xffefb477) : juce::Colour(0xff8dd4c5);
        hifi::chassis(g, p.channel[ch]);
        hifi::label(g, u(ch == 0 ? "L   左声道" : "R   右声道"),
                    p.channel[ch].reduced(16, 4).withHeight(32).withWidth(116), 15, colour);
        hifi::screenLabel(g, u(ch == 0 ? "左  L" : "右  R"), p.row(ch).withWidth(50), 13, colour);
    }
    const auto axis = p.axis();
    hifi::screenLabel(g, u("延迟"), axis.withWidth(48), 13, hifi::ink);
    if (const auto* track = timing.front().get())
        for (int ms : {0, 5, 10, 15, 20})
        {
            const auto x = track->getX() + juce::roundToInt(track->getPositionOfValue(ms));
            hifi::screenText(g, juce::String(ms), {x - 17, axis.getY(), 34, axis.getHeight()},
                             12, hifi::muted, juce::Justification::centred);
        }
    hifi::screenText(g, u("目标帧数  /  毫秒"), axis.withTrimmedLeft(axis.getWidth() - 186),
                     12, hifi::muted, juce::Justification::centredRight);
}
void ChannelAlignmentEditor::paint(juce::Graphics& g)
{
    const bool precision = effect.isPrecisionAlignment();
    const CalibrationLayout p(getLocalBounds());
    panel.paint(g, getLocalBounds(), precision, [this](auto& dest) { paintPanel(dest); });
    const auto rate = displayedRate > 0 ? displayedRate : 48000.;
    if (g.clipRegionIntersects(p.rate))
    {
        const auto caption = u(precision ? "亚采样" : "整采样") + u("  ·  ") + juce::String(rate / 1000., 1)
            + u(displayedRate > 0 ? " kHz" : " kHz 预览");
        hifi::screenLabel(g, caption, p.rate, 12, hifi::muted);
    }
    for (int ch : {0, 1})
    {
        if (!timing[size_t(ch)] || !g.clipRegionIntersects(p.reading(ch))) continue;
        const auto ms = float(timing[size_t(ch)]->getValue());
        const auto frames = precision ? FractionalAlignmentKernel::targetDelaySamples(ms, rate)
                                      : double(ChannelAlignmentKernel::delaySamples(ms, rate));
        const auto reading = (precision ? juce::String(frames, 3) : juce::String(std::llround(frames)))
            + u(" 帧  /  ") + juce::String(frames * 1000. / rate, 3) + " ms";
        hifi::screenText(g, reading, p.reading(ch), 14, hifi::ink, juce::Justification::centredRight);
    }
    if (g.clipRegionIntersects(p.note))
    {
        const auto hint = u(precision ? "拖动延迟条微调时差。FIR 公共延迟 64 个内部采样计入补偿，左右时差保留。"
                                      : "拖动延迟条或点击旋钮下方的数值调整。双击单个控件复位。");
        hifi::screenText(g, profileNotice.isNotEmpty() ? profileNotice : hint, p.note, 12,
                         profileNotice.isNotEmpty() ? hifi::ink : hifi::muted, juce::Justification::centred);
    }
}
juce::String ChannelAlignmentEditor::saveProfile(const juce::File& file) const
{
    if (effect.isPrecisionAlignment()) return u("精细时差校准使用不同算法，不能保存为整采样校准文件。");
    std::array<std::uint8_t, ChannelAlignmentKernel::stateSize> bytes{};
    if (!ChannelAlignmentKernel::encodeState(effect.settings(), bytes)) return u("当前校准参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(bytes.data(), bytes.size())) return u("无法写入校准文件。");
        stream->flush();
        if (stream->getStatus().failed()) return u("校准文件写入未完成。");
    }
    if (!temporary.overwriteTargetFileWithTemporary()) return u("无法替换校准文件，请检查路径权限。");
    return {};
}
juce::String ChannelAlignmentEditor::loadProfile(const juce::File& file)
{
    if (effect.isPrecisionAlignment()) return u("整采样校准文件与精细时差校准不兼容。");
    auto stream = file.createInputStream();
    std::array<std::uint8_t, ChannelAlignmentKernel::stateSize> bytes{};
    std::uint8_t extra = 0;
    ChannelAlignmentSettings candidate;
    if (!stream || stream->read(bytes.data(), int(bytes.size())) != int(bytes.size()) || stream->read(&extra, 1) != 0
        || !ChannelAlignmentKernel::decodeState(bytes.data(), bytes.size(), candidate))
        return u("校准文件无效或版本不支持，当前参数保持不变。");

    // The same live parameter path as the knobs preserves processing history
    // and lets the existing gain, delay and polarity ramps take effect.
    for (auto* p : effect.getParameters()) p->beginChangeGesture();
    effect.setParameterPlain("leftGainDb", candidate.leftGainDb);
    effect.setParameterPlain("rightGainDb", candidate.rightGainDb);
    effect.setParameterPlain("leftDelayMs", candidate.leftDelayMs);
    effect.setParameterPlain("rightDelayMs", candidate.rightDelayMs);
    effect.setParameterPlain("leftInvert", float(candidate.leftInvert));
    effect.setParameterPlain("rightInvert", float(candidate.rightInvert));
    for (auto* p : effect.getParameters()) p->endChangeGesture();
    return {};
}
void ChannelAlignmentEditor::showProfileMenu()
{
    if (profileChooser || effect.isPrecisionAlignment()) return;
    juce::PopupMenu menu;
    menu.addItem(1, u("加载校准文件…"));
    menu.addItem(2, u("保存校准文件…"));
    juce::Component::SafePointer<ChannelAlignmentEditor> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&profile), [safe](int choice)
    { if (safe && (choice == 1 || choice == 2)) safe->chooseProfile(choice == 2); });
}
void ChannelAlignmentEditor::chooseProfile(bool save)
{
    if (profileChooser || effect.isPrecisionAlignment()) return;
    profileChooser = std::make_unique<juce::FileChooser>(save ? u("保存校准文件") : u("加载校准文件"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("YourRack-calibration.chn"),
        "*.chn", true, false, this);
    juce::Component::SafePointer<ChannelAlignmentEditor> safe(this);
    const int chooserFlags = juce::FileBrowserComponent::canSelectFiles | (save
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
        : juce::FileBrowserComponent::openMode);
    profileChooser->launchAsync(chooserFlags, [safe, save](const juce::FileChooser& chooser)
    {
        if (!safe) return;
        if (const auto chosen = chooser.getResult(); chosen != juce::File())
        {
            const auto error = save ? safe->saveProfile(chosen) : safe->loadProfile(chosen);
            safe->profileNotice = error.isNotEmpty() ? error : save ? u("校准文件已保存") : u("已加载校准参数");
            safe->repaint();
        }
        juce::MessageManager::callAsync([safe] { if (safe) safe->profileChooser.reset(); });
    });
}
juce::String ChannelAlignmentEditor::screenshot(const juce::File& file)
{
    timerCallback();
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create alignment screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write alignment screenshot.";
}
}
