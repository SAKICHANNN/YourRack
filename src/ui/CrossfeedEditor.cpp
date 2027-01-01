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
    Knob(juce::RangedAudioParameter& parameter, std::function<void()> onMove)
    {
        const auto id = parameter.getParameterID();
        title = id == "feed" ? u("左右混合量") : id == "cutoffHz" ? u("串音低通")
            : id == "delayMs" ? u("额外时差") : u("输出衰减");
        const auto help = id == "feed" ? u("将另一声道的一部分声音混入当前声道，0% 保持左右分离。")
            : id == "cutoffHz" ? u("调低频率，减少混入的高音。")
            : id == "delayMs" ? u("推迟来自另一边的声音。低通还会额外改变相位。")
            : u("两边一起降低音量。关闭串音也会保留这个衰减。");
        if(id == "trimDb") hifi::installSignalMeter(slider);
        slider.setComponentID(id); slider.setTitle(title);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, juce::Colour(0xff383936));
        slider.setColour(juce::Slider::rotarySliderFillColourId, juce::Colour(0xff864317));
        if (id == "feed") slider.getProperties().set("auraIntegerScale", true);
        slider.setTooltip(help + u(" 双击恢复默认值")
            + (id == "trimDb" ? u(" · 灯环显示本机器输出峰值（dBFS）") : juce::String()));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 122, 28);
        slider.setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff121515));
        slider.setColour(juce::Slider::textBoxOutlineColourId, juce::Colour(0xff68655d));
        slider.setColour(juce::Slider::textBoxTextColourId, hifi::ink);
        slider.setDoubleClickReturnValue(true, parameter.convertFrom0to1(parameter.getDefaultValue()));
        addAndMakeVisible(slider);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        configureParameterText(slider, parameter);
        slider.onValueChange = std::move(onMove);
    }
    void resized() override { slider.setBounds(6, 29, getWidth() - 12, getHeight() - 33); }
    void paint(juce::Graphics& g) override
    {
        const float size = getWidth() > 230 ? 17.f : 14.f;
        g.setColour(juce::Colour(0xff302f2b)); g.setFont(juce::Font(juce::FontOptions(size)));
        g.drawFittedText(title, getLocalBounds().withHeight(27), juce::Justification::centred, 1);
    }
