#include "CrossfeedEditor.h"
#include "ParameterText.h"
#include "SignalMeterStyle.h"
#include <cmath>

namespace aura
{
namespace
{
juce::String u(const char* value) { return juce::String::fromUTF8(value); }
const juce::Colour crossColour(0xff91b3ab);
}
class CrossfeedEditor::Knob final : public juce::Component
{
public:
    explicit Knob(juce::RangedAudioParameter& parameter)
    {
        const auto id = parameter.getParameterID();
        title = id == "feed" ? u("串音量 / FEED") : id == "cutoffHz" ? u("对侧低通 / Hz")
            : id == "delayMs" ? u("额外时差 / ms") : u("输出衰减 / dB");
        if(id == "trimDb") hifi::installSignalMeter(slider);
        slider.setComponentID(id); slider.setTitle(title);
        slider.setTooltip(title + u(" · 双击恢复默认值")
            + (id == "trimDb" ? u(" · 灯环显示本机器输出峰值（dBFS）") : juce::String()));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 112, 26);
        slider.setDoubleClickReturnValue(true, parameter.convertFrom0to1(parameter.getDefaultValue()));
        addAndMakeVisible(slider);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        configureParameterText(slider, parameter);
    }
    void resized() override { slider.setBounds(6, 29, getWidth() - 12, getHeight() - 33); }
    void paint(juce::Graphics& g) override
    {
        g.setColour(hifi::muted); g.setFont(juce::Font(juce::FontOptions(12)));
        hifi::glowText(g, title, {0, 3, getWidth(), 24}, g.getCurrentFont(), hifi::muted, juce::Justification::centred);
    }
private:
    juce::String title;
    MeteredSlider slider;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
};
CrossfeedEditor::CrossfeedEditor(CrossfeedProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter))
        { auto knob = std::make_unique<Knob>(*ranged); addAndMakeVisible(*knob); knobs.push_back(std::move(knob)); }
    neutral.setComponentID("crossfeedNeutral"); neutral.setTitle(u("恢复中性"));
    neutral.setTooltip(u("串音量和输出衰减恢复0；其余旋钮恢复默认值。参数变化约20ms平滑过渡。"));
    neutral.onClick = [this]
    {
        recallAvailable = false;
        effect.setParameterPlain("feed", 0); effect.setParameterPlain("cutoffHz", 700);
        effect.setParameterPlain("delayMs", .35f); effect.setParameterPlain("trimDb", 0);
        refreshComparison(); repaint();
    };
    load.setComponentID("crossfeedLoad"); save.setComponentID("crossfeedSave");
    load.setTitle(u("载入串音参数")); save.setTitle(u("保存串音参数"));
    load.setTooltip(u("载入 .xfd 的串音量、低通、时差与衰减，仅作用于本实例。"));
    save.setTooltip(u("保存本实例的 .xfd 参数，可用于 AURA APO 配置准备；不应用系统设备。"));
    load.onClick = [this] { chooseProfile(false); }; save.onClick = [this] { chooseProfile(true); };
    addAndMakeVisible(neutral); addAndMakeVisible(load); addAndMakeVisible(save);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "feed")
        { feedParameter = ranged; feedParameter->addListener(this); break; }
    direct.setComponentID("crossfeedDirect"); recall.setComponentID("crossfeedRecall");
    direct.setTooltip(u("只将串音量设为0，保留低通、时差与输出衰减；响度可能变化，不是整链原声或电平匹配对照。"));
    recall.setTooltip(u("仅恢复此前串音量，保留其余旋钮的当前值；手动修改串音量、载入参数或恢复中性后取消返回。"));
    direct.onClick = [this] { disableCrossfeed(); }; recall.onClick = [this] { restoreCrossfeed(); };
    addAndMakeVisible(direct); addAndMakeVisible(recall);
    details.setComponentID("crossfeedDetails"); details.setButtonText(u("响应曲线"));
    details.setTitle(u("显示或收起串音目标响应"));
    details.setTooltip(u("查看静态目标曲线与处理限制；只改变面板，不改变声音、参数或返回串音。"));
    details.onClick = [this]
    {
        detailsOpen = !detailsOpen;
        details.setButtonText(u(detailsOpen ? "收起曲线" : "响应曲线"));
        details.setToggleState(detailsOpen, juce::dontSendNotification);
        setSize(860, detailsOpen ? 712 : 468); resized(); repaint();
    };
    addAndMakeVisible(details);
    setSize(860, 468); refreshComparison(); startTimerHz(15);
}
CrossfeedEditor::~CrossfeedEditor()
{
    stopTimer(); if (feedParameter) feedParameter->removeListener(this);
    profileChooser.reset(); knobs.clear(); setLookAndFeel(nullptr);
}
void CrossfeedEditor::refreshComparison()
{
    const auto settings = effect.settings();
    if (recallAvailable && (feedChanges.load(std::memory_order_relaxed) != recallGeneration || settings.feed != 0))
        recallAvailable = false;
    direct.setEnabled(feedParameter && CrossfeedKernel::validSettings(settings) && settings.feed > 0);
    recall.setEnabled(recallAvailable);
}
void CrossfeedEditor::disableCrossfeed()
{
    refreshComparison();
    const auto settings = effect.settings();
    if (!direct.isEnabled() || !feedParameter || settings.feed <= 0) return;
    recallFeed = settings.feed;
    // The real setter emits one value notification. A competing edit produces
    // another generation and invalidates recall, even before the UI timer runs.
    recallGeneration = feedChanges.load(std::memory_order_relaxed) + 1;
    feedParameter->beginChangeGesture();
    recallAvailable = effect.setParameterPlain("feed", 0);
    feedParameter->endChangeGesture();
    refreshComparison(); repaint();
}
void CrossfeedEditor::restoreCrossfeed()
{
    refreshComparison();
    if (!recallAvailable || !feedParameter) return;
    recallAvailable = false;
    feedParameter->beginChangeGesture(); effect.setParameterPlain("feed", recallFeed); feedParameter->endChangeGesture();
    refreshComparison(); repaint();
}
void CrossfeedEditor::resized()
{
    const int width = (getWidth() - 64) / 4;
    for (size_t i = 0; i < knobs.size(); ++i) knobs[i]->setBounds(32 + int(i) * width, 186, width, 174);
    direct.setBounds(getWidth() - 403, 55, 104, 30);
    recall.setBounds(getWidth() - 287, 55, 104, 30);
    neutral.setBounds(getWidth() - 171, 55, 139, 30);
    load.setBounds(32, 380, 102, 30); save.setBounds(146, 380, 102, 30);
    details.setBounds(getWidth() - 182, 380, 150, 30);
}
void CrossfeedEditor::paint(juce::Graphics& g)
{
    g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
    const auto settings = effect.settings(); const double preparedRate = effect.preparedSampleRate();
    const double displayRate = preparedRate > 0 ? preparedRate : 48000;
    hifi::label(g, "YourRack / HEADPHONE SPACE", {32, 25, 460, 18}, 10, hifi::accent);
    hifi::label(g, "Crossfeed", {32, 53, 420, 34}, 27);
    hifi::inset(g, {32, 107, getWidth() - 64, 68});
    hifi::screenLabel(g, "DIRECT + FILTERED OPPOSITE CHANNEL", {50, 117, getWidth() - 400, 17}, 10, hifi::muted);
    hifi::screenLabel(g, preparedRate > 0 ? juce::String(preparedRate / 1000, 1) + u(" kHz · 准备采样率") : u("48 kHz · 未准备预览"),
        {getWidth() - 296, 117, 247, 17}, 10, hifi::muted);
    hifi::screenLabel(g, u("直达 ") + juce::String(100 - settings.feed, 1) + u("%  /  对侧 ") + juce::String(settings.feed, 1)
        + u("% · 额外时差 ") + juce::String(settings.delayMs, 3) + " ms", {50, 140, getWidth() - 100, 24}, 15, hifi::accent);
    hifi::label(g, profileNotice.isEmpty() ? u("串音参数文件 · 仅当前实例") : profileNotice,
        {268, 383, getWidth() - 470, 24}, 11, hifi::accent);
    if (!detailsOpen)
    {
        hifi::inset(g, {32, 422, getWidth() - 64, 27});
        hifi::screenLabel(g, u("关闭串音仍保留输出衰减 · 曲线为静态目标，非实测频谱"),
            {50, 427, getWidth() - 100, 18}, 11, hifi::muted);
        return;
    }
    juce::Graphics::ScopedSaveState detailState(g);
    g.addTransform(juce::AffineTransform::translation(0.0f, 44.0f));
    hifi::inset(g, {32, 378, getWidth() - 64, 207});
    hifi::screenLabel(g, "TARGET TRANSFER / dB", {49, 387, 300, 17}, 10, hifi::accent);
    hifi::screenLabel(g, preparedRate > 0 ? juce::String(preparedRate / 1000, 1) + u(" kHz · 准备采样率") : u("48 kHz · 未准备预览"),
        {getWidth() - 296, 387, 247, 17}, 10, hifi::muted);
    const juce::Rectangle<float> plot(75, 418, float(getWidth() - 136), 123);
    auto x = [&](double hz) { return plot.getX() + plot.getWidth() * float(std::log10(hz / 20) / 3); };
    auto y = [&](double db) { return plot.getY() + plot.getHeight() * float((3 - juce::jlimit(-48.0, 3.0, db)) / 51); };
    for (int db : {0, -12, -24, -36, -48})
    {
        hifi::screenLine(g, plot.getX(), y(db), plot.getRight(), y(db), hifi::muted.withAlpha(.2f), .7f);
        hifi::screenLabel(g, juce::String(db), {42, int(y(db)) - 7, 29, 14}, 9, hifi::muted);
    }
    for (const int hz : {20, 100, 1000, 10000, 20000})
    {
        hifi::screenLine(g, x(hz), plot.getY(), x(hz), plot.getBottom(), hifi::muted.withAlpha(.14f), .7f);
        hifi::screenLabel(g, hz >= 1000 ? juce::String(hz / 1000) + "k" : juce::String(hz), {int(x(hz)) - 15, 543, 39, 14}, 9, hifi::muted);
    }
    const auto directGain = CrossfeedKernel::directMagnitude(settings);
    for (int curve = 0; curve < 3; ++curve)
    {
        if (curve == 1 && settings.feed == 0) continue;
        juce::Path path;
        for (int n = 0; n <= 360; ++n)
        {
            const double hz = 20 * std::pow(1000., double(n) / 360);
            if (hz > displayRate * .5) break;
            const auto cross = CrossfeedKernel::crossResponse(settings, displayRate, hz);
            const double magnitude = curve == 0 ? directGain : curve == 1 ? std::abs(cross) : std::abs(directGain + cross);
            const double db = magnitude > 0 ? 20 * std::log10(magnitude) : -48;
            if (!n) path.startNewSubPath(x(hz), y(db)); else path.lineTo(x(hz), y(db));
        }
        hifi::screenPath(g, path, curve == 0 ? hifi::accent : curve == 1 ? crossColour : hifi::ink.withAlpha(.6f),
            curve == 2 ? 1.0f : 1.7f);
    }
    hifi::screenLabel(g, u("直达"), {50, 561, 100, 17}, 10, hifi::accent);
    hifi::screenLabel(g, settings.feed == 0 ? u("对侧关闭") : u("滤波后对侧"), {156, 561, 144, 17}, 10, crossColour);
    hifi::screenLabel(g, u("双声道同相输入之和"), {319, 561, 230, 17}, 10, hifi::muted);
    hifi::label(g, u("静态目标响应，非实时频谱 · 低通另有相位延迟 · 调整时差可能产生短暂调制"), {32, 596, getWidth() - 64, 20}, 11, hifi::muted);
    hifi::label(g, u("无新增缓冲 PDC · 非 HRTF / 实测扬声器 · 电平对照可用混音台 RMS 匹配"), {32, 621, getWidth() - 64, 20}, 11, hifi::muted);
}
juce::String CrossfeedEditor::saveProfile(const juce::File& file)
{
    if (file == juce::File() || file.isDirectory()) return u("请选择串音参数文件路径。");
    // Only read parameter targets; state flags and the audio-owned kernel are untouched.
    std::array<std::uint8_t, CrossfeedKernel::stateSize> bytes{};
    if (!CrossfeedKernel::encodeState(effect.settings(), bytes)) return u("当前串音参数无效，无法保存。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(bytes.data(), bytes.size())) return u("无法写入串音参数文件。");
        stream->flush();
        if (stream->getStatus().failed()) return u("串音参数写入未完成。");
    }
    if (!temporary.overwriteTargetFileWithTemporary()) return u("无法替换串音参数文件，请检查路径权限。");
    return {};
}
juce::String CrossfeedEditor::loadProfile(const juce::File& file)
{
    auto stream = file.createInputStream();
    std::array<std::uint8_t, CrossfeedKernel::stateSize> bytes{};
    std::uint8_t extra = 0; CrossfeedSettings validated;
    if (!stream || stream->read(bytes.data(), int(bytes.size())) != int(bytes.size())
        || stream->read(&extra, 1) != 0 || !CrossfeedKernel::decodeState(bytes.data(), bytes.size(), validated))
        return u("串音文件无效或版本不支持，当前参数保持不变。");
    recallAvailable = false;
    // Apply validated targets through the same live-safe control path as the knobs.
    // Audio continues with its existing 20 ms ramps; no kernel reset or state restore.
    for (auto* parameter : effect.getParameters()) parameter->beginChangeGesture();
    effect.setParameterPlain("feed", validated.feed); effect.setParameterPlain("cutoffHz", validated.cutoffHz);
    effect.setParameterPlain("delayMs", validated.delayMs); effect.setParameterPlain("trimDb", validated.trimDb);
    for (auto* parameter : effect.getParameters()) parameter->endChangeGesture();
    refreshComparison(); repaint(); return {};
}
void CrossfeedEditor::chooseProfile(bool saving)
{
    if (profileChooser) return;
    load.setEnabled(false); save.setEnabled(false);
    profileChooser = std::make_unique<juce::FileChooser>(saving ? u("保存串音参数") : u("载入串音参数"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("AURA-crossfeed.xfd"), "*.xfd", true, false, this);
    juce::Component::SafePointer<CrossfeedEditor> safe(this);
    const int chooserFlags = juce::FileBrowserComponent::canSelectFiles | (saving
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
        : juce::FileBrowserComponent::openMode);
    profileChooser->launchAsync(chooserFlags, [safe, saving](const juce::FileChooser& chooser)
    {
        if (!safe) return;
        const auto selected = chooser.getResult();
        if (selected != juce::File())
        {
            const auto error = saving ? safe->saveProfile(selected) : safe->loadProfile(selected);
            safe->profileNotice = error.isNotEmpty() ? error : saving ? u("串音参数已保存") : u("已载入本实例串音参数");
            safe->load.setTooltip(error.isNotEmpty() ? error : u("仅载入本实例的串音参数。"));
        }
        safe->load.setEnabled(true); safe->save.setEnabled(true); safe->repaint();
        juce::MessageManager::callAsync([safe] { if (safe) safe->profileChooser.reset(); });
    });
}
juce::String CrossfeedEditor::screenshot(const juce::File& file)
{
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create crossfeed screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write crossfeed screenshot.";
}
}
