#include "ParametricEqEditor.h"
#include "ParameterText.h"
#include "SignalMeterStyle.h"
#include "audio/LinearParametricEq.h"
#include "audio/SampleRates.h"
#include <cmath>
#include <charconv>
#include <limits>
#include <atomic>
#include <optional>
#include <bit>
#include <algorithm>

namespace aura
{
namespace
{
juce::String u(const char* s) { return juce::String::fromUTF8(s); }
enum PhaseMenuId { minimumPhaseChoice = 7, shortLinearPhaseChoice, standardLinearPhaseChoice };
struct PhaseChoice
{
    int menuId;
    const char* builtin;
    const char* label;
};
constexpr PhaseChoice phaseChoices[] {
    {minimumPhaseChoice, "parametric-eq", "最小相位 · 低延迟"},
    {shortLinearPhaseChoice, "parametric-eq-linear-short", "线性相位 · 短延迟"},
    {standardLinearPhaseChoice, "parametric-eq-linear", "线性相位 · 标准"}
};
juce::RangedAudioParameter* parameter(juce::AudioProcessor& effect, const juce::String& id)
{
    for (auto* p : effect.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == id) return ranged;
    return nullptr;
}
const std::array<juce::Colour, 5> bandColours{juce::Colour(0xffc5aa7c), juce::Colour(0xffc89d86),
    juce::Colour(0xffb9ba96), juce::Colour(0xff8daeb3), juce::Colour(0xffada4be)};
const juce::Colour appliedColour(0xffa8d6ad);
void screw(juce::Graphics& g, float x, float y)
{
    g.setColour(juce::Colour(0xff0a0d0f)); g.fillEllipse(x - 3, y - 3, 6, 6);
    g.setColour(juce::Colour(0xff646e71)); g.drawEllipse(x - 3, y - 3, 6, 6, .7f);
    g.drawLine(x - 1.5f, y + .6f, x + 1.5f, y - .6f, .7f);
}
}
class ParametricEqEditor::BandControls final : public juce::Component, private juce::AudioProcessorParameter::Listener
{
public:
    BandControls(ParametricEqProcessor& effect, int index) : band(index)
    {
        const juce::String prefix = "band" + juce::String(index + 1);
        setComponentID(prefix + "Controls");
        configure(hz, *parameter(effect, prefix + "Hz"), " Hz");
        configure(gain, *parameter(effect, prefix + "Gain"), " dB");
        hifi::installSignalMeter(gain);
        gain.onDragStart = [this] { if (onGainGesture) onGainGesture(); };
        if (index > 0 && index < 4) configure(q, *parameter(effect, prefix + "Q"), " Q");
        hz.setTooltip(u("中心 / 搁架频率；有效频率限制在当前采样率的 45% 以下。双击恢复默认值。") + hz.getTooltip());
        gain.setTooltip(u("频段增益；提升可能造成过载，请用前级预留余量。双击恢复 0 dB。灯环共用本机器输出峰值（dBFS），不代表独立频段电平。") + gain.getTooltip());
        q.setTooltip(u("Q 越大，钟形滤波越窄。双击恢复默认值。") + q.getTooltip());
        gainControl = dynamic_cast<juce::AudioParameterFloat*>(parameter(effect, prefix + "Gain"));
        compare.setComponentID(prefix + "Compare"); compare.setWantsKeyboardFocus(true);
        compare.setTitle(u("频段 ") + juce::String(index + 1) + u(" 的0 dB对照"));
        compare.onClick = [this] { toggleCompare(); };
        addAndMakeVisible(compare);
        if (gainControl != nullptr) { seen = generation.load(std::memory_order_acquire); gainControl->addListener(this); }
        refreshCompare();
    }
    ~BandControls() override
    {
        // JUCE removes listeners under the lock held while notifying, so no
        // callback can reach this object after removal.
        if (gainControl != nullptr) gainControl->removeListener(this);
    }
    std::function<void()> onBeforeWrite, onGainGesture;
    bool editingValue() const
    {
        return isControlTextBeingEdited(gain) || isControlTextBeingEdited(hz) || isControlTextBeingEdited(q);
    }
    void showOverview(bool show)
    {
        overview = show;
        hz.setVisible(!show);
        if (band > 0 && band < 4) q.setVisible(!show);
        compare.setVisible(!show);
    }
    void highlight(bool state)
    {
        if (selected == state) return;
        selected = state;
        if (overview) repaint(0, 0, getWidth(), 44);
    }
    void showFrequency(double value)
    {
        if (frequency == value) return;
        frequency = value;
        if (overview) repaint(0, 0, getWidth(), 44);
    }
    // Message thread only. The recall is editor-local; save/close use the live parameters.
    void refreshCompare()
    {
        const float current = gainControl != nullptr ? gainControl->get() : 0.f;
        const auto now = generation.load(std::memory_order_acquire);
        // Any unaccounted notification ends the recall even if the value is back at 0 dB;
        // the value test only covers a writer that bypasses listener notification.
        if (now != seen || std::abs(current) >= zeroGain) { seen = now; recorded.reset(); }
        const bool restore = recorded.has_value(), active = std::abs(current) >= zeroGain;
        const juce::String db = restore ? (*recorded > 0 ? "+" : "") + juce::String(*recorded, 2) + " dB" : juce::String();
        compare.setButtonText(restore ? u("恢复 ") + db : juce::String("0 dB"));
        compare.setToggleState(restore, juce::dontSendNotification);
        compare.setEnabled(gainControl != nullptr && (restore || active));
        compare.setTooltip(restore ? u("0 dB 对比中；点击恢复记录增益 ") + db
                + u("。旋钮、曲线、自动化、载入或 FLAT 改动本段增益后记录作废；保存与关闭按当前 0 dB。")
            : active ? u("0 dB 对比：记下本段当前增益并设为 0 dB，再次点击恢复。频率、Q、其他频段与前级不变；不是旁路，也不做响度匹配。")
            : u("本段增益为 0 dB，没有可恢复的记录。"));
    }
    void clearCompare() { seen = generation.load(std::memory_order_acquire); recorded.reset(); refreshCompare(); }
    void paint(juce::Graphics& g) override
    {
        if (overview)
        {
            auto label = getLocalBounds().withHeight(42);
            if (!g.clipRegionIntersects(label.expanded(2))) return;
            const auto colour = bandColours[size_t(band)];
            // Frequencies can cross after tuning or loading a profile. Name
            // the actual region, never assume that band three is still 1 kHz.
            const auto name = u(frequency < 160 ? "低音" : frequency < 500 ? "中低音"
                : frequency < 2000 ? "中音" : frequency < 5000 ? "中高音" : "高音");
            const auto caption = juce::String(band + 1) + "   " + name;
            if (selected)
                hifi::screenBar(g, {label.getCentreX() - 25.f, 0.f, 50.f, 1.5f}, colour);
            hifi::screenText(g, caption, label.removeFromTop(24), 14, colour, juce::Justification::centred);
            const auto hzText = juce::String(frequency, frequency == std::round(frequency) ? 0 : 1) + " Hz";
            hifi::screenText(g, hzText, label, 12, selected ? hifi::accent : hifi::muted, juce::Justification::centred);
            return;
        }
        hifi::chassis(g, getLocalBounds().reduced(2)); screw(g, 11, 13); screw(g, float(getWidth() - 11), 13);
        hifi::label(g, u("频段 ") + juce::String(band + 1), {18, 14, 132, 20}, 14, bandColours[size_t(band)]);
        hifi::label(g, u(band == 0 ? "低频搁架" : band == 4 ? "高频搁架" : "钟形均衡"), {18, 38, 132, 18}, 12, hifi::muted);
        const auto caption = [&](const juce::Slider& control, const char* name)
        {
            hifi::screenText(g, u(name), control.getBounds().withY(control.getY()-19).withHeight(18), 12,
                             hifi::accent, juce::Justification::centred);
        };
        caption(hz, "频率");
        caption(gain, "增益");
        if (band > 0 && band < 4) caption(q, "宽度 Q");
        else
        {
            const auto shelf = q.getBounds();
            hifi::inset(g, shelf);
            hifi::screenText(g, u("固定斜率   S = 1"), shelf, 12, bandColours[size_t(band)], juce::Justification::centred);
        }
    }
    void resized() override
    {
        if (overview)
        {
            gain.setBounds(getLocalBounds().withTrimmedTop(42).withTrimmedBottom(6));
            return;
        }
        const int cell = (getWidth() - 180) / 3;
        const int top = getHeight() < 126 ? 25 : 34;
        const int height = getHeight() - top - 8;
        hz.setBounds(172, top, cell - 16, height);
        gain.setBounds(172 + cell, top, cell - 16, height);
        q.setBounds(172 + 2 * cell, top, cell - 16, height);
        compare.setBounds(18, juce::jmin(72, getHeight() - 36), 132, 26);
    }
private:
    void configure(juce::Slider& slider, juce::RangedAudioParameter& p, const char* suffix)
    {
        slider.setComponentID(p.getParameterID()); slider.setTitle(p.getName(128));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 112, 24); slider.setTextValueSuffix(suffix);
        slider.setDoubleClickReturnValue(true, p.convertFrom0to1(p.getDefaultValue()));
        addAndMakeVisible(slider); attachments.push_back(std::make_unique<juce::SliderParameterAttachment>(p, slider));
        configureParameterText(slider, p);
    }
    static constexpr float zeroGain = .005f; // Half the .01 dB gain step.
    void parameterValueChanged(int, float) override { generation.fetch_add(1, std::memory_order_acq_rel); }
    void parameterGestureChanged(int, bool) override {}
    bool write(float plain)
    {
        // This message-thread write notifies us synchronously exactly once; any
        // other count means a foreign change raced it, so no recall is kept.
        const auto before = generation.load(std::memory_order_acquire);
        gainControl->beginChangeGesture();
        gainControl->setValueNotifyingHost(gainControl->convertTo0to1(plain));
        gainControl->endChangeGesture();
        seen = generation.load(std::memory_order_acquire);
        return seen == before + 1;
    }
    void toggleCompare()
    {
        refreshCompare(); // Re-validate the record at the moment of the click.
        if (gainControl == nullptr) return;
        if (recorded)
        {
            const float target = *recorded; recorded.reset();
            if (onBeforeWrite) onBeforeWrite();
            write(target);
        }
        else if (const float current = gainControl->get(); std::abs(current) >= zeroGain)
        {
            if (onBeforeWrite) onBeforeWrite();
            if (write(0.f)) recorded = current;
        }
        refreshCompare();
    }
    int band;
    bool overview = false, selected = false;
    double frequency = 0.;
    ParameterSlider<> hz, q;
    ParameterSlider<MeteredSlider> gain;
    juce::AudioParameterFloat* gainControl = nullptr;
    juce::TextButton compare;
    std::atomic<uint32_t> generation{0}; // The only state a listener callback touches.
    uint32_t seen = 0;
    std::optional<float> recorded;
    std::vector<std::unique_ptr<juce::SliderParameterAttachment>> attachments;
};
ParametricEqEditor::ParametricEqEditor(ParametricEqProcessor& owner) : AudioProcessorEditor(owner), effect(owner),
    linear(owner.phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase)
{
    theme.setColour(juce::Slider::thumbColourId, hifi::accent);
    theme.setColour(juce::Slider::trackColourId, hifi::accent.withAlpha(.5f));
    setLookAndFeel(&theme);
    for (int i = 0; i < 5; ++i) { bands[size_t(i)] = std::make_unique<BandControls>(owner, i); addAndMakeVisible(*bands[size_t(i)]); }
    for (int i = 0; i < 5; ++i)
    {
        bands[size_t(i)]->onGainGesture = [this, i] { selectBand(i); };
        auto& selector = bandSelectors[size_t(i)]; addAndMakeVisible(selector);
        selector.setComponentID("eqSelectBand" + juce::String(i + 1)); selector.setWantsKeyboardFocus(true);
        selector.setButtonText(juce::String(i + 1) + u(i == 0 ? " 低棚" : i == 4 ? " 高棚" : " 钟形"));
        selector.setTitle(u("选择频段 ") + juce::String(i + 1));
        selector.setTooltip(u("显示这一频段的旋钮。拖动同色圆点调整频率和增益，按住 Shift 锁定频率。双击圆点将增益复位至 0 dB。"));
        selector.setColour(juce::TextButton::textColourOnId, bandColours[size_t(i)]);
        selector.onClick = [this, i] { endDrag(); selectBand(i); };
    }
    detailView.setComponentID("eqDetails");
    detailView.setWantsKeyboardFocus(true);
    detailView.setTooltip(u("展开单段频率、增益、宽度和 A/B 对照，保留当前调音。"));
    detailView.onClick = [this] { showDetails(!detailed); };
    addAndMakeVisible(detailView);
    actions.setComponentID("eqActions"); actions.setWantsKeyboardFocus(true);
    actions.setTooltip(u("载入、保存、导出本实例 EQ 参数，或恢复全部默认值。"));
    addAndMakeVisible(actions); actions.onClick = [this] { showActions(); };
    for (auto& band : bands) band->onBeforeWrite = [this] { endDrag(); };
    auto& p = *parameter(owner, "preamp");
    preamp.setComponentID("preamp"); preamp.setTitle(u("均衡器前级衰减"));
    preamp.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
    preamp.setTextValueSuffix(" dB"); preamp.setDoubleClickReturnValue(true, 0);
    hifi::installSignalMeter(preamp);
    preamp.setTooltip(u("进入均衡器前的衰减，范围 −24 至 0 dB；没有限幅。「预留余量」可按正增益之和另留 1 dB，仅在点击时应用衰减。灯带与灯环共用本机器输出峰值（dBFS），包含机柜微调、旁通与干湿混合，不是前级内部测量。"));
    addAndMakeVisible(preamp); preampAttachment = std::make_unique<juce::SliderParameterAttachment>(p, preamp);
    configureParameterText(preamp, p);
    flat.setComponentID("eqFlat"); flat.setTooltip(u("将五段频率、增益、Q 和前级恢复为默认值。"));
    flat.onClick = [this]
    {
        endDrag();
        for (auto* p : effect.getParameters()) p->beginChangeGesture();
        for (auto* p : effect.getParameters()) p->setValueNotifyingHost(p->getDefaultValue());
        for (auto* p : effect.getParameters()) p->endChangeGesture();
        for (auto& band : bands) band->clearCompare();
    };
    addChildComponent(flat);
    headroom.setComponentID("eqHeadroom"); headroom.setTitle(u("为本实例预留前级余量"));
    headroom.setTooltip(u("按五段正增益之和另留 1 dB，保守地衰减本实例前级；不抬高已有衰减。超出 −24 dB 范围时不改参数。适用于当前静态正弦响应，不保证瞬态 / true peak，也不覆盖完整处理链。"));
    headroom.setWantsKeyboardFocus(true); addAndMakeVisible(headroom);
    headroom.onClick = [this] { const auto error = reserveHeadroom(); if (error.isNotEmpty()) profileNotice = error; repaint(); };
    load.setComponentID("eqLoad"); save.setComponentID("eqSave");
    exportApo.setComponentID("eqExportApo");
    exportApo.setTitle(u("导出 Equalizer APO 文本"));
    exportApo.setTooltip(u("导出本实例的前级和五段 EQ 为 Equalizer APO 参数文本，注明参考采样率和有效频率。不包含完整处理链，不修改系统配置；不同采样率的响应可能不同。"));
    load.setTooltip(u("载入本实例的五段 EQ 与前级参数；文件不是完整处理链，也不会应用到系统设备。"));
    save.setTooltip(u("将本实例的五段 EQ 与前级保存为 .eqp 参数文件；不包含插件、音频或设备设置。"));
    for (auto* button : {&load, &save, &exportApo}) { addChildComponent(button); button->setWantsKeyboardFocus(true); }
    load.onClick = [this] { chooseProfile(ProfileAction::load); };
    save.onClick = [this] { chooseProfile(ProfileAction::save); };
    exportApo.onClick = [this] { chooseProfile(ProfileAction::exportApo); };
    probeReadout.setComponentID("eqResponseProbe");
    probeReadout.setTitle(u("光标频率的目标总响应"));
    probeReadout.setTooltip(u("包含前级和五段 EQ 的静态目标总增益，不是单段增益或实时音频测量。"));
    probeReadout.setFont(juce::Font(juce::FontOptions(10)));
    probeReadout.setColour(juce::Label::textColourId, hifi::accent);
    probeReadout.setJustificationType(juce::Justification::centredRight);
    probeReadout.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(probeReadout);
    if (linear)
    {
        phaseInformation.setComponentID("eqPhaseInfo"); linearInformation.setComponentID("eqLinearStatus");
        phaseInformation.setTitle(u("线性相位 FIR"));
        phaseInformation.setTooltip(u("五段幅度目标与最小相位机型相同；播放前固定 FIR 几何与数字处理延迟，可能有前振铃。相位由机型决定，不在播放中切换。"));
        addAndMakeVisible(phaseInformation); addAndMakeVisible(linearInformation);
        restoreApplied.setComponentID("eqRestoreApplied");
        restoreApplied.setButtonText(u("恢复已应用"));
        restoreApplied.setTitle(u("将五段均衡恢复到已应用的调音"));
        restoreApplied.setTooltip(u("让旋钮回到当前声音的调音。可撤销以取回未应用的设定。"));
        restoreApplied.setWantsKeyboardFocus(true);
        restoreApplied.onClick = [this] { restoreAppliedTuning(); };
        addChildComponent(restoreApplied);
        save.setTooltip(u(".eqp 只保存五段和前级参数，不含相位或延迟；由载入机型决定。播放中尚未完全应用或被拒绝的目标不能保存。停止后的参数草稿需在下次准备时检查。"));
        load.setTooltip(u("载入五段和前级目标，线性相位机型保持不变；运行中后台重新生成，不能达到误差要求时保留上次已应用声音。"));
        exportApo.setTooltip(u("仅导出目标幅度参数；不包含线性相位 FIR 或延迟。导入工具决定相位，不修改系统配置。"));
        headroom.setTooltip(headroom.getTooltip() + u(" FIR 有限长度误差不属于该余量计算。"));
        updateLinearInformation();
    }
    undoEq.setComponentID("eqUndo"); redoEq.setComponentID("eqRedo");
    undoEq.setTitle(u("撤销 EQ 参数")); redoEq.setTitle(u("重做 EQ 参数"));
    undoEq.setTooltip(u("撤销本次打开内的一步参数调整；连续拖动算一步，最多64步。Ctrl+Z / ⌘Z。恢复参数目标，线性相位仍需后台生成；不改变机型、HOST MIX 或接线。"));
    redoEq.setTooltip(u("重做 EQ 参数调整；新编辑清除重做记录。Ctrl+Shift+Z / ⌘Shift+Z。"));
    undoEq.onClick = [this] { stepHistory(false); }; redoEq.onClick = [this] { stepHistory(true); };
    for (auto* button : {&undoEq, &redoEq}) { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
    compareA.setComponentID("eqCompareA"); compareB.setComponentID("eqCompareB");
    copyTuningButton.setComponentID("eqCopyTuning");
    compareA.setTitle(u("EQ 调音 A")); compareB.setTitle(u("EQ 调音 B"));
    copyTuningButton.setTitle(u("复制当前 EQ 调音到另一组"));
    const auto tuningTip = u("比较两组五段 EQ 与前级；切换前记住当前参数。关闭面板和保存机架保留 A/B 与所选组；.eqp 只保存当前参数。无自动响度匹配；线性相位仍需等待目标应用。");
    for (auto* button : {&compareA, &compareB, &copyTuningButton})
    { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); button->setTooltip(tuningTip); }
    compareA.onClick = [this] { switchTuning(0); }; compareB.onClick = [this] { switchTuning(1); };
    copyTuningButton.onClick = [this] { copyTuning(); };
    for (auto* control : effect.getParameters()) control->addListener(this);
    updateHistoryControls(); setWantsKeyboardFocus(true);
    selectedBand = 2;
    arrangeControls();
    setSize(980, 420);
    refreshResponsePresentation();
    startTimerHz(15);
}
ParametricEqEditor::~ParametricEqEditor()
{
    stopTimer(); cancelPendingUpdate(); profileChooser.reset(); endDrag();
    for (auto* control : effect.getParameters()) control->removeListener(this);
    preampAttachment.reset(); bands = {}; setLookAndFeel(nullptr);
}
void ParametricEqEditor::timerCallback()
{
    syncHistory(); updateHistoryControls();
    for (auto& band : bands) band->refreshCompare();
    if (linear) updateLinearInformation();
    refreshResponsePresentation();
}
void ParametricEqEditor::handleAsyncUpdate()
{
    // UI knob/text edits coalesce onto the next message delivery. Foreign
    // parameter writers retain the existing atomic/timer observation path.
    refreshResponsePresentation();
}
void ParametricEqEditor::updateLinearInformation()
{
    if (!linear) return;
    const bool prepared = effect.isPrepared();
    const bool applied = effect.linearRequestedIsAudible();
    const bool updating = prepared && effect.linearEditPending();
    const auto error = prepared && (applied || updating) ? juce::String() : effect.linearError();
    const bool pending = prepared && (updating || !applied);
    linearCaption = error.isNotEmpty() ? (prepared ? u("未应用 · 保留有效滤波器") : u("未准备 · 查看生成记录"))
        : pending ? u("更新中 · 目标尚未全部采用") : prepared ? u("目标已应用 · 固定线性相位延迟") : u("目标预览 · 尚未准备 FIR");
    linearDetail = linearCaption + u("。铜色表示当前目标，浅绿表示上一次确认应用的参数响应。两条重合时显示一条。响应由参数计算。")
        + (error.isNotEmpty() ? "\n" + error : juce::String());
    if (prepared)
        linearDetail += "\n" + juce::String(effect.getLatencySamples()) + u(" 内部采样 / ")
            + juce::String(1000.0 * effect.getLatencySamples() / effect.preparedSampleRate(), 2)
            + " ms; " + juce::String(juce::int64(effect.linearTapCount())) + u(" taps。此数字不是声卡或整机往返延迟。");
    else if (const auto samples = LinearParametricEq::minimumLatencySamples(displayRate(), effect.prefersShorterFir()))
        linearDetail += "\n" + juce::String(displayRate() / 1000.0, 1) + u(" kHz 预览：FIR 延迟至少 ")
            + juce::String(1000.0 * samples / displayRate(), 2)
            + u(" ms。为达到曲线精度要求，准备时可能使用更长滤波器。");
    if (linearInformation.getTitle() != linearCaption) linearInformation.setTitle(linearCaption);
    linearInformation.setDescription(linearDetail); linearInformation.setTooltip(linearDetail);
    save.setEnabled(!profileChooser && (!prepared || (!pending && error.isEmpty())));
    restoreApplied.setVisible(prepared && !applied && error.isNotEmpty());
    restoreApplied.setEnabled(restoreApplied.isVisible() && !historyGestures && dragging < 0 && !profileChooser);
}
void ParametricEqEditor::restoreAppliedTuning()
{
    syncHistory();
    if (!linear || historyGestures || dragging >= 0 || profileChooser) return;
    for (auto* control : effect.getParameters()) control->beginChangeGesture();
    const bool restored = effect.restoreLinearAudibleTuning();
    for (auto* control : effect.getParameters()) control->endChangeGesture();
    if (restored)
    {
        for (auto& band : bands) band->clearCompare();
        profileNotice.clear();
        if (restoreApplied.hasKeyboardFocus(false)) grabKeyboardFocus();
    }
    updateLinearInformation();
    refreshResponsePresentation();
    repaint();
}
void ParametricEqEditor::arrangeControls()
{
    detailView.setButtonText(u(detailed ? "返回常用" : "精细调节"));
    detailView.setToggleState(detailed, juce::dontSendNotification);
    for (auto* control : {&compareA, &compareB, &copyTuningButton}) control->setVisible(detailed);
    preamp.setSliderStyle(detailed ? juce::Slider::LinearHorizontal : juce::Slider::RotaryHorizontalVerticalDrag);
    preamp.setTextBoxStyle(detailed ? juce::Slider::TextBoxRight : juce::Slider::TextBoxBelow, false,
                           detailed ? 90 : 112, detailed ? 27 : 24);
    for (size_t i = 0; i < bands.size(); ++i)
    {
        bands[i]->showOverview(!detailed);
        bandSelectors[i].setVisible(detailed);
    }
    highlightBand(selectedBand);
}
void ParametricEqEditor::showDetails(bool show)
{
    if (detailed == show || historyGestures || dragging >= 0 || profileChooser
        || isControlTextBeingEdited(preamp)
        || std::any_of(bands.begin(), bands.end(), [](const auto& band) { return band->editingValue(); })) return;
    detailed = show;
    arrangeControls();
    resized();
    updateProbe({-1.f, -1.f});
    refreshResponsePresentation();
    repaint();
}
void ParametricEqEditor::resized()
{
    const int right = getWidth() - 24;
    detailView.setBounds(right - 110, 15, 110, 30);
    actions.setBounds(right - 216, 15, 98, 30);
    redoEq.setBounds(right - 284, 15, 62, 30);
    undoEq.setBounds(right - 352, 15, 62, 30);
    compareA.setBounds(right - 566, 15, 36, 30);
    compareB.setBounds(right - 524, 15, 36, 30);
    copyTuningButton.setBounds(right - 482, 15, 114, 30);
    const auto bank = bandBounds();
    const int cellWidth = bank.getWidth() / 6;
    const int selectorWidth = juce::jlimit(64, 84, (getWidth() - 438) / 5);
    for (int i = 0; i < 5; ++i)
    {
        bandSelectors[size_t(i)].setBounds(22 + selectorWidth * i, 58, selectorWidth - 4, 30);
        bands[size_t(i)]->setBounds(detailed ? bank : bank.withX(bank.getX() + i * cellWidth).withWidth(cellWidth));
    }
    if (detailed)
    {
        const int start = 88 + 5 * selectorWidth;
        preamp.setBounds(start, 58, getWidth() - 160 - start, 30);
        headroom.setBounds(getWidth() - 148, 58, 126, 30);
    }
    else
    {
        preamp.setBounds(bank.withTrimmedLeft(cellWidth * 5).withTrimmedTop(42).withTrimmedBottom(6));
        headroom.setBounds(right - 484, 15, 116, 30);
    }
    probeReadout.setBounds(getWidth() - 332, responseScreenBounds().getY() + 5, 290, 16);
    if (linear)
    {
        phaseInformation.setBounds(30, 16, getWidth() - (detailed ? 630 : 548), 28);
        const auto bottom = responseScreenBounds().getBottom();
        linearInformation.setBounds(38, bottom - 16, 212, 14);
        restoreApplied.setBounds(258, bottom - 21, 132, 19);
    }
}
void ParametricEqEditor::highlightBand(int index)
{
    for (size_t i = 0; i < bands.size(); ++i)
    {
        const bool selected = int(i) == index;
        bands[i]->setVisible(!detailed || selected);
        bands[i]->highlight(selected);
        bandSelectors[i].setToggleState(selected, juce::dontSendNotification);
    }
}
void ParametricEqEditor::selectBand(int index)
{
    if (index < 0 || index >= int(bands.size()) || index == selectedBand) return;
    selectedBand = index;
    highlightBand(index);
    repaint(responseScreenBounds());
}
bool ParametricEqEditor::canChangePhase() const
{
    return phaseChangeAction && !effect.isPrepared() && !historyGestures && dragging < 0 && !profileChooser;
}