private:
    juce::String title;
    MeteredSlider slider;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
};
CrossfeedEditor::CrossfeedEditor(CrossfeedProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme);
    setTitle(u("耳机空间"));
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter))
        {
            auto knob = std::make_unique<Knob>(*ranged, [this]
            {
                // Slider callbacks run on the message thread. The processor's
                // real-time listener still does just one atomic increment.
                if (getTimerInterval() > 20 && isShowing()) startTimerHz(60);
            });
            addAndMakeVisible(*knob);
            knobs.push_back(std::move(knob));
        }
    neutral.setComponentID("crossfeedNeutral"); neutral.setTitle(u("恢复耳机空间默认值"));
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
    save.setTooltip(u("保存这个效果的 .xfd 参数文件，其他效果和系统设备不变。"));
    load.onClick = [this] { chooseProfile(false); }; save.onClick = [this] { chooseProfile(true); };
    addAndMakeVisible(neutral); addAndMakeVisible(load); addAndMakeVisible(save);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "feed")
        { feedParameter = ranged; feedParameter->addListener(this); break; }
    direct.setComponentID("crossfeedDirect"); recall.setComponentID("crossfeedRecall");
    direct.setTooltip(u("只将串音量设为0，保留低通、时差与输出衰减；响度可能变化，不是整链原声或电平匹配对照。"));
    recall.setTooltip(u("仅恢复此前串音量，保留其余旋钮的当前值；手动修改串音量、载入参数或恢复中性后取消返回。"));
    direct.onClick = [this] { disableCrossfeed(); }; recall.onClick = [this] { restoreCrossfeed(); };
    example.setComponentID("crossfeedExample");
    example.setTitle(u("左右混合量设为 12%"));
    example.setTooltip(u("只把混合量调到 12%，保留其余设置。"));
    example.onClick = [this]
    {
        refreshComparison();
        if (!example.isVisible() || !example.isEnabled() || !feedParameter) return;
        feedParameter->beginChangeGesture();
        effect.setParameterPlain("feed", 12.f);
        feedParameter->endChangeGesture();
        refreshComparison(); repaint(display);
    };
    for (auto* key : {&example, &direct, &recall})
    {
        addChildComponent(*key);
        key->setWantsKeyboardFocus(true);
    }
    details.setComponentID("crossfeedDetails");
    details.setButtonText(u("精细调节 ›"));
    details.setTitle(u("精细调节和响应曲线"));
    details.setTooltip(u("调节串音低通、时差与输出衰减，查看目标响应，载入或保存参数。"));
    details.onClick = [this]
    {
        detailsOpen = !detailsOpen;
        details.setButtonText(u(detailsOpen ? "‹ 常用调节" : "精细调节 ›"));
        details.setTitle(u(detailsOpen ? "返回常用调节" : "精细调节和响应曲线"));
        details.setTooltip(u(detailsOpen ? "收起曲线和额外旋钮，保留全部设置。"
            : "调节串音低通、时差与输出衰减，查看目标响应，载入或保存参数。"));
        details.setToggleState(detailsOpen, juce::dontSendNotification);
        resized(); refreshComparison(); repaint();
    };
    addAndMakeVisible(details);
    setSize(860, 468); refreshComparison();
    startTimerHz(8);
}
CrossfeedEditor::~CrossfeedEditor()
{
    stopTimer(); if (feedParameter) feedParameter->removeListener(this);
    profileChooser.reset(); knobs.clear(); setLookAndFeel(nullptr);
}
void CrossfeedEditor::timerCallback()
{
    if (!isShowing())
    {
        if (getTimerInterval() <= 20) startTimerHz(8);
        return;
    }
    const auto now = effect.settings();
    const auto rate = effect.preparedSampleRate();
    if (now == shown && rate == shownRate
        && (!recallAvailable || feedChanges.load(std::memory_order_relaxed) == recallGeneration))
    {
        if (getTimerInterval() <= 20 && ++stillTicks >= 8) startTimerHz(8);
        return;
    }
    stillTicks = 0;
    shown = now;
    shownRate = rate;
    refreshComparison();
    repaint(display);
}
void CrossfeedEditor::refreshComparison()
{
    const auto settings = effect.settings();
    if (recallAvailable && (feedChanges.load(std::memory_order_relaxed) != recallGeneration || settings.feed != 0))
        recallAvailable = false;
    const bool valid = feedParameter && CrossfeedKernel::validSettings(settings);
    auto* active = settings.feed > 0 ? &direct : recallAvailable ? &recall : &example;
    const bool moveFocus = direct.hasKeyboardFocus(false) || recall.hasKeyboardFocus(false) || example.hasKeyboardFocus(false);
    if (recallAvailable) recall.setButtonText(u("恢复 ") + juce::String(recallFeed, 2) + "%");
    for (auto* key : {&example, &direct, &recall})
    {
        key->setVisible(key == active);
        key->setEnabled(valid && key == active);
    }
    if (moveFocus && active->isShowing() && !active->hasKeyboardFocus(false) && active->isEnabled())
        active->grabKeyboardFocus();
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
    const int pad = juce::jlimit(50, 96, getWidth() / 16);
    auto body = getLocalBounds().reduced(pad, juce::jlimit(14, 34, getHeight() / 21));
    auto top = body.removeFromTop(juce::jlimit(42, 62, getHeight() / 9));
    auto keys = top.withSizeKeepingCentre(top.getWidth(), 34);
    const bool narrow = getWidth() < 780;
    details.setBounds(keys.removeFromRight(narrow ? 110 : 134));
    keys.removeFromRight(10);
    const auto switchArea = keys.removeFromRight(narrow ? 112 : 132);
    for (auto* key : {&example, &direct, &recall})
        key->setBounds(switchArea);
    if (detailsOpen)
    {
        keys.removeFromRight(10);
        neutral.setBounds(keys.removeFromRight(narrow ? 92 : 112));
    }
    heading = top.withWidth(keys.getWidth() - 12);
    body.removeFromTop(juce::jlimit(10, 20, getHeight() / 28));
    for (auto* key : {&neutral, &load, &save}) key->setVisible(detailsOpen);
    for (size_t i = 0; i < knobs.size(); ++i) knobs[i]->setVisible(!i || detailsOpen);
    if (!detailsOpen)
    {
        auto main = body.removeFromRight(juce::jmin(470, body.getWidth() * 36 / 100));
        if (!knobs.empty()) knobs.front()->setBounds(main.withSizeKeepingCentre(main.getWidth(), juce::jmin(444, main.getHeight())));
        display = body.withTrimmedRight(12);
        return;
    }

    auto footer = body.removeFromBottom(32);
    load.setBounds(footer.removeFromLeft(102));
    footer.removeFromLeft(8);
    save.setBounds(footer.removeFromLeft(102));
    fileStatus = footer.withTrimmedLeft(12);
    body.removeFromBottom(10);
    const int high = juce::jlimit(128, 264, body.getHeight() * 50 / 100);
    auto controls = body.removeFromBottom(high);
    for (size_t i = 0; i < knobs.size(); ++i)
    {
        const auto bandWidth = controls.getWidth() / int(knobs.size() - i);
        knobs[i]->setBounds(controls.removeFromLeft(bandWidth));
    }
    display = body.withTrimmedBottom(8);
}
void CrossfeedEditor::paint(juce::Graphics& g)
{
    chassis.paint(g, getLocalBounds(), detailsOpen, [&](juce::Graphics& plate)
    {
        hifi::machineShell(plate, getLocalBounds(), hifi::MachineFinish::pewter, float(getHeight() - 4));
        plate.setColour(juce::Colour(0xff292824));
        const int name = juce::jmin(heading.getWidth(), 130);
        plate.setFont(juce::Font(juce::FontOptions(heading.getHeight() >= 48 ? 27.f : 23.f)));
        plate.drawFittedText(u("耳机空间"), heading.withWidth(name), juce::Justification::centredLeft, 1);
        if (heading.getWidth() > 226)
        {
            plate.setColour(juce::Colour(0xff595850));
            plate.setFont(juce::Font(juce::FontOptions(12.f)).withExtraKerningFactor(.12f));
            plate.drawFittedText("CROSSFEED", heading.withTrimmedLeft(name), juce::Justification::centredLeft, 1);
        }
        hifi::lacquerGlass(plate, display.toFloat(), 6.f);
    });
    if (detailsOpen && g.clipRegionIntersects(fileStatus))
    {
        g.setColour(juce::Colour(0xff373831));
        g.setFont(juce::Font(juce::FontOptions(13.f)));
        g.drawFittedText(profileNotice.isEmpty() ? u("参数文件只用于当前效果") : profileNotice,
            fileStatus, juce::Justification::centredLeft, 2);
    }
    if (!g.clipRegionIntersects(display)) return;
    const auto settings = effect.settings();
    if (detailsOpen) paintResponse(g, settings, effect.preparedSampleRate());
    else paintListening(g, settings);
}
void CrossfeedEditor::paintListening(juce::Graphics& g, CrossfeedSettings settings) const
{
    const bool blending = settings.feed > 0;
    const float mix = juce::jlimit(0.f, 1.f, settings.feed / 40.f);
    const bool small = display.getHeight() < 276;
    auto zone = display.reduced(small ? 16 : 22, small ? 14 : 21);
    auto status = zone.removeFromTop(24);
    hifi::screenText(g, blending ? u("左右混合") : u("左右分离"), status.withWidth(112),
        small ? 15.f : 17.f, blending ? crossColour : hifi::accent);
    if (settings.trimDb != 0)
        hifi::screenText(g, u("输出 ") + juce::String(settings.trimDb, 2) + " dB", status.withTrimmedLeft(116),
            13.f, hifi::copper, juce::Justification::centredRight);
    auto explanation = zone.removeFromBottom(small ? 36 : 44);
    const auto line = blending ? u("每边混入 ") + juce::String(settings.feed, 2) + u("% 的另一声道信号")
        : recallAvailable ? u("串音已关闭，其他设置保留") : u("增加混合量，让两耳也听到一点另一边的声音");
    hifi::screenText(g, line, explanation, small ? 13.f : 15.f, hifi::ink, juce::Justification::centred, 2);
    // A stereo diagram of the requested blend, independent of the current
    // programme. The two illuminated paths represent symmetric crossfeed.
    const auto centre = zone.toFloat().getCentre();
    const auto unit = juce::jmin(1.75f, float(zone.getHeight()) / 164.f, float(zone.getWidth()) / 322.f);
    juce::Graphics::ScopedSaveState saved(g);
    g.addTransform(juce::AffineTransform::scale(unit).translated(centre.x, centre.y));
    const auto track = hifi::muted.withAlpha(.22f);
    juce::Path band;
    band.startNewSubPath(-64.f, 17.f);
    band.cubicTo(-74.f, -88.f, 74.f, -88.f, 64.f, 17.f);
    hifi::screenPath(g, band, hifi::ink.withAlpha(.65f), 2.5f);
    juce::Path cushion;
    cushion.startNewSubPath(-33.f, -41.f);
    cushion.cubicTo(-15.f, -54.f, 15.f, -54.f, 33.f, -41.f);
    hifi::screenPath(g, cushion, hifi::muted.withAlpha(.6f), 4.f);
    for (int sign : {-1, 1})
    {
        const float side = float(sign);
        const auto channel = sign < 0 ? hifi::copper : crossColour;
        const float outer = side * 65.f;
        const auto pad = juce::Rectangle<float>(outer - 10.f, 4.f, 20.f, 48.f);
        g.setColour(channel.withAlpha(.13f)); g.fillRoundedRectangle(pad, 8.f);
        g.setColour(channel); g.drawRoundedRectangle(pad, 8.f, 1.8f);
        hifi::screenLine(g, outer + side * 14.f, 18.f, outer + side * 14.f, 38.f, channel, 3.f);
        hifi::screenText(g, sign < 0 ? "L" : "R", {sign * 133 - 12, 13, 24, 28}, 17.f, channel, juce::Justification::centred);
        for (int n = 0; n < 9; ++n)
        {
            const float r = 46.f - 3.25f * n;
            const float dy = (r - 8.f) * .63f;
            juce::Path wave;
            wave.startNewSubPath(side * r, 28.f - dy);
            wave.quadraticTo(side * (r - 13.f), 28.f, side * r, 28.f + dy);
            const float strength = juce::jlimit(0.f, 1.f, mix * 9.f - float(n));
            hifi::screenPath(g, wave, track.interpolatedWith(channel, strength), strength > 0 ? 1.8f : 1.f);
        }
    }
}
void CrossfeedEditor::paintResponse(juce::Graphics& g, CrossfeedSettings settings, double rate)
{
    const auto displayRate = rate > 0 ? rate : 48000.0;
    const bool large = display.getHeight() >= 152;
    auto area = display.reduced(14, large ? 10 : 4);
    auto top = area.removeFromTop(large ? 23 : 18);
    auto bottom = area.removeFromBottom(large ? 20 : 16);
    auto legends = top.removeFromRight(260);
    const auto source = rate > 0 ? juce::String(rate / 1000, 1) + " kHz" : u("48 kHz 预览");
    hifi::screenLabel(g, u("目标响应 / dB  ·  ") + source, top, large ? 13.f : 11.f, hifi::ink);
    const auto legend = [&](const juce::String& text, juce::Colour ink, int w)
    {
        auto part = legends.removeFromLeft(w);
        const float y = float(part.getCentreY());
        hifi::screenLine(g, float(part.getX()+3), y, float(part.getX()+17), y, ink, 2.f);
        hifi::screenLabel(g, text, part.withTrimmedLeft(23), large ? 12.f : 11.f, ink);
    };
    const auto sumColour = juce::Colour(0xffb9bcf2);
    legend(u("直达"), hifi::accent, 68);
    legend(settings.feed == 0 ? u("串音关") : u("串音"), crossColour, 80);
    legend(u("同相合计"), sumColour, 112);
    const auto chart = area.withTrimmedLeft(34).withTrimmedRight(22).reduced(0, large ? 8 : 4);
    if (chart.isEmpty()) return;
    const auto plot = chart.toFloat();
    const auto y = [&](double db) { return plot.getY() + plot.getHeight() * float((3 - juce::jlimit(-48.0, 3.0, db)) / 51); };
    for (int db : {0, -12, -24, -36, -48})
    {
        if (!large && (db == -12 || db == -36)) continue;
        hifi::screenLine(g, plot.getX(), y(db), plot.getRight(), y(db), hifi::muted.withAlpha(.20f), .8f);
        hifi::screenLabel(g, juce::String(db), {area.getX(), int(y(db)) - 7, 30, 14}, large ? 11.f : 9.f, hifi::muted);
    }
    for (int hz : {20, 100, 1000, 10000, 20000})
    {
        const float x = plot.getX() + plot.getWidth() * float(std::log10(hz / 20.) / 3.);
        hifi::screenLine(g, x, plot.getY(), x, plot.getBottom(), hifi::muted.withAlpha(.16f), .8f);
        hifi::screenText(g, hz >= 1000 ? juce::String(hz/1000) + "k" : juce::String(hz),
            bottom.withX(int(x)-18).withWidth(36), large ? 11.f : 9.f, hifi::muted, juce::Justification::centred);
    }
    if (plotted != chart || plottedSettings != settings || plottedRate != displayRate)
    {
        for (auto& path : curves) path.clear();
        const double directGain = CrossfeedKernel::directMagnitude(settings);
        for (int n = 0; n <= 360; ++n)
        {
            const auto hz = 20. * std::pow(1000., double(n) / 360.);
            if (hz > displayRate * .5) break;
            const auto cross = CrossfeedKernel::crossResponse(settings, displayRate, hz);
            const std::array<double, 3> level{directGain, std::abs(cross), std::abs(directGain + cross)};
            const float x = plot.getX() + plot.getWidth() * float(n) / 360.f;
            for (size_t k = 0; k < curves.size(); ++k)
            {
                const auto point = juce::Point<float>(x, y(level[k] > 0 ? 20. * std::log10(level[k]) : -48.));
                if (!n) curves[k].startNewSubPath(point); else curves[k].lineTo(point);
            }
        }
        plotted = chart;
        plottedSettings = settings;
        plottedRate = displayRate;
    }
    hifi::screenPath(g, curves[0], hifi::accent, 1.5f);
    if (settings.feed > 0)
    {
        hifi::screenPath(g, curves[1], crossColour, 1.6f);
        hifi::screenPath(g, curves[2], sumColour, 1.4f);
    }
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
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("YourRack-crossfeed.xfd"), "*.xfd", true, false, this);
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
