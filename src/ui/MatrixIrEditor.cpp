#include "MatrixIrEditor.h"
#include "SignalMeterStyle.h"
#include "ParameterText.h"
#include "audio/SpatialIr.h"
#include <algorithm>
#include <cmath>

namespace aura
{
bool isOriginalKemar(const MatrixIrProcessor& processor)
{
    // Content recognition, never a filename/metadata claim. Runs only while
    // constructing the message-thread editor; modified/imported IRs keep the
    // general response panel and cannot acquire a false fixed-angle fascia.
    return processor.isConfigured() && recallKemarSpeakerAngle(processor.originalAsset()) != 0;
}

void engraved(juce::Graphics& g, const juce::String& text, juce::Rectangle<int> box, float size,
              juce::Justification align = juce::Justification::centredLeft)
{
    g.setFont(juce::Font(juce::FontOptions(size)));
    g.setColour(juce::Colours::white.withAlpha(.38f)); g.drawText(text, box.translated(0, 1), align);
    g.setColour(juce::Colour(0xff292b2d)); g.drawText(text, box, align);
}

namespace
{
juce::String metadataSnapshot(const MatrixIrProcessor& processor)
{
    if (!processor.isConfigured()) return juce::String::fromUTF8("尚未配置响应；请在停止后的图编辑中导入 WAV。");
    const auto& asset = processor.originalAsset();
    IrAssetCodec::Digest digest{}; std::string error;
    if (!IrAssetCodec::identity(asset, digest, error)) return "Invalid original IR: " + juce::String(error);
    juce::String hash;
    for (auto byte : digest) hash += juce::String::toHexString(int(byte)).paddedLeft('0', 2);
    return "ORIGINAL / EMBEDDED\n" + juce::String(asset.metadata.title)
        + "\nSource rate: " + juce::String(asset.sourceRate) + " Hz\nSamples per path: " + juce::String(int64_t(asset.matrix[0].size()))
        + "\nMatrix paths: LL / LR / RL / RR\nProvenance: " + juce::String(asset.metadata.provenance)
        + "\nLicense: " + (asset.metadata.license.empty() ? juce::String("Not supplied") : juce::String(asset.metadata.license))
        + "\nContent SHA-256: " + hash
        + juce::String::fromUTF8("\n\n原始内嵌系数，不是当前播放波形或房间实测证明。图像为打开时快照，不包含 MIX / TRIM 后的响应。");
}
juce::String preparedSnapshot(const MatrixIrProcessor& processor)
{
    if (!processor.isPrepared()) return juce::String::fromUTF8("处理格式尚未准备");
    const auto rate = processor.preparedSampleRate();
    return juce::String(rate) + " Hz / PDC " + juce::String(processor.getLatencySamples())
        + juce::String::fromUTF8(" 帧 / ") + juce::String(1000.0 * processor.getLatencySamples() / rate, 2) + " ms";
}
}
MatrixIrEditor::MatrixIrEditor(MatrixIrProcessor& processor)
    : AudioProcessorEditor(processor), effect(processor), response(metadataSnapshot(processor), processor.isConfigured() ? &processor.originalAsset() : nullptr,
        preparedSnapshot(processor), {})
{
    virtualSpeakers = isOriginalKemar(processor);
    speakerAngle = virtualSpeakers ? recallKemarSpeakerAngle(processor.originalAsset()) : 0;
    RoomSceneConfig room;
    roomModel = processor.isConfigured() && recallRoomScene(processor.originalAsset(), room);
    setTitle(juce::String::fromUTF8(virtualSpeakers ? "耳机虚拟音箱" : roomModel ? "房间响应" : "扬声器 / 房间响应"));
    setLookAndFeel(&theme); addChildComponent(response); response.setComponentID("matrixIrResponse");
    response.setVisible(responseShown);
    mix.setComponentID("matrixIrMix"); mix.setTitle(juce::String::fromUTF8("响应干湿混合"));
    mix.setSliderStyle(juce::Slider::LinearHorizontal);
    mix.setTextBoxStyle(juce::Slider::TextBoxRight, false, 88, 26);
    mix.setDoubleClickReturnValue(true, 100);
    mix.setTooltip(juce::String::fromUTF8("线性干湿混合，20ms平滑；干声对齐卷积PDC，不抵消IR本身的传播时差。0%仍保持卷积历史与延迟。不是响度匹配，混合可能改变音色和相位。双击100%。"));
    hifi::installSignalMeter(trim);
    trim.setComponentID("matrixIrTrim"); trim.setTitle(juce::String::fromUTF8("响应输出微调"));
    trim.setSliderStyle(juce::Slider::LinearHorizontal);
    trim.getProperties().set("auraGainFader", true);
    trim.setTextBoxStyle(juce::Slider::TextBoxRight, false, 92, 26);
    trim.setScrollWheelEnabled(false);
    trim.setTooltip(juce::String::fromUTF8("内部干湿混合后的固定输出增益，两声道共用20ms平滑；不改变响应系数、相位或延迟，不是压缩器。"));
    for (auto* p : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
        {
            if (ranged->getParameterID() == "mix")
            {
                mixParameter = ranged; mixParameter->addListener(this);
                mixAttachment = std::make_unique<juce::SliderParameterAttachment>(*ranged, mix);
                configureParameterText(mix, *ranged);
            }
            else if (ranged->getParameterID() == "trim")
            {
                trimAttachment = std::make_unique<juce::SliderParameterAttachment>(*ranged, trim);
                configureParameterText(trim, *ranged);
            }
        }
    mix.setEnabled(mixAttachment != nullptr); addAndMakeVisible(mix);
    trim.setEnabled(trimAttachment != nullptr); addAndMakeVisible(trim);
    headroomButton.setComponentID("matrixIrHeadroom");
    headroomButton.setButtonText(juce::String::fromUTF8("预留瞬态余量"));
    headroomButton.setTitle(juce::String::fromUTF8("按当前已准备响应预留1dB采样余量"));
    headroomButton.setTooltip(juce::String::fromUTF8("按实际转换后四路径系数的绝对值总和保守降低TRIM，覆盖内部MIX的所有比例；保留已有更低增益，超出−24dB范围时不改值。不会改写IR或压缩动态，可能明显降低音量。假设两路输入样值不超过1，20ms平滑后适用；更换响应或处理采样率需重算。不含HOST MIX、旁通、后续混音、采样间峰值或DAC保护。双击TRIM可撤回0dB。"));
    headroomButton.setWantsKeyboardFocus(true); addAndMakeVisible(headroomButton);
    headroomButton.onClick = [this] { reserveHeadroom(); };
    dry.setComponentID("matrixIrDry"); wet.setComponentID("matrixIrWet");
    dry.setTitle(juce::String::fromUTF8("延迟对齐干声 / 返回混合")); wet.setTitle(juce::String::fromUTF8("完整IR效果"));
    dry.setTooltip(juce::String::fromUTF8("将Mix设为0%对照；再按返回此前比例。只影响本机，不是整链原声或响度匹配。修改Mix或按完整IR会取消返回；关闭面板保留实际当前参数。"));
    wet.setTooltip(juce::String::fromUTF8("Mix设置为100%，恢复原始IR完整效果。"));
    dry.onClick = [this] { compareDry(); };
    wet.onClick = [this] { recallAvailable = false; if (mixAttachment) mix.setValue(100, juce::sendNotificationSync); refreshComparison(); };
    for (auto* button : {&dry, &wet}) { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); button->setEnabled(mixAttachment != nullptr); }
    responseButton.setComponentID("virtualSpeakerResponse");
    responseButton.setTitle(juce::String::fromUTF8("响应曲线与数据来源 / 返回机器"));
    responseButton.setTooltip(juce::String::fromUTF8("查看完整原始响应和测量来源；返回机器继续调 Mix。切换视图不改变声音、参数或会话。"));
    responseButton.onClick = [this] { showResponse(!responseShown); };
    responseButton.setWantsKeyboardFocus(true); addChildComponent(responseButton);
    responseButton.setVisible(true);
    replaceButton.setComponentID("matrixIrFrontReplace");
    replaceButton.setButtonText(juce::String::fromUTF8("更换响应 / 调整房间…"));
    replaceButton.setWantsKeyboardFocus(true); addChildComponent(replaceButton);
    replaceButton.setEnabled(false);
    angleButton.setComponentID("matrixIrSpeakerAngle");
    angleButton.setButtonText(juce::String::fromUTF8("左右各 ") + juce::String(speakerAngle) + juce::String::fromUTF8("° ▾"));
    angleButton.setTitle(juce::String::fromUTF8("音箱角度 · 左右各 ") + juce::String(speakerAngle) + juce::String::fromUTF8("°"));
    angleButton.setTooltip(juce::String::fromUTF8("四档实测耳部响应。运行中的角度只读；在配置草稿中选择角度，保存并返回后应用。左右各30°表示两只音箱总夹角60°。不是个人HRTF或耳机校准。"));
    angleButton.setWantsKeyboardFocus(true); addChildComponent(angleButton); angleButton.setEnabled(false);
    juce::Component::SafePointer<MatrixIrEditor> angleSafe(this);
    angleButton.onClick = [angleSafe]
    {
        if (!angleSafe || !angleSafe->virtualSpeakers || !angleSafe->angleAction || !angleSafe->angleButton.isEnabled()) return;
        juce::PopupMenu menu;
        for (const auto angle : kemarSpeakerAngles)
            menu.addItem(angle, juce::String::fromUTF8("左右各 ") + juce::String(angle) + juce::String::fromUTF8("°"), true, angle == angleSafe->speakerAngle);
        // Keep the four-detent selector in its machine face, including embedded
        // editors on platforms that cannot create a separate native popup peer.
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&angleSafe->angleButton)
            .withParentComponent(angleSafe.getComponent()), [safe=angleSafe](int angle)
        {
            if (!safe || !safe->angleAction || angle == safe->speakerAngle
                || std::find(kemarSpeakerAngles.begin(), kemarSpeakerAngles.end(), angle) == kemarSpeakerAngles.end()) return;
            safe->angleAction(angle);
        });
    };
    wet.setButtonText(juce::String::fromUTF8("完整效果"));
    showResponse(false);
    refreshComparison(); refreshHeadroom(); startTimerHz(15);
}
MatrixIrEditor::~MatrixIrEditor()
{
    stopTimer(); if (mixParameter) mixParameter->removeListener(this);
    mixAttachment.reset(); trimAttachment.reset(); setLookAndFeel(nullptr);
}
void MatrixIrEditor::refreshHeadroom()
{
    const auto bound = effect.preparedMaximumGainBound();
    const auto currentTrim = effect.outputTrimDb();
    const bool changed = (std::isfinite(bound) != std::isfinite(displayedHeadroomBound))
        || (std::isfinite(bound) && bound != displayedHeadroomBound) || currentTrim != displayedTrim;
    if (changed) { headroomNotice.clear(); displayedHeadroomBound = bound; displayedTrim = currentTrim; repaint(); }
    headroomButton.setEnabled(trimAttachment && effect.isPrepared() && std::isfinite(bound) && bound >= 1);
}
void MatrixIrEditor::reserveHeadroom()
{
    refreshHeadroom();
    const auto bound = effect.preparedMaximumGainBound();
    if (!headroomButton.isEnabled() || !effect.isPrepared() || !std::isfinite(bound) || bound < 1) return;
    const auto required = std::floor((-1.0 - 20.0 * std::log10(bound)) * 100.0) / 100.0;
    if (required < -24.0)
        headroomNotice = juce::String::fromUTF8("需要TRIM ") + juce::String(required, 2) + juce::String::fromUTF8(" dB，超出−24dB范围；未更改。");
    else
    {
        const auto previous = effect.outputTrimDb();
        trim.setValue(std::min(double(previous), required), juce::sendNotificationSync);
        displayedTrim = effect.outputTrimDb();
        headroomNotice = std::isfinite(displayedTrim) && displayedTrim <= required + 1e-5 && displayedTrim <= previous + 1e-5
            ? juce::String("TRIM ") + juce::String(displayedTrim, 2) + juce::String::fromUTF8(" dB · 固定衰减，20ms平滑后适用；响应或采样率变化需重算")
            : juce::String::fromUTF8("未能确认余量，请检查TRIM。");
    }
    repaint();
}
void MatrixIrEditor::refreshComparison()
{
    if (recallAvailable && (mixChanges.load(std::memory_order_relaxed) != recallGeneration || effect.wetMixPercent() != 0))
        recallAvailable = false;
    dry.setButtonText(recallAvailable ? juce::String::fromUTF8("返回 ") + juce::String(recallMix, 1) + "%"
        : juce::String::fromUTF8("原声对照"));
    dry.setTitle(recallAvailable ? juce::String::fromUTF8("返回此前混合 ") + juce::String(recallMix, 1) + "%"
                                : juce::String::fromUTF8("延迟对齐干声"));
    dry.setEnabled(mixParameter && (recallAvailable || effect.wetMixPercent() > 0));
}
void MatrixIrEditor::compareDry()
{
    refreshComparison();
    if (!dry.isEnabled() || !mixParameter) return;
    const bool restoring = recallAvailable;
    const float value = restoring ? recallMix : 0;
    if (!restoring)
    {
        recallGeneration = mixChanges.load(std::memory_order_relaxed) + 1;
        recallMix = effect.wetMixPercent();
    }
    recallAvailable = false;
    mixParameter->beginChangeGesture();
    const bool changed = effect.setParameterPlain("mix", value);
    mixParameter->endChangeGesture();
    recallAvailable = changed && !restoring;
    refreshComparison();
}
void MatrixIrEditor::resized()
{
    const auto row = responseShown ? 892 : getHeight() - 88;
    trim.setBounds(126, row, getWidth() - 452, 36);
    headroomButton.setBounds(getWidth() - 292, row + 2, 234, 30);
    if (!responseShown)
    {
        const int compression = faceCompression(), header = faceHeaderShift();
        mix.setBounds(getWidth() - 294, 151 - header, 216, 187 - compression + header);
        dry.setBounds(getWidth() - 296, 352 - compression, 112, 32);
        wet.setBounds(getWidth() - 174, 352 - compression, 116, 32);
        responseButton.setBounds(getWidth() - 252, 56 - (16 * compression + 31) / 62, 194, 32);
        replaceButton.setBounds(58, 96 - (26 * compression + 31) / 62, 274, 28);
        angleButton.setBounds(getWidth() - 512, replaceButton.getY(), 176, 28);
        rebuildSpeakerFace();
        return;
    }
    const int top = 44;
    response.setBounds(0, top, getWidth(), 770);
    mix.setBounds(134, top + 784, getWidth() - 402, 32);
    dry.setBounds(getWidth() - 252, top + 786, 112, 28);
    wet.setBounds(getWidth() - 130, top + 786, 102, 28);
    responseButton.setBounds(getWidth() - 202, 6, 174, 32);
}
void MatrixIrEditor::showResponse(bool show)
{
    if (show && !responseShown) faceSize = {getWidth(), getHeight()};
    trim.getProperties().set("auraGainScaleOnMetal", !show);
    responseShown = show; response.setVisible(show);
    replaceButton.setVisible(!show && bool(replaceButton.onClick));
    angleButton.setVisible(!show && virtualSpeakers);
    responseButton.setButtonText(juce::String::fromUTF8(show ? "返回机器" : "响应 / 来源"));
    mix.setSliderStyle(show ? juce::Slider::LinearHorizontal : juce::Slider::RotaryVerticalDrag);
    if (!show) mix.setMouseDragSensitivity(250); // Never carry the wide rail's travel into a compact dial.
    mix.setTextBoxStyle(show ? juce::Slider::TextBoxRight : juce::Slider::TextBoxBelow, false, show ? 88 : 112, show ? 26 : 30);
    mix.setScrollWheelEnabled(false);
    if (show) setSize(880, 974); else setSize(faceSize.x, faceSize.y);
    resized(); repaint();
}