int ParametricEqEditor::currentPhaseChoice() const
{
    if (!linear) return minimumPhaseChoice;
    return effect.prefersShorterFir() ? shortLinearPhaseChoice : standardLinearPhaseChoice;
}

void ParametricEqEditor::showActions()
{
    juce::PopupMenu menu;
    menu.addItem(1, u("载入 EQ 参数…"), load.isEnabled()); menu.addItem(2, u("保存 EQ 参数…"), save.isEnabled());
    if (linear && restoreApplied.isVisible()) menu.addItem(6, u("另存未应用的目标…"), restoreApplied.isEnabled());
    menu.addItem(3, u("导出 Equalizer APO 文本…"), exportApo.isEnabled()); menu.addSeparator();
    menu.addItem(4, u("恢复全部默认值"), !profileChooser);
    if (phaseChangeAction)
    {
        menu.addSeparator();
        menu.addSectionHeader(u("EQ 相位"));
        const int current = currentPhaseChoice();
        for (const auto& choice : phaseChoices)
            menu.addItem(choice.menuId, u(choice.label), canChangePhase() && choice.menuId != current,
                         choice.menuId == current);
    }
    juce::Component::SafePointer<ParametricEqEditor> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&actions).withParentComponent(this), [safe](int item)
    {
        if (!safe || safe->profileChooser) return;
        if (item == 1 && safe->load.isEnabled()) safe->chooseProfile(ProfileAction::load);
        else if (item == 2 && safe->save.isEnabled()) safe->chooseProfile(ProfileAction::save);
        else if (item == 3 && safe->exportApo.isEnabled()) safe->chooseProfile(ProfileAction::exportApo);
        else if (item == 4 && safe->flat.onClick) safe->flat.onClick();
        else if (item == 6 && safe->restoreApplied.isEnabled() && safe->restoreApplied.isVisible())
            safe->chooseProfile(ProfileAction::saveDraft);
        else if (safe->canChangePhase() && item != safe->currentPhaseChoice())
            for (const auto& choice : phaseChoices)
                if (choice.menuId == item)
                {
                    safe->phaseChangeAction(choice.builtin);
                    return;
                }
    });
}
juce::Rectangle<int> ParametricEqEditor::bandBounds() const
{
    const int reduction = juce::jlimit(0, 22, 420 - getHeight());
    const int height = detailed ? 126 - reduction : 146 - reduction;
    return {22, getHeight() - height - (reduction > 0 ? 24 : 32), getWidth() - 44, height};
}
juce::Rectangle<float> ParametricEqEditor::plot() const
{ const auto screen = responseScreenBounds(); return {69, float(screen.getY() + 26), float(getWidth() - 105), float(screen.getHeight() - 60)}; }
double ParametricEqEditor::displayRate() const
{ const double rate = effect.preparedSampleRate(); return rate > 0 ? rate : previewRate; }
void ParametricEqEditor::setPreviewSampleRate(double rate)
{
    const auto next = supportedInternalProcessingSampleRate(rate) ? rate : 48000.0;
    if (next == previewRate) return;
    previewRate = next;
    if (!effect.isPrepared())
    {
        if (linear) updateLinearInformation();
        refreshResponsePresentation(); refreshProbe();
        repaint();
    }
}
juce::Rectangle<int> ParametricEqEditor::responseScreenBounds() const
{
    const int top = detailed ? 96 : 56;
    return {22, top, getWidth() - 44, bandBounds().getY() - top - 8};
}
ParametricEqEditor::ResponseKey ParametricEqEditor::responseKey() const
{ return {effect.settings(), displayRate(), plot()}; }
bool ParametricEqEditor::refreshResponseCurve()
{
    const auto key = responseKey();
    if (cachedResponseKey && *cachedResponseKey == key) return false;
    responseClipped = buildResponsePath(key, responseCurve);
    cachedResponseKey = key;
    return true;
}
bool ParametricEqEditor::buildResponsePath(const ResponseKey& key, juce::Path& path)
{
    path.clear();
    bool clipped = false;
    const ParametricEqProcessor::TargetResponse target(key.settings, key.rate);
    const double maxHz = std::min(20000.0, key.rate * .45);
    for (int n = 0; n <= 512; ++n)
    {
        const auto fraction = float(n) / 512.f;
        const double hz = 20.0 * std::pow(maxHz / 20.0, double(fraction));
        const double response = target.atHz(hz);
        const double db = std::isfinite(response) ? response : 0;
        clipped |= std::abs(db) > 24;
        const auto point = juce::Point<float>(key.area.getX() + fraction * key.area.getWidth(),
            key.area.getCentreY() - float(juce::jlimit(-24.0, 24.0, db) / 24.0) * key.area.getHeight() * .5f);
        if (!n) path.startNewSubPath(point); else path.lineTo(point);
    }
    return clipped;
}
bool ParametricEqEditor::refreshResponsePresentation()
{
    const auto prepared = effect.isPrepared();
    const ResponsePresentation state{responseKey(), prepared, prepared, effect.getLatencySamples(), linearCaption,
        linear && prepared ? std::optional{effect.linearAudibleSettings()} : std::nullopt};
    if (observedResponsePresentation && *observedResponsePresentation == state) return false;
    observedResponsePresentation = state;
    for (size_t i = 0; i < bands.size(); ++i)
        bands[i]->showFrequency(std::min(double(state.curve.settings.bands[i].frequencyHz), state.curve.rate * .45));
    refreshProbe();
    if (isShowing()) repaint(responseScreenBounds());
    return true;
}
juce::String ParametricEqEditor::reserveHeadroom()
{
    const auto settings = effect.settings();
    if (!ParametricEqKernel::validSettings(settings)) return u("当前 EQ 参数无效；前级保持不变。");
    // Each bell is bounded by max(0,gain), and the current S=1 shelves
    // are monotonic. Sum gives a conservative sinusoidal cascade bound,
    // independent of frequency spacing/rate. It is not an impulse L1 bound.
    double positiveGain = 0;
    for (const auto& band : settings.bands) positiveGain += std::max(0., double(band.gainDb));
    const double required = -std::ceil((positiveGain + 1.) * 100. - 1e-9) / 100.;
    if (required < -24.) return u("所需前级 ") + juce::String(required, 2)
        + u(" dB 超出本实例范围；请减少频段提升，或在链前另加衰减。参数保持不变。");
    const auto target = std::min(double(settings.preampDb), required);
    endDrag();
    if (auto* control = parameter(effect, "preamp"))
    {
        control->beginChangeGesture(); control->setValueNotifyingHost(control->convertTo0to1(float(target))); control->endChangeGesture();
        profileNotice = u("前级 ") + juce::String(effect.settings().preampDb, 2)
            + u(" dB · 正增益之和另留 1 dB；仅本实例静态余量，非瞬态保护。");
        return {};
    }
    return u("前级参数不可用；设置保持不变。");
}
void ParametricEqEditor::paint(juce::Graphics& g)
{
    const auto area = plot();
    const double responseRate = displayRate(), maxHz = std::min(20000.0, responseRate * .45);
    const auto x = [&](double hz) { return area.getX() + float(std::log(hz / 20.0) / std::log(maxHz / 20.0)) * area.getWidth(); };
    const auto y = [&](double db) { return area.getCentreY() - float(db / 24.0) * area.getHeight() * .5f; };
    plate.paint(g, getLocalBounds(), {detailed, linear, responseRate}, [&](juce::Graphics& ink)
    {
        ink.fillAll(hifi::base);
        hifi::chassis(ink, {18, 10, getWidth() - 36, 40});
        const int captionWidth = getWidth() - (detailed ? 630 : 548);
        const auto title = captionWidth < 130 ? (linear ? u("线性相位 EQ") : u("最小相位 EQ"))
                                              : (linear ? u("五段均衡 · 线性相位") : u("五段均衡 · 最小相位"));
        hifi::label(ink, title,
            {30, 16, captionWidth, 28}, captionWidth < 198 ? 15.f : 18.f, hifi::ink);
        hifi::inset(ink, responseScreenBounds());
        for (int db : {-24, -12, 0, 12, 24})
        {
            hifi::screenLine(ink, area.getX(), float(int(y(db))), area.getRight(), float(int(y(db))),
                db ? hifi::muted.withAlpha(.13f) : hifi::accent.withAlpha(.3f));
            hifi::screenLabel(ink, juce::String(db), {29, int(y(db)) - 8, 33, 17}, 10, hifi::muted);
        }
        for (double hz : {20.0, 50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 20000.0})
            if (hz <= maxHz)
            {
                hifi::screenLine(ink, float(int(x(hz))), area.getY(), float(int(x(hz))), area.getBottom(), hifi::muted.withAlpha(.13f));
                hifi::screenText(ink, hz >= 1000 ? juce::String(hz / 1000, 0) + "k" : juce::String(hz, 0),
                    {int(x(hz)) - 20, int(area.getBottom()) + 3, 40, 14}, 9, hifi::muted, juce::Justification::centred);
            }
        if (detailed)
        {
            hifi::inset(ink, {preamp.getX()-56, 54, getWidth()-preamp.getX()+34, 38});
            hifi::label(ink, u("前级"), {preamp.getX()-48, 64, 44, 18}, 12, hifi::accent);
        }
        else
        {
            const auto bank = bandBounds();
            hifi::chassis(ink, bank.reduced(2));
            const int cell = bank.getWidth() / 6;
            for (int index = 1; index < 6; ++index)
            {
                const float px = float(bank.getX() + index * cell);
                ink.setColour(juce::Colours::black.withAlpha(index == 5 ? .65f : .32f));
                ink.drawLine(px, float(bank.getY()+14), px, float(bank.getBottom()-10), index == 5 ? 2.f : 1.f);
            }
            auto master = bank.withTrimmedLeft(5 * cell).withHeight(42);
            hifi::screenText(ink, u("前级"), master.removeFromTop(24), 14, hifi::accent, juce::Justification::centred);
            hifi::screenText(ink, u("整体衰减"), master, 12, hifi::muted, juce::Justification::centred);
        }
    });
    if (g.clipRegionIntersects(responseScreenBounds()))
    {
    refreshResponseCurve();
    const auto& settings = cachedResponseKey->settings;
    const auto& observed = observedResponsePresentation;
    const bool showApplied = linear && effect.isPrepared() && observed && observed->applied
        && observed->curve.rate == responseRate;
    const bool twoCurves = showApplied && *observed->applied != settings;
    if (twoCurves)
    {
        const ResponseKey appliedKey{*observed->applied, responseRate, area};
        if (appliedResponseKey != appliedKey)
        {
            appliedResponseClipped = buildResponsePath(appliedKey, appliedResponseCurve);
            appliedResponseKey = appliedKey;
        }
    }
    {
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(area.toNearestInt());
        const auto targetColour = linear ? hifi::copper : hifi::accent;
        hifi::screenPath(g, responseCurve, showApplied && !twoCurves ? appliedColour : targetColour, 1.8f);
        if (twoCurves) hifi::screenPath(g, appliedResponseCurve, appliedColour, 1.6f);
        if (probePosition >= 0)
        {
            const double hz = 20 * std::pow(maxHz / 20, double(probePosition));
            const double db = ParametricEqProcessor::responseDb(settings, responseRate, hz);
            if (std::isfinite(db))
            {
                const float px = x(hz), py = y(juce::jlimit(-24.0, 24.0, db));
                hifi::screenLine(g, float(int(px)), area.getY(), float(int(px)), area.getBottom(), hifi::accent.withAlpha(.35f));
                hifi::screenLine(g, area.getX(), float(int(py)), area.getRight(), float(int(py)), hifi::accent.withAlpha(.35f));
                g.setColour(hifi::base); g.fillEllipse(px - 4, py - 4, 8, 8);
                juce::Path probe; probe.addEllipse(px - 4, py - 4, 8, 8);
                hifi::screenPath(g, probe, hifi::accent, 1.4f);
            }
        }
        // The selected handle stays legible even when two bands overlap.
        for (int pass = 0; pass < 6; ++pass)
        {
            const int i = pass == 5 ? selectedBand : pass;
            if (i < 0 || (pass < 5 && i == selectedBand)) continue;
            const auto& band = settings.bands[size_t(i)];
            if (!std::isfinite(band.frequencyHz) || !std::isfinite(band.gainDb)) continue;
            const float px = x(std::min(double(band.frequencyHz), maxHz)), py = y(band.gainDb);
            const bool selected = i == selectedBand;
            const auto colour = bandColours[size_t(i)];
            g.setColour(colour.withAlpha(selected ? .20f : .12f)); g.fillEllipse(px - 13, py - 13, 26, 26);
            g.setColour(hifi::base); g.fillEllipse(px - 9, py - 9, 18, 18);
            g.setColour(colour); g.drawEllipse(px - 9, py - 9, 18, 18, selected ? 2.f : 1.f);
            hifi::screenText(g, juce::String(i + 1), {int(px) - 8, int(py) - 8, 16, 16}, 11,
                colour, juce::Justification::centred);
        }
    }
    const auto legendY = responseScreenBounds().getY() + 5;
    if (twoCurves)
    {
        hifi::screenLabel(g, u("— 目标响应"), {38, legendY, 88, 16}, 10, hifi::copper);
        hifi::screenLabel(g, u("— 上次已应用"), {125, legendY, 100, 16}, 10, appliedColour);
    }
    else
    {
        hifi::screenLabel(g, showApplied ? u("已应用响应 / dB · 拖点调节频率与增益") : u("目标响应 / dB · 拖点调节频率与增益"),
            {38, legendY, getWidth() - 405, 16}, 10, hifi::muted);
    }
    hifi::screenLabel(g, linear ? linearCaption : u("圆点为单段增益，曲线包含前级"), {38, responseScreenBounds().getBottom() - 16, getWidth() - 400, 14}, 10, hifi::muted);
    const auto rate = juce::String(displayRate() / 1000, 1) + " kHz"
        + (effect.isPrepared() ? juce::String() : u(" 预览"));
    juce::String delay;
    if (linear)
    {
        if (effect.isPrepared())
            delay = u(" · DSP ") + juce::String(1000.0 * effect.getLatencySamples() / displayRate(), 1) + " ms";
        else if (const auto samples = LinearParametricEq::minimumLatencySamples(displayRate(), effect.prefersShorterFir()))
            delay = u(" · FIR 至少 ") + juce::String(std::floor(10000.0 * samples / displayRate()) / 10.0, 1) + " ms";
    }
    hifi::screenLabel(g, rate + delay + (responseClipped || (twoCurves && appliedResponseClipped) ? u(" · 超出图幅") : juce::String()),
        {getWidth() - 348, responseScreenBounds().getBottom() - 16, 320, 14}, 10, hifi::accent);
    }
    if (g.getClipBounds().getBottom() < getHeight() - 29) return;
    const auto bank = effect.tuningComparisonSelection() == 1 ? u("B 组   ·   ") : juce::String();
    const auto message = profileNotice.isNotEmpty() ? profileNotice : detailed
        ? (linear ? u("灯环显示整体输出峰值   ·   线性相位延迟固定，可能出现前振铃")
                  : u("灯环显示整体输出峰值   ·   提升增益后可用「预留余量」降低前级"))
        : u("灯环显示整体输出峰值   ·   双击旋钮复位");
    hifi::screenLabel(g, bank + message, {27, getHeight() - (getHeight()<420 ? 22 : 26), getWidth() - 54, 20},
        11, profileNotice.isNotEmpty() ? hifi::accent : hifi::muted);
}
juce::String ParametricEqEditor::saveProfile(const juce::File& file, bool draft)
{
    if (file == juce::File() || file.isDirectory()) return u("请选择 EQ 文件路径，不能保存到目录本身。");
    juce::MemoryBlock state;
    if (draft)
    {
        if (!linear || !effect.writeProfileTargets(state)) return u("无法保存目标草稿，请核对 EQ 参数。");
    }
    else effect.getCurrentProfileState(state);
    EqSettings validated;
    if ((!draft && !effect.stateSaveSucceeded()) || !ParametricEqKernel::decodeState(state.getData(), state.getSize(), validated))
        return linear ? u("无法保存：目标尚未完全应用或无法生成；等待更新完成，或停止后保存参数草稿。") : u("无法保存：当前 EQ 参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(state.getData(), state.getSize())) return u("无法写入 EQ 配置文件。");
        stream->flush();
        if (stream->getStatus().failed()) return u("无法完成 EQ 配置文件写入。");
    }
    if (!temporary.overwriteTargetFileWithTemporary()) return u("无法替换 EQ 配置文件，检查目标路径权限。");
    return {};
}
juce::String ParametricEqEditor::loadProfile(const juce::File& file)
{
    auto stream = file.createInputStream();
    std::array<uint8_t, ParametricEqKernel::stateSize> bytes{}; uint8_t extra = 0; EqSettings validated;
    if (!stream || stream->read(bytes.data(), int(bytes.size())) != int(bytes.size())
        || stream->read(&extra, 1) != 0 || !ParametricEqKernel::decodeState(bytes.data(), bytes.size(), validated))
        return u("EQ 文件无效或版本不支持，当前参数保持不变。");
    endDrag();
    for (auto* p : effect.getParameters()) p->beginChangeGesture();
    effect.setStateInformation(bytes.data(), int(bytes.size()));
    for (auto* p : effect.getParameters()) p->endChangeGesture();
    if (!effect.stateWasAccepted()) return u("无法采用 EQ 参数。");
    // A file may repeat a band's current gain without notifying; clear explicitly.
    for (auto& band : bands) band->clearCompare();
    return {};
}
juce::String ParametricEqEditor::equalizerApoText() const
{
    const auto settings = effect.settings();
    if (!ParametricEqKernel::validSettings(settings)) return {};
    auto number = [](double value)
    {
        char bytes[64]{};
        const auto converted = std::to_chars(bytes, bytes + sizeof(bytes), value, std::chars_format::general,
            std::numeric_limits<double>::max_digits10);
        return converted.ec == std::errc{} ? juce::String::fromUTF8(bytes, int(converted.ptr - bytes)) : juce::String();
    };
    const auto rate = displayRate();
    juce::String text = "# AURA - one Parametric EQ instance, not the entire processing chain\n"
        "# Reference sample rate: " + number(rate) + " Hz"
        + (effect.isPrepared() ? " (prepared DSP format)\n" : " (unprepared 48 kHz preview)\n")
        + "# Fc uses the effective AURA limit of 0.45 * reference rate.\n"
        "# Same-rate target response only; no device installation or configuration applied.\n"
        "# Shelf S=1 is exported as Q=1/sqrt(2); no loudness matching or auto headroom.\n"
        "Preamp: " + number(settings.preampDb) + " dB\n";
    if (linear)
        text = "# Source: AURA linear-phase machine; target magnitude parameters only.\n"
               "# FIR phase/latency are not exported; the importing tool determines phase.\n" + text;
    for (size_t i = 0; i < settings.bands.size(); ++i)
    {
        const auto& band = settings.bands[i];
        const bool shelf = i == 0 || i == 4;
        text += "Filter " + juce::String(int(i + 1)) + ": ON " + (i == 0 ? "LSC" : i == 4 ? "HSC" : "PK")
            + " Fc " + number(std::min(double(band.frequencyHz), rate * .45)) + " Hz Gain "
            + number(band.gainDb) + " dB Q " + number(shelf ? std::sqrt(.5) : double(band.q)) + "\n";
    }
    return text;
}
juce::String ParametricEqEditor::exportApoProfile(const juce::File& file)
{
    if (file == juce::File() || file.isDirectory()) return u("请选择文本文件路径，不能导出到目录本身。");
    const auto text = equalizerApoText();
    if (text.isEmpty()) return u("无法导出：当前 EQ 参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(text.toRawUTF8(), size_t(text.getNumBytesAsUTF8()))) return u("无法写入 EQ 文本。");
        stream->flush();
        if (stream->getStatus().failed()) return u("无法完成 EQ 文本写入。");
    }
    return temporary.overwriteTargetFileWithTemporary() ? juce::String() : u("无法替换 EQ 文本，检查目标路径权限。");
}
void ParametricEqEditor::chooseProfile(ProfileAction action)
{
    if (profileChooser) return;
    const bool saving = action != ProfileAction::load;
    const bool apoText = action == ProfileAction::exportApo, draft = action == ProfileAction::saveDraft;
    endDrag(); load.setEnabled(false); save.setEnabled(false); exportApo.setEnabled(false);
    profileChooser = std::make_unique<juce::FileChooser>(apoText ? u("导出 Equalizer APO 文本") : draft ? u("另存未应用的 EQ 目标")
            : saving ? u("保存 EQ 参数") : u("载入 EQ 参数"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(apoText ? "AURA-tone.txt" : draft ? "YourRack-EQ-draft.eqp" : "AURA-tone.eqp"),
        apoText ? "*.txt" : "*.eqp", true, false, this);
    juce::Component::SafePointer<ParametricEqEditor> safe(this);
    const int chooserFlags = juce::FileBrowserComponent::canSelectFiles | (saving
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting
        : juce::FileBrowserComponent::openMode);
    profileChooser->launchAsync(chooserFlags, [safe, saving, apoText, draft](const juce::FileChooser& chooser)
    {
        if (!safe) return;
        const auto selected = chooser.getResult();
        if (selected != juce::File())
        {
            const auto error = apoText ? safe->exportApoProfile(selected) : saving ? safe->saveProfile(selected, draft) : safe->loadProfile(selected);
            safe->profileNotice = error.isNotEmpty() ? error : apoText ? u("APO 文本已导出 · 未应用系统设备")
                : draft ? u("目标草稿已保存 · 可重新载入调节") : saving ? u("EQ 参数已保存 · 未应用系统设备")
                : safe->linear ? u("EQ 目标已载入 · 运行中后台生成") : u("已载入本实例 EQ 参数");
            safe->load.setTooltip(error.isNotEmpty() ? error : safe->linear
                ? u("载入五段和前级目标；运行中后台生成。无法达到误差要求时保留有效滤波器。")
                : u("仅载入本实例的五段 EQ 和前级参数。"));
        }
        safe->load.setEnabled(true); safe->save.setEnabled(true); safe->exportApo.setEnabled(true); safe->repaint();
        // The chooser cannot be destroyed from inside its completion callback.
        juce::MessageManager::callAsync([safe]
        {
            if (safe)
            {
                safe->profileChooser.reset();
                if (safe->linear) safe->updateLinearInformation();
            }
        });
    });
}
std::optional<ParametricEqEditor::BandHit> ParametricEqEditor::bandAt(juce::Point<float> position, float radius) const
{
    const auto area = plot();
    if (!area.contains(position)) return {};
    const auto settings = effect.settings();
    const double maxHz = std::min(20000.0, displayRate() * .45);
    std::optional<BandHit> hit;
    for (int i = 0; i < 5; ++i)
    {
        const auto& b = settings.bands[size_t(i)];
        if (!std::isfinite(b.frequencyHz) || !std::isfinite(b.gainDb)) continue;
        const juce::Point<float> centre(
            area.getX() + float(std::log(std::min(double(b.frequencyHz), maxHz) / 20.0) / std::log(maxHz / 20.0)) * area.getWidth(),
            area.getCentreY() - b.gainDb / 24 * area.getHeight() * .5f);
        const float distance = position.getDistanceFrom(centre);
        if (distance < radius || (hit && distance == radius && i == selectedBand))
        {
            radius = distance;
            hit = BandHit{i, centre};
        }
    }
    return hit;
}
int ParametricEqEditor::widthBandAt(juce::Point<float> position) const
{
    const auto hit = bandAt(position, 18.f);
    return hit && hit->index > 0 && hit->index < 4 ? hit->index : -1;
}
void ParametricEqEditor::mouseDown(const juce::MouseEvent& event)
{
    updateProbe(event.position);
    endDrag();
    if (!event.mods.isLeftButtonDown()) return;
    if (const auto hit = bandAt(event.position, 24.f))
    {
        dragging = hit->index;
        dragOffset = hit->centre - event.position;
        const auto band = effect.settings().bands[size_t(dragging)];
        dragStartFrequency = band.frequencyHz;
        dragStartGain = band.gainDb;
        selectBand(dragging);
        grabKeyboardFocus();
        for (const auto* suffix : {"Hz", "Gain"}) parameter(effect, "band" + juce::String(dragging + 1) + suffix)->beginChangeGesture();
    }
}
void ParametricEqEditor::mouseDrag(const juce::MouseEvent& event)
{
    updateProbe(event.position);
    if (dragging < 0) return;
    const auto area = plot(); const double maxHz = std::min(20000.0, displayRate() * .45);
    const auto point = event.position + dragOffset;
    const double hz = 20 * std::pow(maxHz / 20, juce::jlimit(0.0, 1.0, double((point.x - area.getX()) / area.getWidth())));
    const double gain = juce::jlimit(-12.0, 12.0, double((area.getCentreY() - point.y) / area.getHeight()) * 48);
    const auto prefix = "band" + juce::String(dragging + 1);
    if (!event.mods.isShiftDown())
        effect.setParameterPlain(prefix + "Hz", event.position.x == event.mouseDownPosition.x ? dragStartFrequency : float(hz));
    effect.setParameterPlain(prefix + "Gain", event.position.y == event.mouseDownPosition.y ? dragStartGain : float(gain));
    refreshProbe(); repaint(responseScreenBounds());
}
void ParametricEqEditor::endDrag()
{
    if (dragging >= 0) for (const auto* suffix : {"Hz", "Gain"}) parameter(effect, "band" + juce::String(dragging + 1) + suffix)->endChangeGesture();
    dragging = -1;
    updateHistoryControls();
}
void ParametricEqEditor::mouseUp(const juce::MouseEvent& event)
{
    if (dragging >= 0 && event.getNumberOfClicks() == 2 && !event.mouseWasDraggedSinceMouseDown())
    {
        effect.setParameterPlain("band" + juce::String(dragging + 1) + "Gain", 0.f);
        refreshProbe();
        repaint(responseScreenBounds());
    }
    endDrag();
    updateProbe(event.position);
}
void ParametricEqEditor::mouseWheelMove(const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel)
{
    const int band = widthBandAt(event.position);
    if (band < 0 || wheel.deltaY == 0 || !std::isfinite(wheel.deltaY) || event.mods.isAnyModifierKeyDown())
    {
        juce::AudioProcessorEditor::mouseWheelMove(event, wheel);
        return;
    }
    if (dragging >= 0 || historyGestures || profileChooser || !isEnabled()) return;

    const auto id = "band" + juce::String(band + 1) + "Q";
    auto* control = parameter(effect, id);
    const auto& range = control->getNormalisableRange();
    const auto current = control->convertFrom0to1(control->getValue());
    const auto target = range.snapToLegalValue(float(juce::jlimit(double(range.start), double(range.end),
        double(current) * std::exp(double(wheel.deltaY) * 2.0))));
    selectBand(band);
    if (target != current)
    {
        control->beginChangeGesture();
        effect.setParameterPlain(id, target);
        control->endChangeGesture();
        refreshProbe();
        repaint(responseScreenBounds());
    }
    updateProbe(event.position);
}
void ParametricEqEditor::mouseMove(const juce::MouseEvent& event) { updateProbe(event.position); }
void ParametricEqEditor::mouseExit(const juce::MouseEvent&) { updateProbe({-1, -1}); }
void ParametricEqEditor::updateProbe(juce::Point<float> point)
{
    const auto area = plot();
    const auto position = area.contains(point) ? juce::jlimit(0.f, 1.f, (point.x - area.getX()) / area.getWidth()) : -1;
    probePoint = point;
    if (probePosition == position && probeWidthBand == widthBandAt(point)) return;
    probePosition = position;
    refreshProbe(); repaint(responseScreenBounds());
}
void ParametricEqEditor::refreshProbe()
{
    probeWidthBand = widthBandAt(probePoint);
    if (probePosition < 0)
    {
        probeReadout.setText(u("指向曲线查看总增益"), juce::dontSendNotification);
        return;
    }
    const double maxHz = std::min(20000.0, displayRate() * .45);
    const double hz = 20 * std::pow(maxHz / 20, double(probePosition));
    const auto settings = effect.settings();
    const double db = ParametricEqProcessor::responseDb(settings, displayRate(), hz);
    const auto widthHint = probeWidthBand >= 0
        ? "    Q " + juce::String(settings.bands[size_t(probeWidthBand)].q, 2) + u(" · 滚轮调宽度") : juce::String();
    probeReadout.setText(juce::String(hz, 1) + " Hz  /  " + (std::isfinite(db) ? juce::String(db, 2) + " dB" : u("响应不可用"))
        + widthHint, juce::dontSendNotification);
}
juce::String ParametricEqEditor::screenshot(const juce::File& file)
{
    if (linear) updateLinearInformation();
    refreshResponsePresentation();
    refreshProbe();
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create EQ screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write EQ screenshot.";
}
ParametricEqEditor::HistoryState ParametricEqEditor::historyState() const
{
    HistoryState values{}; const auto& controls = effect.getParameters();
    jassert(controls.size() == int(values.size()));
    for (size_t n = 0; n < values.size() && n < size_t(controls.size()); ++n)
        if (auto* value = dynamic_cast<juce::AudioParameterFloat*>(controls[int(n)])) values[n] = value->get();
    return values;
}
void ParametricEqEditor::discardHistory()
{ undoStates.clear(); redoStates.clear(); gestureStart.reset(); updateHistoryControls(); }
void ParametricEqEditor::syncHistory()
{
    const auto generation = foreignHistoryChanges.load(std::memory_order_acquire);
    if (generation != seenForeignHistoryChanges)
    { seenForeignHistoryChanges = generation; discardHistory(); }
}
void ParametricEqEditor::parameterValueChanged(int index, float)
{
    auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    if (!manager || !manager->isThisTheMessageThread())
    { foreignHistoryChanges.fetch_add(1, std::memory_order_release); return; }
    if (restoringHistory) return;
    triggerAsyncUpdate();
    syncHistory();
    if (index < 0 || index >= 14 || !(historyGestures & (1u << index))) discardHistory();
}
void ParametricEqEditor::parameterGestureChanged(int index, bool starting)
{
    auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    if (!manager || !manager->isThisTheMessageThread())
    { foreignHistoryChanges.fetch_add(1, std::memory_order_release); return; }
    if (restoringHistory || index < 0 || index >= 14) return;
    syncHistory(); const uint32_t bit = 1u << index;
    if (starting)
    {
        if (!historyGestures) gestureStart = historyState();
        historyGestures |= bit;
    }
    else
    {
        historyGestures &= ~bit;
        if (!historyGestures && gestureStart)
        {
            if (*gestureStart != historyState())
            {
                if (undoStates.size() == 64) undoStates.erase(undoStates.begin());
                undoStates.push_back(*gestureStart); redoStates.clear();
            }
            gestureStart.reset();
        }
    }
    updateHistoryControls();
}
void ParametricEqEditor::updateHistoryControls()
{
    const bool idle = !historyGestures && dragging < 0 && !profileChooser;
    undoEq.setEnabled(idle && !undoStates.empty()); redoEq.setEnabled(idle && !redoStates.empty());
    compareA.setEnabled(idle); compareB.setEnabled(idle);
    detailView.setEnabled(idle);
    const auto tuningBank = effect.tuningComparisonSelection();
    compareA.setToggleState(tuningBank == 0, juce::dontSendNotification);
    compareB.setToggleState(tuningBank == 1, juce::dontSendNotification);
    copyTuningButton.setButtonText(u(tuningBank == 0 ? "复制 A → B" : "复制 B → A"));
    copyTuningButton.setEnabled(idle && effect.tuningComparisonDiffers());
}
void ParametricEqEditor::copyTuning()
{
    syncHistory();
    if (historyGestures || dragging >= 0 || profileChooser) return;
    effect.copyTuningComparison();
    updateHistoryControls(); repaint(); // No audio parameter write or Undo entry.
}
void ParametricEqEditor::switchTuning(int selection)
{
    syncHistory();
    if (selection < 0 || selection > 1 || selection == effect.tuningComparisonSelection()
        || historyGestures || dragging >= 0 || profileChooser) return;
    // Owner recall brackets linearRestoreRevision. Gestures retain one Undo step.
    for (auto* control : effect.getParameters()) control->beginChangeGesture();
    const bool accepted = effect.selectTuningComparison(selection);
    for (auto* control : effect.getParameters()) control->endChangeGesture();
    if (!accepted)
    { profileNotice = u("无法切换 EQ 调音，当前设置保持。"); repaint(); return; }
    for (auto& band : bands) band->clearCompare();
    profileNotice = linear ? u("调音目标已选择 · 运行中后台生成") : u("调音已切换");
    updateHistoryControls(); if (linear) updateLinearInformation();
    refreshProbe(); repaint();
}
void ParametricEqEditor::stepHistory(bool redo)
{
    syncHistory();
    if (historyGestures || dragging >= 0 || profileChooser) return;
    auto& from = redo ? redoStates : undoStates; auto& to = redo ? undoStates : redoStates;
    if (from.empty()) return;
    const auto before = historyState(), target = from.back();
    // EQP1 is the existing profile format. Capture raw float controls, including
    // pending targets, rather than asking the processor to save an audible FIR.
    std::array<uint8_t, ParametricEqKernel::stateSize> bytes{};
    std::copy_n("EQP1", 4, bytes.begin());
    for (size_t n = 0; n < target.size(); ++n)
    {
        const auto bits = std::bit_cast<uint32_t>(target[n]);
        for (unsigned b = 0; b < 4; ++b) bytes[4 + n * 4 + b] = uint8_t(bits >> (b * 8));
    }
    EqSettings checked;
    if (!ParametricEqKernel::decodeState(bytes.data(), bytes.size(), checked))
    { discardHistory(); profileNotice = u("撤销参数无效，当前设置保持。"); repaint(); return; }
    {
        const juce::ScopedValueSetter<bool> applying(restoringHistory, true);
        for (auto* control : effect.getParameters()) control->beginChangeGesture();
        effect.applyProfileTargets(bytes.data(), int(bytes.size()));
        for (auto* control : effect.getParameters()) control->endChangeGesture();
    }
    if (!effect.stateWasAccepted())
    { discardHistory(); profileNotice = u("无法恢复 EQ 参数。"); repaint(); return; }
    from.pop_back(); if (to.size() == 64) to.erase(to.begin()); to.push_back(before);
    for (auto& band : bands) band->clearCompare();
    profileNotice = linear ? u("参数目标已恢复 · 运行中后台生成") : u("EQ 参数已恢复");
    syncHistory(); updateHistoryControls();
    if (linear) updateLinearInformation();
    refreshProbe(); repaint();
}
bool ParametricEqEditor::keyPressed(const juce::KeyPress& key)
{
    const int modifiers = key.getModifiers().getRawFlags();
    const bool redo = modifiers == (juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier);
    if ((key.getKeyCode() != 'Z' && key.getKeyCode() != 'z')
        || (!redo && modifiers != juce::ModifierKeys::commandModifier)) return false;
    for (auto* focus = juce::Component::getCurrentlyFocusedComponent(); focus && focus != this; focus = focus->getParentComponent())
        if (dynamic_cast<juce::TextEditor*>(focus)) return false;
    stepHistory(redo); return true; // Empty history must not reach rack undo.
}
}
