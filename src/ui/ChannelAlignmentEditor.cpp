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
        title = parameter.getParameterID().contains("Gain") ? u("增益 / GAIN") : u("延迟 / DELAY");
        slider.setComponentID(parameter.getParameterID()); slider.setTitle(parameter.getName(128));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 112, 26);
        slider.setDoubleClickReturnValue(true, parameter.convertFrom0to1(parameter.getDefaultValue()));
        slider.setTooltip(parameter.getName(128) + u(precision
            ? " · 双击恢复默认值；延迟支持亚采样，调整约20ms淡变，可能暂时改变频响。FIR插值可能提高采样峰值，请保留电平余量。"
            : " · 双击恢复默认值；延迟稳定后取最近整采样。"));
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
ChannelAlignmentEditor::ChannelAlignmentEditor(ChannelAlignmentProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    for (const auto* id : {"leftGainDb", "leftDelayMs", "rightGainDb", "rightDelayMs"})
        for (auto* p : owner.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == id)
            { auto knob = std::make_unique<Knob>(*ranged, owner, owner.isPrecisionAlignment()); addAndMakeVisible(*knob); knobs.push_back(std::move(knob)); }
    for (size_t ch = 0; ch < 2; ++ch)
    {
        const juce::String id = ch == 0 ? "leftInvert" : "rightInvert";
        invert[ch].setComponentID(id); invert[ch].setButtonText(u("反转极性 / INVERT"));
        invert[ch].setTooltip(u("只反转本声道极性；不是频率相关相位补偿。约20ms平滑过渡。"));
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
    addAndMakeVisible(neutral); setSize(900, 660); startTimerHz(15);
}
ChannelAlignmentEditor::~ChannelAlignmentEditor()
{
    stopTimer(); for (auto& attachment : invertAttachments) attachment.reset();
    knobs.clear(); setLookAndFeel(nullptr);
}
void ChannelAlignmentEditor::resized()
{
    profile.setBounds(getWidth() - 172, 24, 140, 24);
    neutral.setBounds(getWidth() - 172, 52, 140, 32);
    const int channelWidth = (getWidth() - 80) / 2;
    for (size_t ch = 0; ch < 2; ++ch)
    {
        const int x = 32 + int(ch) * (channelWidth + 16);
        for (size_t k = 0; k < 2; ++k)
            if (ch * 2 + k < knobs.size()) knobs[ch * 2 + k]->setBounds(x + 12 + int(k) * (channelWidth - 24) / 2,
                151, (channelWidth - 24) / 2, 175);
        invert[ch].setBounds(x + 22, 344, channelWidth - 44, 28);
    }
}
void ChannelAlignmentEditor::paint(juce::Graphics& g)
{
    g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
    const bool precision = effect.isPrecisionAlignment();
    hifi::label(g, precision ? "YourRack / PRECISION ALIGNMENT" : "YourRack / SPEAKER ALIGNMENT", {32, 25, 560, 18}, 10, hifi::accent);
    hifi::label(g, u(precision ? "精细时差校准 / Precision Alignment" : "声道校准 / Channel Alignment"), {32, 53, getWidth() - 220, 34}, 26);
    const int channelWidth = (getWidth() - 80) / 2;
    const double prepared = effect.preparedSampleRate(), rate = prepared > 0 ? prepared : 48000;
    const auto settings = effect.settings();
    std::array<double, 2> targetMs{};
    for (size_t ch = 0; ch < 2; ++ch)
    {
        const int x = 32 + int(ch) * (channelWidth + 16);
        hifi::chassis(g, {x, 107, channelWidth, 281});
        hifi::label(g, ch == 0 ? "01 / LEFT" : "02 / RIGHT", {x + 22, 120, channelWidth - 44, 20}, 11, hifi::accent);
        const auto delayMs = ch == 0 ? settings.leftDelayMs : settings.rightDelayMs;
        const double frames = precision ? FractionalAlignmentKernel::targetDelaySamples(delayMs, rate)
                                        : double(ChannelAlignmentKernel::delaySamples(delayMs, rate));
        targetMs[ch] = juce::jmax(0., frames) * 1000 / rate;
    }
    hifi::inset(g, {32, 406, getWidth() - 64, 164});
    hifi::label(g, precision ? "STABLE TARGET / FRACTIONAL-SAMPLE DELAY" : "STABLE TARGET / INTEGER-SAMPLE DELAY",
        {50, 419, getWidth() - 100, 19}, 10, hifi::accent);
    hifi::label(g, juce::String(rate / 1000, 1) + (prepared > 0 ? u(" kHz · 准备采样率") : u(" kHz · 未准备预览")),
        {50, 444, getWidth() - 100, 18}, 10, hifi::muted);
    const float left = 138, span = float(getWidth() - (precision ? 380 : 328));
    hifi::label(g, "0", {int(left) - 3, 467, 32, 13}, 9, hifi::muted);
    hifi::label(g, "20 ms", {int(left + span) - 34, 467, 46, 13}, 9, hifi::muted);
    for (size_t ch = 0; ch < 2; ++ch)
    {
        const float y = 493 + float(ch) * 37;
        hifi::label(g, ch == 0 ? "LEFT" : "RIGHT", {50, int(y) - 9, 70, 18}, 10, hifi::muted);
        g.setColour(hifi::muted.withAlpha(.3f)); g.drawLine(left, y, left + span, y, 1);
        const float position = left + span * float(targetMs[ch] / 20);
        g.setColour(hifi::accent); g.drawLine(position, y - 8, position, y + 8, 2);
        hifi::label(g, (precision ? juce::String(targetMs[ch] * rate / 1000, 3)
                                 : juce::String(std::llround(targetMs[ch] * rate / 1000)))
                + u(" 帧 / ") + juce::String(targetMs[ch], 3) + " ms",
            {getWidth() - (precision ? 220 : 165), int(y) - 9, precision ? 180 : 125, 18}, 10, hifi::ink);
    }
    hifi::label(g, u("0–20 ms · 目标位置，非测量曲线 · 调整期间约20ms交叉淡化可能暂时改变频响"),
        {32, 586, getWidth() - 64, 18}, 11, hifi::muted);
    hifi::label(g, u(precision ? "129-tap FIR · 公共64内部采样参与PDC，相对时差保留 · 非自动声学校准"
                             : "建议放在MASTER末端 · 校准延迟不参与并行PDC抵消 · 无自动测量 / 房间校正"),
        {32, 615, getWidth() - 64, 18}, 11, hifi::muted);
    if (profileNotice.isNotEmpty())
        hifi::label(g, profileNotice, {32, 637, getWidth() - 64, 16}, 11, hifi::ink);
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
    const int flags = juce::FileBrowserComponent::canSelectFiles | (save
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
        : juce::FileBrowserComponent::openMode);
    profileChooser->launchAsync(flags, [safe, save](const juce::FileChooser& chooser)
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
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create alignment screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write alignment screenshot.";
}
}