void MatrixIrEditor::rebuildSpeakerFace()
{
    if (responseShown || getWidth() < 700 || getHeight() < 400) return;
    speakerFace = juce::Image(juce::Image::ARGB, getWidth() * 2, getHeight() * 2, true);
    juce::Graphics g(speakerFace); g.addTransform(juce::AffineTransform::scale(2));
    const int compression = faceCompression(), header = faceHeaderShift(), glassShrink = compression - header;
    g.fillAll(hifi::base);
    hifi::machineShell(g, getLocalBounds().reduced(8), hifi::machineFinish("matrix-ir"), float(getHeight()));
    const int brandY = 28 - (12 * compression + 31) / 62;
    engraved(g, "YourRack", {58, brandY, 140, 16}, 12);
    engraved(g, virtualSpeakers ? "VIRTUAL SPEAKERS" : "RESPONSE ENGINE", {getWidth() - 300, brandY, 242, 16}, 11, juce::Justification::centredRight);
    engraved(g, juce::String::fromUTF8(virtualSpeakers ? "耳机虚拟音箱" : roomModel ? "房间响应" : "扬声器 / 房间响应"), {58, 54 - header, 430, 36}, 27);
    if (!replaceButton.isVisible())
        engraved(g, virtualSpeakers ? "STEREO / KEMAR" : roomModel ? "ROOM ATELIER / STEREO" : "MATRIX IR / STEREO", {58, replaceButton.getY() + 2, virtualSpeakers ? 292 : 360, 17}, 11);
    const float right = float(getWidth() - 58);
    g.setColour(juce::Colours::black.withAlpha(.22f)); g.drawLine(58, float(125 - header), right, float(125 - header));
    g.setColour(juce::Colours::white.withAlpha(.4f)); g.drawLine(58, float(126 - header), right, float(126 - header));
    const juce::Rectangle<int> glass{58, 146 - header, getWidth() - 394, 238 - glassShrink};
    hifi::inset(g, glass);
    const auto cx = float(glass.getCentreX()), top = float(glass.getY());
    if (virtualSpeakers)
    {
    for (int side = 0; side < 2; ++side)
    {
        const float radians = float(speakerAngle) * juce::MathConstants<float>::pi / 180.f;
        const float x = cx + (side ? 1.f : -1.f) * 118.f * std::sin(radians);
        const float speakerY = top + 178.f - 118.f * std::cos(radians)
            - float(glassShrink) * float(speakerAngle - 15) / 90.f;
        const auto colour = side ? hifi::copper : hifi::accent;
        hifi::screenLabel(g, (side ? "R / +" : "L / -") + juce::String(speakerAngle), {int(x) - 28, int(speakerY) - 57, 56, 18}, 11, colour);
        const juce::Rectangle<float> cabinet{x - 22, speakerY - 31, 44, 62};
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff777364), cabinet.getX(), cabinet.getY(),
            juce::Colour(0xff242521), cabinet.getRight(), cabinet.getBottom(), false));
        g.fillRoundedRectangle(cabinet, 2);
        g.setColour(juce::Colour(0xff050706)); g.fillRoundedRectangle(cabinet.reduced(4), 1);
        for (float radius : {5.f, 11.f})
        {
            const auto driver = juce::Rectangle<float>(radius * 2, radius * 2).withCentre({x, speakerY + (radius < 8 ? -14.f : 12.f)});
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xff696a62), x - radius, driver.getY(),
                juce::Colour(0xff161b19), x + radius, driver.getBottom(), false));
            g.fillEllipse(driver); g.setColour(colour.withAlpha(.6f)); g.drawEllipse(driver, .8f);
        }
        hifi::screenLine(g, x, speakerY + 38, cx + (side ? 22.f : -22.f), top + 172 - float(glassShrink), colour.withAlpha(.35f));
    }
    juce::Path headband; headband.addCentredArc(cx, top + 172 - float(glassShrink), 25, 26, 0,
        -juce::MathConstants<float>::halfPi, juce::MathConstants<float>::halfPi, true);
    hifi::screenPath(g, headband, hifi::accent, 2);
    for (int side : {-1, 1})
    {
        g.setColour(hifi::accent); g.fillRoundedRectangle(cx + float(side) * 25 - 4, top + 167 - float(glassShrink), 8, 17, 2);
    }
    hifi::screenLabel(g, juce::String::fromUTF8("左右各 ") + juce::String(speakerAngle) + juce::String::fromUTF8("° / 夹角 ")
        + juce::String(speakerAngle * 2) + juce::String::fromUTF8("°"), {glass.getX() + 22, glass.getBottom() - 33, glass.getWidth() - 44, 18}, 13, hifi::accent);
    }
    else
    {
        const auto& asset = effect.originalAsset();
        hifi::screenLabel(g, effect.isConfigured() ? juce::String(asset.metadata.title).substring(0, 60)
            : juce::String::fromUTF8("尚未载入响应"), glass.reduced(18, 10).withHeight(22), 13, hifi::accent);
        // Four original paths, sharing one scale. This is a static source
        // impulse preview, never a fabricated live output or room measurement.
        float peak = 0;
        for (const auto& path : asset.matrix) for (float sample : path) peak = std::max(peak, std::abs(sample));
        // Display compression only: -60 dB reaches the baseline, 0 dB the
        // full height. All four paths retain the same reference and polarity.
        const auto displayAmplitude = [peak](float sample)
        {
            if (peak <= 0 || sample == 0) return 0.0f;
            const auto db = 20.0f * std::log10(std::max(std::abs(sample) / peak, 1.0e-6f));
            return std::copysign(juce::jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f) * 11.0f, sample);
        };
        const char* paths[]{"L → L", "R → L", "L → R", "R → R"};
        for (size_t n = 0; n < asset.matrix.size(); ++n)
        {
            const auto area = juce::Rectangle<float>(float(glass.getX() + 81), top + 49 - float(glassShrink) * .15f
                + float(n) * (34 - float(glassShrink) * .2f), float(glass.getWidth() - 103), 26 - float(glassShrink) * .15f);
            const auto colour = n == 0 || n == 3 ? hifi::accent : hifi::copper;
            hifi::screenLabel(g, juce::String::fromUTF8(paths[n]), {glass.getX() + 17, int(area.getY()) + 4, 60, 18}, 11, colour);
            hifi::screenLine(g, area.getX(), area.getCentreY(), area.getRight(), area.getCentreY(), colour.withAlpha(.2f));
            juce::Path trace;
            const auto& samples = asset.matrix[n];
            const size_t columns = size_t(area.getWidth());
            if (peak > 0 && !samples.empty() && columns > 0)
                for (size_t column = 0; column < columns; ++column)
                {
                    const size_t first = column * samples.size() / columns;
                    const size_t last = std::min(samples.size(), std::max(first + 1, (column + 1) * samples.size() / columns));
                    float low = 0, high = 0;
                    for (size_t i = first; i < last; ++i) { low = std::min(low, samples[i]); high = std::max(high, samples[i]); }
                    const float x = area.getX() + float(column);
                    trace.startNewSubPath(x, area.getCentreY() - displayAmplitude(high));
                    trace.lineTo(x, area.getCentreY() - displayAmplitude(low));
                }
            hifi::screenPath(g, trace, colour, 1);
        }
        if (asset.sourceRate > 0 && !asset.matrix[0].empty())
        {
            const double durationMs = double(asset.matrix[0].size()) * 1000.0 / double(asset.sourceRate);
            const float left = float(glass.getX() + 81), width = float(glass.getWidth() - 103);
            // A 1/2/5 decade step also handles long imported responses.
            const double decade = std::pow(10.0, std::floor(std::log10(durationMs / 4.0)));
            double step = decade;
            for (double multiple : {1.0, 2.0, 5.0, 10.0})
                if (durationMs / (multiple * decade) <= 4.0) { step = multiple * decade; break; }
            for (int tick = 0; tick <= 4 && double(tick) * step <= durationMs; ++tick)
            {
                const double ms = double(tick) * step;
                const float x = left + float(ms / durationMs) * width;
                hifi::screenLine(g, x, top + 183 - float(glassShrink), x, top + 187 - float(glassShrink), hifi::muted.withAlpha(.5f));
                const int decimals = juce::jlimit(0, 4, int(std::ceil(-std::log10(step))));
                const auto label = juce::String(ms, decimals) + " ms";
                const int labelX = std::min(int(x) - 21, glass.getRight() - 72);
                hifi::screenLabel(g, label, {labelX, int(top + 188) - glassShrink, 54, 15}, 10, hifi::muted);
            }
        }
        hifi::screenLabel(g, juce::String::fromUTF8("原始脉冲 · 对数显示 60 dB · 四路共用基准"), {glass.getX() + 18, glass.getBottom() - 31, glass.getWidth() - 36, 18}, 11, hifi::muted);
    }
    engraved(g, "MIX / %", {getWidth() - 294, 137 - header, 216, 17}, 12, juce::Justification::centred);
    engraved(g, juce::String::fromUTF8("原声"), {getWidth() - 300, 300 - compression, 54, 16}, 10);
    engraved(g, juce::String::fromUTF8(virtualSpeakers ? "虚拟音箱" : "响应"), {getWidth() - 120, 300 - compression, 62, 16}, 10, juce::Justification::centredRight);
    hifi::inset(g, {58, 397 - compression, getWidth() - 116, 25});
    hifi::screenLabel(g, virtualSpeakers ? juce::String("KEMAR / 44.1k / 128")
            : effect.isConfigured() ? juce::String(effect.originalAsset().sourceRate) + " Hz / ORIGINAL" : juce::String("NO RESPONSE"),
            {70, 400 - compression, 260, 19}, 11, hifi::accent);
    hifi::screenLabel(g, effect.isPrepared() ? preparedSnapshot(effect) : juce::String::fromUTF8("停止 / 源响应"),
        {350, 400 - compression, getWidth() - 420, 19}, 11, hifi::muted);
}
void MatrixIrEditor::setReplacementAction(std::function<void()> replace)
{
    replaceButton.onClick = replace;
    replaceButton.setTooltip(juce::String::fromUTF8("仅停止后的配置草稿可更换响应；保留接线、Mix、旁通和输出微调。"));
    replaceButton.setEnabled(bool(replace)); replaceButton.setVisible(!responseShown && bool(replace));
    response.setReplacementAction(std::move(replace), juce::String::fromUTF8("更换响应 / 调整房间…"),
        juce::String::fromUTF8("在配置草稿中选择 WAV 或重开 Room Atelier；保留接线、Mix、旁通和输出微调。新响应完整验证后才采用；保存并返回后应用。"));
    speakerFace = {}; repaint();
}
void MatrixIrEditor::setSpeakerAngleAction(std::function<void(int)> select)
{
    angleAction = std::move(select);
    angleButton.setEnabled(virtualSpeakers && bool(angleAction));
    speakerFace = {}; repaint();
}
void MatrixIrEditor::paint(juce::Graphics& g)
{
    if (!responseShown)
    {
        if (speakerFace.isNull()) rebuildSpeakerFace();
        g.drawImage(speakerFace, getLocalBounds().toFloat());
    }
    else
    {
    g.fillAll(hifi::base);
    const int top = 44;
    hifi::screenLabel(g, virtualSpeakers ? "VIRTUAL SPEAKERS / RESPONSE" : "MATRIX IR / RESPONSE", {28, 10, getWidth() - 258, 22}, 12, hifi::accent);
    hifi::inset(g, {20, top + 773, getWidth() - 40, 74});
    hifi::label(g, "IR MIX", {34, top + 790, 90, 21}, 12, hifi::accent);
    hifi::label(g, juce::String::fromUTF8("延迟对齐干声 + IR · 线性混合 / 20ms 平滑 · 上图保留原始系数"),
        {34, top + 820, getWidth() - 68, 20}, 10, hifi::muted);
    }
    const int row = responseShown ? 892 : getHeight() - 88;
    if (responseShown) hifi::label(g, "TRIM", {58, row + 8, 64, 20}, 11, hifi::accent);
    else engraved(g, "TRIM", {58, row + 8, 64, 20}, 11);
    const auto box = juce::Rectangle<int>(58, row + 44, getWidth() - 116, 26);
    hifi::inset(g, box);
    const auto status = headroomNotice.isNotEmpty() ? headroomNotice
        : !effect.isPrepared() ? juce::String::fromUTF8("停止 / 尚未准备响应 · 余量计算在准备后可用")
        : juce::String::fromUTF8("固定输出微调 · 预留余量不改写IR、不压缩动态；不含整链与采样间峰值保护");
    hifi::screenLabel(g, status, box.reduced(10, 3), 10, hifi::accent);
}
}
