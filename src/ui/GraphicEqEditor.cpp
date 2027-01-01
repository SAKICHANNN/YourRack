#include "GraphicEqEditor.h"
#include "SignalMeterStyle.h"
#include "ParameterText.h"
#include "audio/GraphicEqText.h"
#include "audio/SampleRates.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace aura
{
namespace
{
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
using PhaseMode = GraphicEqDesign::PhaseMode;
juce::String phaseLabel(PhaseMode mode)
{
    if (mode == PhaseMode::shortLinearPhase) return u("短延迟线性相位");
    if (mode == PhaseMode::linearPhase) return u("线性相位");
    return u("最小相位");
}
juce::String linearPhaseMinimumDelay(uint32_t preparedRate, PhaseMode mode)
{
    constexpr uint32_t referenceRate = 48000;
    const auto rate = preparedRate ? preparedRate : referenceRate;
    const auto taps = GraphicEqDesign::tapCount(rate, mode);
    if (!taps) return {};
    const auto samples = MatrixConvolver::latencySamples + (taps - 2) / 2;
    return u("FIR 延迟至少约 ") + juce::String(samples * 1000.0 / rate, 0) + u(" ms（")
        + u(preparedRate ? "内部 " : "参考 ") + juce::String(rate / 1000.0, 1) + u(" kHz）");
}
juce::String writeNewCurveText(const juce::File& file, const juce::String& text)
{
    if (file == juce::File() || !file.hasFileExtension("txt") || text.isEmpty()
        || text.getNumBytesAsUTF8() > GraphicEqText::maxTextBytes)
        return u("请选择新的 .txt 文件路径；曲线文本必须有效且不超过 64 KiB。");
#if JUCE_WINDOWS
    const auto handle = CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_WRITE | DELETE,
        0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return u("目标已存在或无法创建，请使用新文件名。Win32 ") + juce::String(GetLastError());
    DWORD written = 0;
    const bool complete = WriteFile(handle, text.toRawUTF8(), DWORD(text.getNumBytesAsUTF8()), &written, nullptr)
        && written == text.getNumBytesAsUTF8() && FlushFileBuffers(handle);
    if (!complete)
    {
        const auto error = GetLastError(); FILE_DISPOSITION_INFO remove{TRUE};
        const bool removed = SetFileInformationByHandle(handle, FileDispositionInfo, &remove, sizeof(remove)) != FALSE;
        CloseHandle(handle);
        return u("文本写入未完成。Win32 ") + juce::String(error)
            + (removed ? juce::String() : u("；新建的部分文件未能清除，请检查目标。"));
    }
    return CloseHandle(handle) ? juce::String() : u("文件关闭未确认，请检查目标后重新导出。");
#else
    const int descriptor = ::open(file.getFullPathName().toRawUTF8(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (descriptor < 0) return u("目标已存在或无法创建，请使用新文件名。errno ") + juce::String(errno);
    size_t offset = 0; const auto bytes = text.getNumBytesAsUTF8(); int error = 0;
    while (offset < bytes)
    {
        const auto count = ::write(descriptor, text.toRawUTF8() + offset, bytes - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { error = count < 0 ? errno : EIO; break; }
        offset += size_t(count);
    }
    if (!error && ::fsync(descriptor) != 0) error = errno;
    if (::close(descriptor) != 0 && !error) error = errno;
    return error ? u("新建文本写入未完成，请检查目标。errno ") + juce::String(error) : juce::String();
#endif
}
}
class GraphicEqEditor::SourceDisplay final : public juce::Component
{
public:
    explicit SourceDisplay(const juce::String& text)
    {
        juce::StringArray physical; physical.addLines(text);
        for (const auto& line : physical)
        {
            if (line.isEmpty()) rows.add("");
            const bool cjk = std::any_of(line.begin(), line.end(), [](juce::juce_wchar c) { return c >= 0x2e80; });
            const int width = cjk ? 40 : 74;
            for (int start = 0; start < line.length(); start += width)
                rows.add(line.substring(start, start + width));
        }
        if (rows.isEmpty()) rows.add(u("没有附带文本原文。"));
        setSize(640, juce::jmax(240, rows.size() * 22 + 18));
        setTitle(u("已应用曲线的文本 · 只读"));
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff101714));
        const auto clip = g.getClipBounds();
        const int first = juce::jmax(0, (clip.getY() - 8) / 22);
        const int last = juce::jmin(rows.size(), (clip.getBottom() + 21) / 22);
        for (int i = first; i < last; ++i)
            hifi::screenLabel(g, rows[i], {12, 8 + i * 22, getWidth() - 24, 21}, 13, hifi::accent);
    }
private:
    juce::StringArray rows;
};

struct GraphicEqEditor::ResponseJob
{
    GraphicEqResponsePreview preview{{}, 0};
    std::atomic<bool> ready{false};
    std::uint64_t generation = 0;
};

GraphicEqEditor::GraphicEqEditor(GraphicEqProcessor& owner)
    : AudioProcessorEditor(owner), effect(owner), snapshotLifetime(owner.preparedLifetimeId()),
      response({}, 0), savedCurve(owner.curve()),
      draft(savedCurve), savedPhase(owner.phaseMode()), stagedPhase(savedPhase),
      savedTitle(juce::String::fromUTF8(owner.title().c_str())),
      preparedRate(owner.preparedSampleRate()), preparedTaps(owner.tapCount()),
      gridErrorDb(owner.maximumErrorDb()), gridErrorHz(owner.worstErrorHz())
{
    // Short previews can be included in the first paint; longer FIRs would
    // make the interface wait for a full frequency-grid evaluation.
    constexpr size_t inlinePreviewTaps = 16384;
    displayedAudible = owner.audibleCurveGeneration();
    responseNeedsRefresh = preparedTaps > inlinePreviewTaps;
    if (!responseNeedsRefresh)
        response = GraphicEqResponsePreview(owner.preparedImpulse(), preparedRate, owner.firGroupDelaySamples());
    else if (!owner.liveCurveEditPending())
        serviceResponsePreview();
    setLookAndFeel(&theme);
    setTitle(u("曲线 EQ"));
    mix.setComponentID("mix"); mix.setTitle(u("校正混合 / MIX"));
    mix.setTooltip(u("随拖动实时平滑调节；双击恢复100%。两路保持计算延迟对齐；低于100%时可能因相位叠加改变曲线，不是按dB线性减半。"));
    mix.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    mix.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
    mix.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 110, 26);
    mix.setDoubleClickReturnValue(true, 100);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "mix")
        {
            attachment = std::make_unique<juce::SliderParameterAttachment>(*ranged, mix);
            configureParameterText(mix, *ranged); break;
        }
    addAndMakeVisible(mix);
    hifi::installSignalMeter(trim);
    trim.setComponentID("trim"); trim.setTitle(u("输出微调 / TRIM"));
    trim.setTooltip(u("校正混合之后的独立输出增益，左右同步；也作用于MIX为0%的原声。随拖动20ms平滑改变，双击回到0dB。不改导入曲线和文件前级，不自动匹配响度，也不是限幅器；正增益可能过载。"));
    trim.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    trim.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
    trim.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 110, 26);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "trim")
        {
            trimAttachment = std::make_unique<juce::SliderParameterAttachment>(*ranged, trim);
            configureParameterText(trim, *ranged); break;
        }
    addAndMakeVisible(trim);
    showSource.setButtonText(u("查看曲线文本")); showSource.setComponentID("graphicEqSource");
    showSource.setTooltip(u("只显示已应用的曲线，文本不可编辑。"));
    showSource.onClick = [this]
    {
        sourceShown = !sourceShown;
        if (sourceShown) updateSourceDisplay();
        viewport.setVisible(sourceShown);
        showSource.setButtonText(u(sourceShown ? "返回曲线" : "查看曲线文本"));
        showSource.setToggleState(sourceShown, juce::dontSendNotification); repaint();
        updateDraftControls();
    };
    addAndMakeVisible(showSource);
    transientHeadroom.setComponentID("curveTransientHeadroom");
    transientHeadroom.setButtonText(u("瞬态余量"));
    transientHeadroom.setTooltip(u("按已应用FIR的系数绝对值总和保守降低TRIM，预留1dB采样余量；覆盖所有MIX，可能明显降低音量。只改固定增益，不压缩动态、不改曲线或延迟。假设进入本EQ的样值不超过1；20ms增益过渡完成后适用。不是采样间峰值、整链或DAC保护。改曲线后需重新计算；双击TRIM可撤回到0dB。"));
    transientHeadroom.onClick = [this] { reserveTransientHeadroom(); };
    addAndMakeVisible(transientHeadroom);
    exportCurve.setComponentID("curveExportText"); exportCurve.setButtonText(u("导出目标曲线…"));
    exportCurve.setTooltip(u("保存点击当时的目标频点和曲线前级；未应用草稿或实时请求也能导出。MIX、TRIM、FIR与延迟不包含；线性相位需在导入时另选。使用新 .txt 文件，不覆盖原文件。"));
    exportCurve.onClick = [this] { chooseCurveExport(); }; addAndMakeVisible(exportCurve);
    curveTools.setComponentID("curveTools"); curveTools.setButtonText(u("曲线工具  ▾"));
    curveTools.onClick = [this] { showCurveTools(); }; addAndMakeVisible(curveTools);
    detailView.setComponentID("curveDetails");
    detailView.setTooltip(u("切换混合、输出、相位和延迟详情，保留当前曲线。"));
    detailView.onClick = [this] { setDetailView(!detailShown); };
    addChildComponent(detailView);
    viewport.setScrollBarsShown(true, false);
    viewport.setTitle(u("已应用曲线的文本 · 只读")); addChildComponent(viewport);
    const auto configureDraftDial = [this](juce::Slider& slider, const char* id, const char* title,
                                            double low, double high, double defaultValue, const char* suffix)
    {
        slider.setComponentID(id); slider.setTitle(u(title));
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 124, 26);
        slider.setRange(low, high); configureControlInteraction(slider, defaultValue);
        slider.setWantsKeyboardFocus(true);
        slider.textFromValueFunction = [suffix](double value) { return juce::String(value, 2) + suffix; };
        const auto unit = juce::String(suffix).trim();
        slider.valueFromTextFunction = [&slider, unit](const juce::String& text)
        { return parseControlText(text, unit, slider.getMinimum(), slider.getMaximum()).value_or(slider.getValue()); };
        slider.updateText();
        slider.onDragStart = [this] { beginDraftGesture(); };
        slider.onDragEnd = [this] { endDraftGesture(); };
        addChildComponent(slider);
    };
    configureDraftDial(frequency, "curveFrequency", "频点 / Hz", 20, 20000, 1000, " Hz");
    frequency.setSkewFactorFromMidPoint(std::sqrt(20.0 * 20000.0));
    configureDraftDial(gain, "curveGain", "频点增益 / dB", -100, 24, 0, " dB");
    configureDraftDial(preamp, "curvePreamp", "曲线前级 / dB", -24, 0, 0, " dB");
    hifi::installSignalMeter(gain);hifi::installSignalMeter(preamp);
    gain.setDescription(u("灯环共用当前机器输出峰值（dBFS），包含机柜微调、旁通和干湿混合；不是频点电平或未应用草稿的测量。"));
    preamp.setDescription(gain.getDescription());
    frequency.setTooltip(u("连续调节选中频点；不能越过相邻频点。双击回到1000Hz（受相邻点限制）。"));
    gain.setTooltip(u("连续调节选中频点的增益，双击回到0dB；只改草稿。"));
    preamp.setTooltip(u("草稿曲线整体前级，-24至0dB；双击回到0dB。")+preamp.getDescription());
    gain.setTooltip(gain.getTooltip()+gain.getDescription());
    frequency.onValueChange = [this]
    {
        if (!syncingControls && canEdit() && selectedPoint >= 0)
            setSelectedPoint(frequency.getValue(), draft.points[size_t(selectedPoint)].gainDb);
    };
    gain.onValueChange = [this]
    {
        if (!syncingControls && canEdit() && selectedPoint >= 0)
            setSelectedPoint(draft.points[size_t(selectedPoint)].frequencyHz, gain.getValue());
    };
    preamp.onValueChange = [this]
    {
        if (!syncingControls && canEdit())
        {
            auto before = gestureStart ? std::nullopt : std::optional{draftState()};
            draft.preampDb = preamp.getValue();
            draftEdited(std::move(before));
        }
    };
    const auto configureButton = [this](juce::TextButton& button, const char* id, const char* text)
    { button.setComponentID(id); button.setButtonText(u(text)); addChildComponent(button); };
    configureButton(addPoint, "curveAdd", "添加频点");
    configureButton(deletePoint, "curveDelete", "删除频点");
    addPoint.setTooltip(u("在间距最大的两个频点之间加点。也可在图上双击或直接拖动空白处。"));
    deletePoint.setTooltip(u("删除选中的频点，至少保留一个。选中图上的频点后也可以按 Delete。"));
    configureButton(applyCurve, "curveApply", "应用曲线");
    applyCurve.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff88542f));
    applyCurve.setDescription(u("将曲线和相位应用到机架草稿。保存整个机架请用顶部按钮。"));
    configureButton(resetCurve, "curveReset", "还原曲线");
    resetCurve.setTooltip(u("还原到已应用的曲线和相位，保留混合与输出微调。"));
    phase.setComponentID("curvePhase");
    phase.setTitle(u("曲线 EQ 相位"));
    for (const auto mode : {PhaseMode::minimumPhase, PhaseMode::linearPhase, PhaseMode::shortLinearPhase})
        phase.addItem(phaseLabel(mode), int(mode) + 1);
    addChildComponent(phase);
    configureButton(undoCurve, "curveUndo", "撤销");
    configureButton(redoCurve, "curveRedo", "重做");
    configureButton(headroom, "curveHeadroom", "预留余量");
    headroom.setTooltip(u("按目标曲线最高增益，降低前级以预留1dB；保留已有更低前级，可撤销。不是限幅器，不保证FIR瞬态或整链不削波；MIX、TRIM与后续处理不计入。前级最低-24dB，不足时提示。"));
    headroom.onClick = [this] { reserveHeadroom(); };
    undoCurve.setTooltip(u("撤销本次打开内的一步曲线编辑；连续拖动算一步。Ctrl+Z / ⌘Z。MIX、TRIM和机架接线保持。"));
    redoCurve.setTooltip(u("重做曲线编辑；新编辑后重做记录清除。Ctrl+Shift+Z / ⌘Shift+Z。"));
    undoCurve.onClick = [this] { stepHistory(false); };
    redoCurve.onClick = [this] { stepHistory(true); };
    setWantsKeyboardFocus(true);
    addPoint.onClick = [this]
    {
        if (!canEdit() || draft.points.size() >= GraphicEqDesign::maxPoints) return;
        double left = 20, bestLeft = 20, bestRight = 20000, widest = -1;
        for (size_t i = 0; i <= draft.points.size(); ++i)
        {
            const double right = i < draft.points.size() ? draft.points[i].frequencyHz : 20000;
            const double width = std::log(right / left);
            if (width > widest) { widest = width; bestLeft = left; bestRight = right; }
            left = right;
        }
        const double hz = std::sqrt(bestLeft * bestRight);
        const auto db = GraphicEqDesign::targetDb(draft, hz) - draft.preampDb;
        insertPoint(hz, std::isfinite(db) ? db : 0);
    };
    deletePoint.onClick = [this]
    {
        if (!canEdit() || selectedPoint < 0 || draft.points.size() <= 1) return;
        auto before = draftState();
        draft.points.erase(draft.points.begin() + selectedPoint);
        selectedPoint = juce::jmin(selectedPoint, int(draft.points.size()) - 1);
        draftEdited(std::move(before));
    };
    resetCurve.onClick = [this]
    {
        if (!canEdit()) return;
        auto before = draftState(); draft = savedCurve; stagedPhase = savedPhase;
        selectedPoint = draft.points.empty() ? -1 : juce::jlimit(0, int(draft.points.size()) - 1, selectedPoint);
        draftEdited(std::move(before));
    };
    phase.onChange = [this]
    {
        const auto selected = static_cast<PhaseMode>(phase.getSelectedId() - 1);
        if (!canEdit() || liveEditing || !GraphicEqDesign::validPhase(selected))
        {
            phase.setSelectedId(int(stagedPhase) + 1, juce::dontSendNotification);
            return;
        }
        if (selected == stagedPhase) return;
        auto before = draftState();
        stagedPhase = selected;
        draftEdited(std::move(before));
    };
    applyCurve.onClick = [this]
    {
        std::string error;
        if (!canEdit() || axesFrozen || graphDragging || !draftChanged() || !GraphicEqDesign::validate(draft, error)) return;
        // Copy everything needed before dispatch: a successful owner may replace
        // this editor. There is deliberately no access to this after the call.
        auto action = commitAction;
        auto submittedCurve = draft;
        const auto submittedPhase = stagedPhase;
        commitPending = true; graphDragging = false; axesFrozen = false; commitError.clear();
        updateDraftControls(); repaint();
        action(std::move(submittedCurve), submittedPhase);
    };
    updateDraftControls(); setSize(1020, 508); startTimerHz(20);
}
GraphicEqEditor::~GraphicEqEditor()
{
    stopTimer(); curveExportChooser.reset(); viewport.setViewedComponent(nullptr, false); attachment.reset(); trimAttachment.reset(); setLookAndFeel(nullptr);
}
void GraphicEqEditor::setDetailView(bool open)
{
    if (!canEdit() || graphDragging || axesFrozen || sourceShown || detailShown == open) return;
    detailShown = open;
    updateDraftControls();
    resized();
    repaint();
}
void GraphicEqEditor::setPreviewSampleRate(double rate)
{
    const auto next = supportedInternalProcessingSampleRate(rate) ? uint32_t(rate) : 0u;
    if (next == previewRate) return;
    previewRate = next;
    updateDraftControls();
    repaint();
}
void GraphicEqEditor::setCurveCommitAction(CommitAction action)
{
    clearHistory(); liveEditing = false; deferredDraftFollow = false;
    commitAction = std::move(action);
    if (!authoring()) { graphDragging = false; axesFrozen = false; }
    selectInitialPoint();
    updateDraftControls();
    // Switching editing mode may retain the same natural size. Its newly
    // visible controls still need the corresponding complete faceplate layout.
    if (getWidth()==1020 && getHeight()==508) resized(); else setSize(1020,508);
    repaint();
}
void GraphicEqEditor::setLiveCurveEditing(bool enabled)
{
    clearHistory();
    liveEditing = enabled && effect.liveCurveEditingAvailable() && !commitAction;
    gain.setTooltip(u(liveEditing ? "随拖动生成并平滑试听新曲线；双击回到0dB。无法通过当前长度的音质检查时，保留原声音。"
                                : "连续调节选中频点的增益，双击回到0dB；只改草稿。"));
    preamp.setTooltip(u(liveEditing ? "实时曲线前级，-24至0dB；双击回到0dB。后台生成后平滑生效。"
                                  : "草稿曲线整体前级，-24至0dB；双击回到0dB。"));
    gain.setTooltip(gain.getTooltip() + u(" 按住 Shift 拖动可锁定频率。选中频点后，左右键换点，上下键调节 0.5 dB，按住 Shift 可细调 0.1 dB。") + gain.getDescription());preamp.setTooltip(preamp.getTooltip()+preamp.getDescription());
    displayedAudible = effect.audibleCurveGeneration(); liveDirty = false;
    ownsLiveDraft = false; localDraftGeneration = 0;
    deferredDraftFollow = false;
    selectInitialPoint();
    updateDraftControls();
    if (getWidth()==1020 && getHeight()==508) resized(); else setSize(1020,508);
    repaint();
}
bool GraphicEqEditor::discardUnappliedDraft()
{
    if (!commitAction || commitPending) return false;
    auto before = draftState();
    graphDragging = false; pendingGraphInsert.reset(); axesFrozen = false; gestureStart.reset();
    draft = savedCurve; stagedPhase = savedPhase;
    selectedPoint = draft.points.empty() ? -1 : juce::jlimit(0, int(draft.points.size()) - 1, selectedPoint);
    draftEdited(std::move(before));
    return !hasUnappliedDraft();
}
void GraphicEqEditor::submitLiveDraft()
{
    if (!liveEditing || !liveDirty) return;
    liveDirty = false;
    ownsLiveDraft = true; localDraftGeneration = 0;
    std::string error;
    if (!effect.requestLiveCurve(draft, error)) commitError = juce::String(error);
    else localDraftGeneration = effect.requestedCurveGeneration();
}
void GraphicEqEditor::finishCurveCommit(const juce::String& error)
{
    commitPending = false; commitError = error; headroomNotice.clear();
    updateDraftControls(); repaint();
}
bool GraphicEqEditor::restoreCurvePointSelection(int index)
{
    if (!canEdit() || axesFrozen || graphDragging || index < -1 || index >= int(draft.points.size())) return false;
    selectedPoint = index;
    updateDraftControls(); repaint();
    return true;
}
juce::String GraphicEqEditor::curveTargetText() const
{
    const auto& curve = authoring() ? draft : savedCurve;
    const auto phaseMode = authoring() ? stagedPhase : savedPhase;
    std::string formatted, error;
    if (!GraphicEqText::format(curve, formatted, error)) return {};
    const auto metadata = [](std::string_view value) { return juce::String::fromUTF8(value.data(), int(value.size())); };
    auto text = metadata(GraphicEqText::exportHeading)
        + "\n# State: " + (liveEditing ? "requested target (may be pending or refused)" : authoring() && draftChanged() ? "unapplied draft" : "applied curve")
        + "\n" + metadata(GraphicEqText::exportPhasePrefix) + GraphicEqDesign::phaseKey(phaseMode)
        + metadata(GraphicEqText::exportPhaseSuffix) + "\n"
          "# MIX and TRIM excluded; target curve is not the rendered mixed response.\n"
        + juce::String::fromUTF8(formatted.data(), int(formatted.size()));
    return text.getNumBytesAsUTF8() <= GraphicEqText::maxTextBytes ? text : juce::String();
}
std::function<void(const juce::File&)> GraphicEqEditor::curveExportSelection()
{
    if (exportPending || commitPending || axesFrozen || graphDragging) return {};
    headroomNotice.clear();
    const auto text = curveTargetText();
    if (text.isEmpty()) { exportNotice = u("目标曲线无法导出；原文件与声音保持。"); repaint(); return {}; }
    const auto request = ++curveExportRequest; exportPending = true; exportNotice.clear(); updateDraftControls();
    juce::Component::SafePointer<GraphicEqEditor> safe(this);
    return [safe, request, text](const juce::File& file)
    {
        if (!safe || !safe->exportPending || safe->curveExportRequest != request) return;
        safe->exportPending = false; safe->headroomNotice.clear();
        const auto error = file == juce::File() ? juce::String() : writeNewCurveText(file, text);
        safe->exportNotice = file == juce::File() ? u("已取消导出；声音保持。") : error.isNotEmpty() ? error : u("目标曲线已导出；声音保持。");
        safe->exportCurve.setTooltip(safe->exportNotice); safe->updateDraftControls(); safe->repaint();
        // The browser owns the callback frame; destroy it after returning.
        juce::MessageManager::callAsync([safe, request]
        { if (safe && safe->curveExportRequest == request) safe->curveExportChooser.reset(); });
    };
}
void GraphicEqEditor::chooseCurveExport(bool show)
{
    if (curveExportChooser) return;
    auto complete = curveExportSelection(); if (!complete) return;
    const auto initial = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("AURA-curve.txt");
    curveExportChooser = std::make_unique<NonModalExportPicker>(*this, initial,
        NonModalExportPicker::Description{u("导出目标曲线 · 新文本文件"), "txt", "GraphicEQ text",
            u("目标曲线快照，不含 MIX / TRIM 或相位实现。\n继续调音不改变此快照；请选择新文件名。")},
        std::move(complete), show);
}
GraphicEqEditor::PanelLayout GraphicEqEditor::panelLayout() const
{
    // Keep the numeric boxes, action row and point selection stationary when
    // opening the extra controls. The plot itself owns the released width.
    const int controls = getHeight() - 146 + juce::jlimit(0, 28, 388 - getHeight());
    const int actionWidth = juce::jlimit(273, 484, getWidth() - 488);
    const auto actions = juce::Rectangle<int>{getWidth() - 24 - actionWidth, controls, actionWidth, 80};
    const int side = isDetailView() ? 318 : 0;
    const int top = isDetailView() ? 66 : 46;
    const auto graph = juce::Rectangle<int>{24, top, getWidth() - 48 - side, controls - top - 12};
    return {graph, {actions.getX(), controls + 80, actionWidth, 32}, {24, 40, getWidth() - 48, 22}, actions,
        graph.toFloat().withTrimmedLeft(40.f).withTrimmedRight(33.f).withTrimmedTop(30.f).withTrimmedBottom(32.f), controls};
}
juce::Rectangle<int> GraphicEqEditor::dragReadoutBounds(const GraphicEqPoint& point) const
{
    const auto handle = pointPosition(point).roundToInt();
    const auto area = plotBounds().getSmallestIntegerContainer().reduced(2);
    constexpr int width = 150, height = 22, gap = 12;
    const int left = handle.x + gap + width <= area.getRight() ? handle.x + gap : handle.x - width - gap;
    const int top = handle.y - height - gap >= area.getY() ? handle.y - height - gap : handle.y + gap;
    return juce::Rectangle<int>(left, top, width, height).constrainedWithin(area);
}
GraphicEqEditor::PointMove GraphicEqEditor::capturePointMove() const
{
    return {draft.points[size_t(selectedPoint)], draftChanged(), liveEditing && effect.liveCurveEditPending(),
        commitError.isNotEmpty() || headroomNotice.isNotEmpty()};
}
std::array<juce::Rectangle<int>, 5> GraphicEqEditor::dragPaintBounds(const PointMove& previous) const
{
    // A point cannot cross either neighbour. With axes frozen, its two
    // straight segments and both readout positions bound the moving ink.
    const auto layout = panelLayout();
    const auto index = size_t(selectedPoint);
    const auto& current = draft.points[index];
    const auto a = pointPosition(previous.point), b = pointPosition(current);
    const auto left = index > 0 ? pointPosition(draft.points[index - 1]) : a.withX(layout.plot.getX());
    const auto right = index + 1 < draft.points.size() ? pointPosition(draft.points[index + 1]) : b.withX(layout.plot.getRight());
    // The coloured envelope follows the target all the way to 0 dB,
    // including when both neighbours are on the same side of zero.
    const auto zero = pointPosition({1000., -draft.preampDb}).y;
    const auto top = std::min({left.y, right.y, a.y, b.y, zero});
    const auto bottom = std::max({left.y, right.y, a.y, b.y, zero});
    const auto moving = juce::Rectangle<float>::leftTopRightBottom(left.x, top, right.x, bottom)
        .expanded(12.f).getSmallestIntegerContainer().getIntersection(layout.graph);
    const bool pendingChanged = liveEditing && previous.livePending != effect.liveCurveEditPending();
    const bool statusChanged = pendingChanged || previous.notice || commitError.isNotEmpty()
        || (!liveEditing && previous.changed != draftChanged());
    // The label follows a grabbed point but stays in the top-right
    // legend when turning a dial. Erase the old position in both cases.
    const bool followsHandle = graphDragging && layout.canFloatReading();
    const auto legend = layout.legend();
    const auto fixed = layout.hasPointReading() ? legend.withTrimmedLeft(legend.getWidth() - PanelLayout::readingWidth).expanded(3)
                                               : juce::Rectangle<int>{};
    return {moving, followsHandle ? dragReadoutBounds(previous.point).expanded(2) : fixed,
        followsHandle ? dragReadoutBounds(current).expanded(2) : juce::Rectangle<int>{},
        pendingChanged ? layout.graph.withHeight(26).expanded(2) : juce::Rectangle<int>{},
        statusChanged ? layout.status.expanded(2) : juce::Rectangle<int>{}};
}
juce::Rectangle<float> GraphicEqEditor::plotBounds() const
{ return authoring() ? panelLayout().plot : juce::Rectangle<float>{76, 177, float(getWidth() - 445), 199}; }

GraphicEqEditor::MixedResponse& GraphicEqEditor::responseForMix() const
{
    const auto mixPercent = effect.wetMixPercent(), trimDb = effect.outputTrimDb();
    if (mixedResponse && mixedResponse->mix == mixPercent && mixedResponse->trim == trimDb)
        return *mixedResponse;

    auto& result = mixedResponse.emplace();
    result.mix = mixPercent;
    result.trim = trimDb;
    for (std::size_t i = 0; i < result.levels.size(); ++i)
    {
        const auto db = result.levels[i] = response.db(i, mixPercent, trimDb);
        if (!std::isfinite(db)) continue;
        result.minimum = std::min(result.minimum, std::max(-60., db));
        result.maximum = std::max(result.maximum, db);
    }
    return result;
}

const juce::Path& GraphicEqEditor::appliedResponsePath(juce::Rectangle<float> plot, double minimum, double maximum) const
{
    auto& result = responseForMix();
    const auto scale = std::pair{minimum, maximum};
    if (result.plot == plot && result.scale == scale) return result.path;

    result.plot = plot;
    result.scale = scale;
    result.path.clear();
    bool previousValid = false;
    for (std::size_t i = 0; i < result.levels.size(); ++i)
    {
        const auto db = result.levels[i];
        if (!std::isfinite(db)) { previousValid = false; continue; }
        const auto hz = GraphicEqResponsePreview::frequency(i);
        const auto x = plot.getX() + float(std::log(hz / 20) / std::log(1000.0)) * plot.getWidth();
        const auto y = plot.getBottom() - float((std::max(minimum, db) - minimum) / (maximum - minimum)) * plot.getHeight();
        if (previousValid) result.path.lineTo(x, y);
        else result.path.startNewSubPath(x, y);
        previousValid = true;
    }
    return result.path;
}

std::pair<double, double> GraphicEqEditor::plotRange() const
{
    if (axesFrozen) return {frozenMinimum, frozenMaximum};
    const auto& curve = authoring() ? draft : savedCurve;
    double minimum = 0, maximum = 0;
    for (const auto& point : curve.points)
    { minimum = std::min(minimum, point.gainDb + curve.preampDb); maximum = std::max(maximum, point.gainDb + curve.preampDb); }
    if (response.isAvailable())
    {
        const auto& applied = responseForMix();
        minimum = std::min(minimum, applied.minimum);
        maximum = std::max(maximum, applied.maximum);
    }
    const double extent = authoring() ? 12.0 : 6.0;
    return {std::floor(std::min(-extent, minimum) / 6) * 6, std::ceil(std::max(extent, maximum) / 6) * 6};
}
juce::Point<float> GraphicEqEditor::pointPosition(const GraphicEqPoint& point) const
{
    const auto plot = plotBounds(); const auto [minimum, maximum] = plotRange();
    return {plot.getX() + float(std::log(point.frequencyHz / 20) / std::log(1000.0)) * plot.getWidth(),
        juce::jlimit(plot.getY(), plot.getBottom(), plot.getBottom()
            - float((point.gainDb + draft.preampDb - minimum) / (maximum - minimum)) * plot.getHeight())};
}
int GraphicEqEditor::nearestPoint(juce::Point<float> position, float maximumDistance) const
{
    const auto plot = plotBounds();
    if (!plot.expanded(maximumDistance).contains(position)) return -1;
    int nearest = -1;
    const auto [minimum, maximum] = plotRange();
    for (size_t i = 0; i < draft.points.size(); ++i)
    {
        const auto& point = draft.points[i];
        const juce::Point<float> screenPoint{
            plot.getX() + float(std::log(point.frequencyHz / 20) / std::log(1000.0)) * plot.getWidth(),
            juce::jlimit(plot.getY(), plot.getBottom(), plot.getBottom()
                - float((point.gainDb + draft.preampDb - minimum) / (maximum - minimum)) * plot.getHeight())};
        const float distance = position.getDistanceFrom(screenPoint);
        if (distance < maximumDistance) { maximumDistance = distance; nearest = int(i); }
    }
    return nearest;
}
void GraphicEqEditor::selectInitialPoint()
{
    if (selectedPoint >= 0 || draft.points.empty()) return;
    selectedPoint = 0;
    const auto& points = draft.points;
    const auto middle = std::find_if(points.begin(), points.end(), [](const auto& p) { return p.frequencyHz == 1000.; });
    if (middle != points.end() && std::all_of(points.begin(), points.end(), [&](const auto& p) { return p.gainDb == middle->gainDb; }))
        selectedPoint = int(middle - points.begin());
}
void GraphicEqEditor::beginDraftGesture()
{
    if (!canEdit() || axesFrozen) return;
    gestureStart = draftState();
    const auto range = plotRange(); frozenMinimum = range.first; frozenMaximum = range.second; axesFrozen = true;
    updateDraftControls();
}
void GraphicEqEditor::endDraftGesture()
{
    if (gestureStart) pushUndo(std::move(*gestureStart));
    gestureStart.reset(); axesFrozen = false; updateDraftControls(); repaint();
}
void GraphicEqEditor::clearHistory()
{
    undoStates.clear(); redoStates.clear(); gestureStart.reset(); headroomNotice.clear();
    graphDragging = false; pendingGraphInsert.reset(); axesFrozen = false;
}
void GraphicEqEditor::pushUndo(DraftState before)
{
    if (before.curve == draft && before.phase == stagedPhase) return;
    if (undoStates.size() == 64) undoStates.erase(undoStates.begin());
    undoStates.push_back(std::move(before)); redoStates.clear();
}
void GraphicEqEditor::draftEdited(std::optional<DraftState> before, std::optional<PointMove> previousHandle)
{
    if (!before || before->curve != draft || before->phase != stagedPhase)
    {
        if (gestureStart) redoStates.clear(); else if (before) pushUndo(std::move(*before));
        liveDirty = true; commitError.clear(); headroomNotice.clear(); submitLiveDraft();
    }
    updateDraftControls();
    if (axesFrozen && previousHandle && selectedPoint >= 0 && size_t(selectedPoint) < draft.points.size())
    {
        for (const auto& damage : dragPaintBounds(*previousHandle))
            if (!damage.isEmpty()) repaint(damage);
    }
    else if (axesFrozen && gestureStart && !before && !previousHandle)
    {
        // A held preamp dial shifts every segment. The other controls
        // repaint themselves, including a change of Apply availability.
        const auto layout = panelLayout();
        repaint(layout.graph.expanded(2));
        repaint(layout.status.expanded(2));
    }
    else repaint();
}
void GraphicEqEditor::reserveHeadroom()
{
    if (!canEdit() || axesFrozen || graphDragging) return;
    std::string error;
    if (!GraphicEqDesign::validate(draft, error)) return;
    // Log-Hz / dB interpolation is bounded by the node gains, including
    // the constant endpoint extensions. This is a TARGET magnitude bound,
    // not an L1 impulse bound, true-peak limit or MIX/TRIM guarantee.
    const double peak = std::max_element(draft.points.begin(), draft.points.end(),
        [](const auto& left, const auto& right) { return left.gainDb < right.gainDb; })->gainDb;
    auto before = draftState();
    draft.preampDb = juce::jmax(-24.0, juce::jmin(draft.preampDb, -1.0 - peak));
    draftEdited(std::move(before));
    exportNotice.clear();
    const double targetPeak = peak + draft.preampDb;
    headroomNotice = targetPeak > -1.0 + 1.0e-9
        ? u("前级已到-24dB；未留足1dB。目标峰值 ") + juce::String(targetPeak, 2) + " dB"
        : u("目标峰值 ") + juce::String(targetPeak, 2) + u(" dB · 不含MIX / TRIM，非瞬态限幅");
    repaint();
}
bool GraphicEqEditor::canReserveTransientHeadroom() const
{
    return trimAttachment && effect.isPrepared() && snapshotLifetime == effect.preparedLifetimeId()
        && response.isAvailable() && std::isfinite(response.transientTrimDb())
        && !effect.liveCurveEditPending() && !responseNeedsRefresh
        && displayedAudible == effect.audibleCurveGeneration()
        && !commitPending && !exportPending && !axesFrozen && !graphDragging
        && (!authoring() || !draftChanged());
}
void GraphicEqEditor::reserveTransientHeadroom()
{
    // Recheck on dispatch too: a curve request may arrive after the last timer.
    if (!canReserveTransientHeadroom()) return;
    const auto required = std::floor(response.transientTrimDb() * 100.0) / 100.0;
    if (required < -24.0)
        headroomNotice = u("需要TRIM ") + juce::String(required, 2) + u(" dB，超出-24dB范围；未更改。");
    else
    {
        const auto previous = double(effect.outputTrimDb());
        const auto target = std::min(previous, required);
        // The ordinary attachment supplies gestures, notifications and the
        // processor's existing stereo-linked gain ramp. No separate DSP path.
        trim.setValue(target, juce::sendNotificationSync);
        displayedTrim = effect.outputTrimDb(); displayedMix = effect.wetMixPercent();
        const auto applied = effect.outputTrimDb();
        headroomNotice = std::isfinite(applied) && applied <= required + 1e-5 && applied <= previous + 1e-5
            ? u("TRIM ") + juce::String(applied, 2) + u(" dB · 固定衰减已设，20ms平滑后适用；改曲线需重算")
            : u("未能确认瞬态余量；请检查TRIM。当前 ") + juce::String(applied, 2) + " dB";
    }
    exportNotice.clear(); repaint();
}
void GraphicEqEditor::stepHistory(bool redo)
{
    if (!canEdit() || axesFrozen || graphDragging) return;
    highlightPoint(-1);
    auto& from = redo ? redoStates : undoStates;
    auto& to = redo ? undoStates : redoStates;
    if (from.empty()) return;
    auto target = std::move(from.back()); from.pop_back();
    if (to.size() == 64) to.erase(to.begin());
    to.push_back(draftState());
    draft = std::move(target.curve); stagedPhase = target.phase;
    selectedPoint = draft.points.empty() ? -1 : juce::jlimit(0, int(draft.points.size()) - 1, target.selected);
    liveDirty = true; commitError.clear(); headroomNotice.clear(); submitLiveDraft(); updateDraftControls(); repaint();
}
bool GraphicEqEditor::keyPressed(const juce::KeyPress& key)
{
    const int modifiers = key.getModifiers().getRawFlags();
    const auto code = key.getKeyCode();
    // The plot owns these keys only when it has focus itself. Never
    // steal Delete from a number box, or let it remove the rack slot.
    if (authoring() && !sourceShown && hasKeyboardFocus(false))
    {
        const bool erase = modifiers == 0 && code == juce::KeyPress::deleteKey;
        const bool choose = modifiers == 0 && (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey);
        const bool nudge = (modifiers == 0 || modifiers == juce::ModifierKeys::shiftModifier)
            && (code == juce::KeyPress::upKey || code == juce::KeyPress::downKey);
        if (erase || choose || nudge)
        {
            if (!canEdit() || axesFrozen || graphDragging || draft.points.empty()) return true;
            highlightPoint(-1);
            if (choose)
            {
                const int last = int(draft.points.size()) - 1;
                const int step = code == juce::KeyPress::leftKey ? -1 : 1;
                selectedPoint = selectedPoint < 0 ? (step < 0 ? last : 0)
                                                  : juce::jlimit(0, last, selectedPoint + step);
                updateDraftControls();
                repaint();
            }
            else if (erase)
            {
                if (deletePoint.isEnabled()) deletePoint.onClick();
            }
            else if (selectedPoint >= 0 && size_t(selectedPoint) < draft.points.size())
            {
                const auto point = draft.points[size_t(selectedPoint)];
                const double step = modifiers == 0 ? .5 : .1;
                setSelectedPoint(point.frequencyHz, point.gainDb + (code == juce::KeyPress::upKey ? step : -step));
            }
            return true;
        }
    }
    const bool redo = modifiers == (juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier);
    if ((key.getKeyCode() != 'Z' && key.getKeyCode() != 'z')
        || (!redo && modifiers != juce::ModifierKeys::commandModifier)) return false;
    // Child numeric/text fields keep their own editing history.
    for (auto* focus = juce::Component::getCurrentlyFocusedComponent(); focus && focus != this; focus = focus->getParentComponent())
        if (dynamic_cast<juce::TextEditor*>(focus)) return false;
    // Consume an empty curve undo too: it must not fall through to rack undo.
    stepHistory(redo); return true;
}
void GraphicEqEditor::setSelectedPoint(double hz, double db)
{
    if (!canEdit() || selectedPoint < 0 || size_t(selectedPoint) >= draft.points.size()
        || !std::isfinite(hz) || !std::isfinite(db)) return;
    const auto index = size_t(selectedPoint);
    const double low = index == 0 ? 20.0 : std::nextafter(draft.points[index - 1].frequencyHz, 20001.0);
    const double high = index + 1 == draft.points.size() ? 20000.0
        : std::nextafter(draft.points[index + 1].frequencyHz, 0.0);
    if (low > high) { updateDraftControls(); return; }
    const GraphicEqPoint next{juce::jlimit(low, high, hz), juce::jlimit(-100.0, 24.0, db)};
    if (next == draft.points[index]) { updateDraftControls(); return; }
    // The press already captured the undo state. Moving the same point does
    // not need another copy of the curve until a new gesture starts.
    auto before = gestureStart ? std::nullopt : std::optional{draftState()};
    const auto previous = capturePointMove();
    draft.points[index] = next;
    draftEdited(std::move(before), previous);
}
void GraphicEqEditor::insertPoint(double hz, double db)
{
    if (!canEdit() || draft.points.size() >= GraphicEqDesign::maxPoints || !std::isfinite(hz) || !std::isfinite(db)) return;
    hz = juce::jlimit(20.0, 20000.0, hz);
    const auto next = std::lower_bound(draft.points.begin(), draft.points.end(), hz,
        [](const GraphicEqPoint& point, double frequencyHz) { return point.frequencyHz < frequencyHz; });
    if (next != draft.points.end() && next->frequencyHz == hz)
    { selectedPoint = int(next - draft.points.begin()); updateDraftControls(); repaint(); return; }
    auto before = draftState();
    selectedPoint = int(next - draft.points.begin());
    draft.points.insert(next, {hz, juce::jlimit(-100.0, 24.0, db)});
    draftEdited(std::move(before));
}
void GraphicEqEditor::updateDraftControls()
{
    const bool visible = authoring(), enabled = canEdit();
    const bool betweenGestures = enabled && !axesFrozen && !graphDragging;
    // Set each final state once. JUCE repaints and can move keyboard focus on
    // each enablement change, even if two changes leave a control unchanged.
    for (juce::Component* component : std::array<juce::Component*, 6>{&frequency, &gain, &preamp,
        &addPoint, &deletePoint, &headroom})
        component->setVisible(visible);
    // Keep fixed key positions. The main face exposes history and
    // commit actions only when they can refer to a real edit.
    undoCurve.setVisible(visible && (isDetailView() || !undoStates.empty()));
    redoCurve.setVisible(visible && (isDetailView() || !redoStates.empty()));
    phase.setVisible(isDetailView());
    mix.setVisible(!visible || detailShown);
    trim.setVisible(!visible || detailShown);
    detailView.setVisible(visible && !sourceShown);
    detailView.setEnabled(betweenGestures);
    detailView.setButtonText(u(detailShown ? "返回常用" : "精细调节"));
    detailView.setToggleState(detailShown, juce::dontSendNotification);
    const bool hasPoint = selectedPoint >= 0 && size_t(selectedPoint) < draft.points.size();
    frequency.setEnabled(enabled && hasPoint); gain.setEnabled(enabled && hasPoint); preamp.setEnabled(enabled);
    syncingControls = true;
    if (hasPoint)
    {
        frequency.setValue(draft.points[size_t(selectedPoint)].frequencyHz, juce::dontSendNotification);
        gain.setValue(draft.points[size_t(selectedPoint)].gainDb, juce::dontSendNotification);
    }
    preamp.setValue(draft.preampDb, juce::dontSendNotification); syncingControls = false;
    frequency.updateText(); gain.updateText(); preamp.updateText();
    addPoint.setEnabled(enabled && draft.points.size() < GraphicEqDesign::maxPoints);
    deletePoint.setEnabled(enabled && hasPoint && draft.points.size() > 1);
    std::string error;
    const bool valid = betweenGestures && GraphicEqDesign::validate(draft, error);
    const bool changed = draftChanged();
    applyCurve.setEnabled(valid && changed);
    resetCurve.setEnabled(enabled && changed);
    headroom.setEnabled(valid);
    phase.setSelectedId(int(stagedPhase) + 1, juce::dontSendNotification);
    phase.setEnabled(enabled && !liveEditing);
    undoCurve.setEnabled(enabled && !axesFrozen && !graphDragging && !undoStates.empty());
    redoCurve.setEnabled(enabled && !axesFrozen && !graphDragging && !redoStates.empty());
    const auto delay = GraphicEqDesign::isLinearPhase(stagedPhase)
        ? linearPhaseMinimumDelay(previewRate ? previewRate : preparedRate, stagedPhase) : juce::String();
    phase.setTooltip(liveEditing ? u("相位和延迟在开机期间固定；停止后可切换。")
        : u("切换后点「应用曲线」。线性相位可能产生前振铃，精细曲线需要更长延迟。")
            + (delay.isNotEmpty() ? "\n" + delay : juce::String()));
    const bool showCommit = visible && (isDetailView() || changed || commitPending);
    resetCurve.setVisible(showCommit);
    applyCurve.setVisible(showCommit && !liveEditing);
    applyCurve.setTooltip(commitError.isNotEmpty() ? commitError : applyCurve.getDescription());
    mix.setEnabled(!commitPending); trim.setEnabled(!commitPending); showSource.setEnabled(!commitPending);
    exportCurve.setEnabled(!commitPending && !exportPending && !axesFrozen && !graphDragging);
    transientHeadroom.setEnabled(canReserveTransientHeadroom());
    exportCurve.setVisible(false); transientHeadroom.setVisible(false);
    showSource.setVisible(sourceShown);
    curveTools.setEnabled(!commitPending && !axesFrozen && !graphDragging);
}
void GraphicEqEditor::showCurveTools()
{
    if (!curveTools.isEnabled()) return;
    juce::PopupMenu menu;
    menu.addItem(1, u("导出目标曲线…"), exportCurve.isEnabled());
    menu.addItem(2, u(sourceShown ? "返回曲线" : "查看已应用曲线文本"), showSource.isEnabled());
    menu.addSeparator();
    menu.addItem(3, u("预留瞬态余量（降低输出电平）"), transientHeadroom.isEnabled());
    juce::Component::SafePointer<GraphicEqEditor> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&curveTools).withParentComponent(this), [safe](int choice)
    {
        if (!safe || !safe->curveTools.isEnabled()) return;
        if (choice == 1 && safe->exportCurve.isEnabled()) safe->chooseCurveExport();
        else if (choice == 2 && safe->showSource.isEnabled()) safe->showSource.onClick();
        else if (choice == 3 && safe->transientHeadroom.isEnabled()) safe->reserveTransientHeadroom();
    });
}
void GraphicEqEditor::highlightPoint(int index)
{
    if (hoveredPoint == index) return;
    const auto invalidate = [&](int i)
    {
        if (i < 0 || size_t(i) >= draft.points.size()) return;
        const auto p = pointPosition(draft.points[size_t(i)]).roundToInt();
        repaint(juce::Rectangle<int>(29, 29).withCentre(p));
    };
    invalidate(hoveredPoint);
    hoveredPoint = index;
    invalidate(hoveredPoint);
}
void GraphicEqEditor::mouseMove(const juce::MouseEvent& event)
{
    const bool available = canEdit() && !sourceShown && !axesFrozen;
    const int hit = available ? nearestPoint(event.position, pointHitRadius) : -1;
    highlightPoint(hit);
    const bool insert = available && draft.points.size() < GraphicEqDesign::maxPoints && plotBounds().contains(event.position);
    setMouseCursor(hit >= 0 ? juce::MouseCursor::DraggingHandCursor
                   : insert ? juce::MouseCursor::CrosshairCursor : juce::MouseCursor::NormalCursor);
}
void GraphicEqEditor::mouseExit(const juce::MouseEvent&)
{
    highlightPoint(-1);
    setMouseCursor(juce::MouseCursor::NormalCursor);
}
void GraphicEqEditor::mouseDown(const juce::MouseEvent& event)
{
    highlightPoint(-1);
    if (!canEdit() || sourceShown || !event.mods.isLeftButtonDown()) return;
    const int hit = nearestPoint(event.position, pointHitRadius);
    if (hit < 0 && !plotBounds().contains(event.position)) return;
    grabKeyboardFocus();
    selectedPoint = hit;
    pendingGraphInsert = selectedPoint < 0 ? std::optional{event.position} : std::nullopt;
    graphGrabOffset = selectedPoint < 0 ? juce::Point<float>()
        : pointPosition(draft.points[size_t(selectedPoint)]) - event.position;
    graphDragging = true;
    beginDraftGesture();
    updateDraftControls(); repaint();
}
void GraphicEqEditor::mouseDrag(const juce::MouseEvent& event)
{
    if (!canEdit() || !graphDragging) return;
    const auto plot = plotBounds(); const auto [minimum, maximum] = plotRange();
    const auto point = event.position + graphGrabOffset;
    double hz = 20 * std::pow(1000.0, juce::jlimit(0.0, 1.0, double((point.x - plot.getX()) / plot.getWidth())));
    double db = maximum - juce::jlimit(0.0, 1.0, double((point.y - plot.getY()) / plot.getHeight()))
        * (maximum - minimum) - draft.preampDb;
    if (pendingGraphInsert)
    {
        if (event.position.getDistanceFrom(*pendingGraphInsert) <= 4.f) return;
        const auto count = draft.points.size();
        insertPoint(hz, db); pendingGraphInsert.reset();
        // An exact-Hz collision merely selects an existing point. Never turn
        // a failed insertion (including capacity) into a distant point drag.
        if (draft.points.size() == count) { graphDragging = false; endDraftGesture(); }
        return; // One live target for the first create event, not create+move.
    }
    if (gestureStart && gestureStart->selected >= 0)
    {
        const auto& original = gestureStart->curve.points[size_t(gestureStart->selected)];
        if (event.position.x == event.mouseDownPosition.x) hz = original.frequencyHz;
        if (event.position.y == event.mouseDownPosition.y) db = original.gainDb;
    }
    if (event.mods.isShiftDown() && selectedPoint >= 0)
        hz = draft.points[size_t(selectedPoint)].frequencyHz;
    setSelectedPoint(hz, db);
}
void GraphicEqEditor::mouseUp(const juce::MouseEvent&)
{ pendingGraphInsert.reset(); if (graphDragging) { graphDragging = false; endDraftGesture(); } }
void GraphicEqEditor::mouseDoubleClick(const juce::MouseEvent& event)
{
    if (!event.mods.isLeftButtonDown() || !canEdit() || sourceShown) return;
    const auto plot = plotBounds();
    const int hit = nearestPoint(event.position, pointHitRadius);
    if (hit < 0 && !plot.contains(event.position)) return;
    graphDragging = false; pendingGraphInsert.reset(); endDraftGesture();
    if (hit >= 0)
    { selectedPoint = hit; setSelectedPoint(draft.points[size_t(hit)].frequencyHz, 0); return; }
    const auto [minimum, maximum] = plotRange();
    const double hz = 20 * std::pow(1000.0, double((event.position.x - plot.getX()) / plot.getWidth()));
    const double db = maximum - double((event.position.y - plot.getY()) / plot.getHeight()) * (maximum - minimum) - draft.preampDb;
    insertPoint(hz, db);
}
void GraphicEqEditor::serviceResponsePreview()
{
    const auto audible = effect.audibleCurveGeneration();
    if (effect.preparedLifetimeId() != snapshotLifetime || displayedAudible != audible)
    {
        responseJob.reset();
        return;
    }
    if (responseJob && responseJob->generation != audible) responseJob.reset();
    if (!responseJob)
    {
        // Snapshot on the control owner. The job may outlive both this editor
        // and its processor, so it owns only coefficients and plain metadata.
        auto job = std::make_shared<ResponseJob>();
        job->generation = audible;
        static juce::ThreadPool pool(juce::ThreadPool::Options{}
            .withThreadName("YourRack EQ preview").withNumberOfThreads(1)
            .withDesiredThreadPriority(juce::Thread::Priority::low));
        pool.addJob([weak = std::weak_ptr<ResponseJob>(job), taps = effect.preparedImpulse(),
            rate = preparedRate, delay = effect.firGroupDelaySamples()]
        {
            if (const auto work = weak.lock())
            {
                work->preview = GraphicEqResponsePreview(taps, rate, delay);
                work->ready.store(true, std::memory_order_release);
            }
        });
        responseJob = std::move(job);
        return;
    }
    if (!responseJob->ready.load(std::memory_order_acquire)) return;
    response = responseJob->preview;
    mixedResponse.reset();
    responseJob.reset();
    responseNeedsRefresh = false;
    repaint();
}
void GraphicEqEditor::timerCallback()
{
    if (liveEditing)
    {
        effect.serviceLiveEdits();
        const bool typing = isControlTextBeingEdited(frequency) || isControlTextBeingEdited(gain)
            || isControlTextBeingEdited(preamp);
        // Keep the point identity and frozen axes under the pointer until release.
        const bool keepDraft = typing || graphDragging;
        const auto audible = effect.audibleCurveGeneration();
        const bool newAudible = displayedAudible != audible;
        if (newAudible || (deferredDraftFollow && !keepDraft))
        {
            displayedAudible = audible; savedCurve = effect.curve();
            headroomNotice.clear();
            // A predecessor's request can complete after this editor opens.
            // Follow it unless this editor owns a newer (or refused) target.
            // Curve equality cannot identify an explicit undo to an older value.
            const bool follow = !ownsLiveDraft || (localDraftGeneration && displayedAudible >= localDraftGeneration);
            deferredDraftFollow = follow && keepDraft;
            if (follow && !keepDraft)
            {
                const bool external = !ownsLiveDraft && draft != savedCurve;
                // A predecessor may finish between slider mouse-down and its
                // first value change. The physical knob remains held: rebase
                // that gesture instead of recording every subsequent tick.
                const bool heldDial = external && gestureStart.has_value() && !graphDragging;
                if (external) clearHistory();
                draft = savedCurve;
                selectedPoint = draft.points.empty() ? -1 : juce::jlimit(0, int(draft.points.size()) - 1, selectedPoint);
                if (heldDial) beginDraftGesture();
                ownsLiveDraft = false; localDraftGeneration = 0; commitError.clear();
            }
            gridErrorDb = effect.maximumErrorDb(); gridErrorHz = effect.worstErrorHz();
            if (newAudible)
            {
                responseNeedsRefresh = true;
                responseJob.reset();
                if (sourceShown) updateSourceDisplay();
            }
            // Slider display synchronization calls Label::setText, which
            // discards an active text editor. Its original point must stay put.
            if (!typing) updateDraftControls();
            repaint();
        }
        const auto error = juce::String(effect.liveCurveError());
        // A synchronous local refusal has no generation; an older background
        // refusal must not replace the error for the currently visible target.
        if (error.isNotEmpty() && error != commitError && !(ownsLiveDraft && !localDraftGeneration))
        { commitError = error; repaint(); }
    }
    if (!effect.liveCurveEditPending() && responseNeedsRefresh) serviceResponsePreview();
    const auto currentMix = effect.wetMixPercent(), currentTrim = effect.outputTrimDb();
    transientHeadroom.setEnabled(canReserveTransientHeadroom());
    if (currentMix != displayedMix || currentTrim != displayedTrim)
    { displayedMix = currentMix; displayedTrim = currentTrim; headroomNotice.clear(); repaint(); }
}

void GraphicEqEditor::updateSourceDisplay()
{
    const auto generation = effect.audibleCurveGeneration();
    if (source && sourceGeneration == generation) return;

    viewport.setViewedComponent(nullptr, false);
    source = std::make_unique<SourceDisplay>(juce::String::fromUTF8(effect.sourceText().c_str()));
    sourceGeneration = generation;
    fitSourceDisplay();
    viewport.setViewedComponent(source.get(), false);
}

void GraphicEqEditor::fitSourceDisplay()
{
    if (source)
        source->setSize(juce::jmax(1, viewport.getWidth() - viewport.getScrollBarThickness()), source->getHeight());
}

void GraphicEqEditor::resized()
{
    highlightPoint(-1);
    const auto layout = panelLayout();
    viewport.setBounds(authoring() ? layout.graph.reduced(12).withTrimmedTop(20)
                                  : juce::Rectangle<int>{45, 151, getWidth() - 401, 252});
    fitSourceDisplay();
    if (authoring())
    {
        const int y = layout.controlsY, right = getWidth() - 24;
        auto keys = juce::Rectangle<int>{right - 326, 9, 326, 30};
        undoCurve.setBounds(keys.removeFromLeft(60)); keys.removeFromLeft(4);
        redoCurve.setBounds(keys.removeFromLeft(60)); keys.removeFromLeft(8);
        curveTools.setBounds(keys.removeFromLeft(94)); keys.removeFromLeft(6);
        detailView.setBounds(keys);
        showSource.setBounds(keys);
        const int pitch = juce::jmin(148, (layout.actions.getX() - 24) / 3);
        const int dialHeight = getHeight() - y - 42;
        int x = 24;
        for (auto* dial : std::array<juce::Slider*, 3>{&frequency, &gain, &preamp})
        {
            dial->setBounds(x, y + 20, 132, dialHeight);
            x += pitch;
        }
        auto top = layout.actions.withTrimmedTop(3).withHeight(32);
        const int keyWidth = (top.getWidth() - 14) / 3;
        addPoint.setBounds(top.removeFromLeft(keyWidth)); top.removeFromLeft(7);
        deletePoint.setBounds(top.removeFromLeft(keyWidth)); top.removeFromLeft(7);
        headroom.setBounds(top);
        auto bottom = layout.actions.withTrimmedTop(41).withHeight(36);
        resetCurve.setBounds(bottom.removeFromLeft(bottom.getWidth() * (liveEditing ? 100 : 40) / 100));
        applyCurve.setBounds(liveEditing ? juce::Rectangle<int>() : bottom.withTrimmedLeft(7));
        const int selectorY = juce::jmin(276, layout.graph.getBottom() - 32);
        mix.setBounds(right - 294, 89, 140, selectorY - 96);
        trim.setBounds(right - 144, 89, 140, selectorY - 96);
        phase.setBounds(right - 296, selectorY, 292, 30);
        return;
    }
    mix.setBounds(getWidth() - 330, 170, 134, 169);
    trim.setBounds(getWidth() - 177, 170, 134, 169);
    showSource.setBounds(getWidth() - 332, 363, 166, 31);
    transientHeadroom.setBounds(getWidth() - 154, 363, 118, 31);
    undoCurve.setBounds(getWidth() - 260, 26, 108, 30);
    redoCurve.setBounds(getWidth() - 144, 26, 108, 30);
    exportCurve.setBounds(getWidth() - 332, 91, 296, 31);
    curveTools.setBounds(getWidth() - 332, 91, 296, 31);
    frequency.setBounds(37, 533, 143, 127); gain.setBounds(197, 533, 143, 127); preamp.setBounds(357, 533, 143, 127);
    addPoint.setBounds(532, 532, 100, 31); deletePoint.setBounds(644, 532, 100, 31); phase.setBounds(756, 532, 220, 31);
    headroom.setBounds(756, 495, 220, 27);
    resetCurve.setBounds(532, 577, 212, 34); applyCurve.setBounds(756, 577, 220, 34);
}
void GraphicEqEditor::paint(juce::Graphics& g)
{
    const bool linear = GraphicEqDesign::isLinearPhase(savedPhase);
    const bool compact = authoring(); const auto layout = panelLayout();
    const auto graphBounds = compact ? layout.graph : juce::Rectangle<int>{32,137,getWidth()-372,280};
    const bool paintGraph = g.clipRegionIntersects(graphBounds.expanded(2));
    const auto plot = plotBounds();
    const auto [minimum, maximum] = plotRange();
    const auto x = [&](double hz) { return plot.getX() + float(std::log(hz / 20) / std::log(1000.0)) * plot.getWidth(); };
    const auto y = [&](double db) { return plot.getBottom() - float((db - minimum) / (maximum - minimum)) * plot.getHeight(); };
    face.paint(g, getLocalBounds(), {compact, isDetailView(), sourceShown, minimum, maximum}, [&](juce::Graphics& ink)
    {
        hifi::chassis(ink, getLocalBounds());
        hifi::inset(ink, graphBounds);
        if (sourceShown) return;
        const double step = maximum - minimum > 48 ? 24 : 6;
        for (double db = minimum; db <= maximum; db += step)
        {
            hifi::screenLine(ink, plot.getX(), y(db), plot.getRight(), y(db), hifi::muted.withAlpha(db == 0 ? .5f : .18f), .7f);
            hifi::screenLabel(ink, juce::String(db, 0), {39, int(y(db)) - 8, 34, 18}, 11, hifi::muted);
        }
        for (const auto hz : {20, 100, 1000, 10000, 20000})
        {
            hifi::screenLine(ink, x(hz), plot.getY(), x(hz), plot.getBottom(), hifi::muted.withAlpha(.15f), .7f);
            hifi::screenLabel(ink, hz >= 1000 ? juce::String(hz / 1000) + "k" : juce::String(hz), {int(x(hz)) - 12, int(plot.getBottom())+3, 39, 20}, 11, hifi::muted);
        }
        if (compact && plot.getWidth() >= 480.f)
        {
            const auto mark = [&](int hz, const char* label, juce::Colour colour)
            {
                const auto zone = juce::Rectangle<int>{int(x(hz)) - 32, int(plot.getBottom()) + 3, 64, 20};
                hifi::screenText(ink, u(label), zone, 11, colour, juce::Justification::centred);
            };
            mark(46, "低音", juce::Colour(0xffecad7d));
            mark(410, "中音", juce::Colour(0xffbed4a7));
            mark(4200, "高音", juce::Colour(0xffa6d5dc));
        }
    });
    const bool livePending = liveEditing && effect.liveCurveEditPending();
    const auto rateText = preparedRate ? juce::String(preparedRate / 1000.0, 1) + (compact ? "kHz · " : " kHz · ") + juce::String(int(preparedTaps))
        + (compact ? "taps · " : " taps · ") + juce::String(effect.getLatencySamples()) + (compact ? "smp / " : " samples / ")
        + juce::String(1000.0 * effect.getLatencySamples() / preparedRate, 2) + (compact ? "ms" : " ms")
        : previewRate ? juce::String(previewRate / 1000.0, 1) + u(" kHz 预览 · 启动时生成 FIR")
        : u(compact ? "启动时计算延迟" : "尚未准备 · 启动时按实际内部采样率生成 FIR");
    const auto& visibleCurve = compact ? draft : savedCurve;
    const bool hasTitle = savedTitle.isNotEmpty() && savedTitle != "Curve EQ" && savedTitle != u("曲线 EQ");
    const auto pointCount = juce::String(int(visibleCurve.points.size())) + u(" 个频点");
    if (compact && g.clipRegionIntersects(getLocalBounds().withHeight(graphBounds.getY() + 2)))
    {
        auto info = layout.summary;
        if (isDetailView())
        {
            const auto title = u(liveEditing ? "曲线 EQ   ·   实时" : "曲线 EQ   ·   草稿")
                + (hasTitle ? "    " + savedTitle : juce::String());
            hifi::screenLabel(g, title, {24, 10, getWidth() - 388, 28}, 17, hifi::accent);
            hifi::screenLabel(g, pointCount + "    " + phaseLabel(savedPhase), info.removeFromLeft(226), 12, hifi::accent);
            if (preparedRate)
                hifi::screenLabel(g, u("已应用误差 ") + juce::String(gridErrorDb, 3) + " dB @ "
                    + juce::String(gridErrorHz, 1) + " Hz", info.removeFromLeft(248), 11,
                    gridErrorDb > .1 ? hifi::copper : hifi::muted);
            hifi::screenText(g, rateText, info, 11, hifi::muted, juce::Justification::centredRight);
        }
        else
        {
            const auto wet = effect.wetMixPercent(), out = effect.outputTrimDb();
            auto actual = phaseLabel(stagedPhase);
            if (stagedPhase != savedPhase) actual += u("（未应用）");
            else if (preparedRate) actual += u("   ·   延迟 ") + juce::String(1000.0 * effect.getLatencySamples() / preparedRate, 2) + " ms";
            if (wet != 100.f) actual += u("   ·   混合 ") + juce::String(wet, 2) + "%";
            if (out != 0.f) actual += u("   ·   输出 ") + juce::String(out, 2) + " dB";
            // Keep the curve at full height. File names and phase stay
            // visible even when undo and redo both appear.
            info = {24, 9, undoCurve.getX() - 36, 30};
            const auto heading = (sourceShown ? u("已应用曲线文本") : hasTitle ? savedTitle : pointCount)
                + u(liveEditing ? "  ·  实时" : "  ·  草稿");
            const bool more = wet != 100.f || out != 0.f || preparedRate || stagedPhase != savedPhase;
            const auto left = more ? juce::jmin(232, info.getWidth() * 2 / 5) : info.getWidth() - 136;
            hifi::screenText(g, heading, info.removeFromLeft(left).reduced(0, 1), 15.f, hifi::accent);
            info.removeFromLeft(8);
            hifi::screenText(g, actual, info, 12, wet == 0.f || out > 0.f ? hifi::copper : hifi::accent,
                juce::Justification::centredRight);
        }
    }
    else if (!compact)
    {
        hifi::screenLabel(g, u("曲线 EQ   ·   只读   ·   ") + phaseLabel(savedPhase), {36,29,630,25}, 18, hifi::accent);
        hifi::screenLabel(g, sourceShown ? u("已应用曲线文本") : hasTitle ? savedTitle : u("仍可调节混合与输出微调"),
            {36,64,getWidth()-72,24}, 14);
        hifi::screenLabel(g, pointCount + u(" · 左右共用 · 文件前级 ") + juce::String(visibleCurve.preampDb, 2) + " dB",
            {36,102,getWidth()-404,22}, 12, hifi::muted);
    }
    const auto dialTitle = [&](const juce::Slider& dial, const char* caption)
    {
        const auto area = dial.getBounds().withY(dial.getY() - 21).withHeight(20);
        if (g.clipRegionIntersects(area.expanded(2)))
            hifi::screenText(g, u(caption), area, 13, hifi::accent, juce::Justification::centred);
    };
    if (!compact || isDetailView())
    {
        dialTitle(mix, "混合");
        dialTitle(trim, "输出微调");
    }
    if (!compact && preparedRate)
    {
        hifi::screenLabel(g, u("频点误差 ") + juce::String(gridErrorDb, 3) + " dB",
            {getWidth()-332,340,296,20}, 12, gridErrorDb > .1 ? hifi::copper : hifi::muted);
        hifi::screenLabel(g, "@ " + juce::String(gridErrorHz, 1) + u(" Hz / 抽样"), {getWidth() - 332, 399, 296, 18}, 10, hifi::muted);
    }
    if (!sourceShown && paintGraph)
    {
        const bool showResponse = response.isAvailable() && (liveEditing || !responseNeedsRefresh);
        const auto targetColour = liveEditing ? hifi::copper
            : !authoring() && showResponse ? hifi::copper.withAlpha(.65f) : hifi::accent;
        const auto responseColour = liveEditing ? juce::Colour(0xffa8d6ad)
            : authoring() ? hifi::accent.withAlpha(.30f) : hifi::accent;
        const bool paintPlot = g.clipRegionIntersects(plot.getSmallestIntegerContainer().expanded(3));
        if (paintPlot)
        {
            const juce::Graphics::ScopedSaveState clipped(g);
            if (authoring()) g.reduceClipRegion(plot.toNearestInt());
            std::string error;
            if (GraphicEqDesign::validate(visibleCurve, error))
            {
                // The target interpolates dB on a logarithmic frequency axis,
                // so these segments are the curve itself, including its end caps.
                const auto& points = visibleCurve.points;
                juce::Path target;
                target.preallocateSpace(int(points.size() + 2) * 3);
                target.startNewSubPath(plot.getX(), y(points.front().gainDb + visibleCurve.preampDb));
                for (const auto& point : points)
                    if (point.frequencyHz > 20.0 && point.frequencyHz < 20000.0)
                        target.lineTo(x(point.frequencyHz), y(point.gainDb + visibleCurve.preampDb));
                target.lineTo(plot.getRight(), y(points.back().gainDb + visibleCurve.preampDb));
                if (compact && (target.getBounds().getHeight() > 0.f || target.getBounds().getY() != y(0)))
                {
                    auto envelope = target;
                    envelope.lineTo(plot.getRight(), y(0));
                    envelope.lineTo(plot.getX(), y(0));
                    envelope.closeSubPath();
                    juce::ColourGradient tint(juce::Colour(0x34ecad7d), plot.getX(), 0.f,
                                              juce::Colour(0x34a6d5dc), plot.getRight(), 0.f, false);
                    tint.addColour(.46, juce::Colour(0x2ebed4a7));
                    g.setGradientFill(tint);
                    g.fillPath(envelope);
                }
                hifi::screenPath(g, target, targetColour, 1.2f);
            }
        }
        if (showResponse && paintPlot)
        {
            const juce::Graphics::ScopedSaveState clipped(g); g.reduceClipRegion(plot.toNearestInt());
            hifi::screenPath(g, appliedResponsePath(plot, minimum, maximum), responseColour, 1.6f);
        }
        if (compact && g.clipRegionIntersects(plot.getSmallestIntegerContainer().expanded(13)))
        {
            // Draw passive handles as a pair of filled paths. Even a dense
            // import keeps every anchor, without stacking alpha on neighbours
            // or covering the handle the listener is actually moving.
            const float radius = draft.points.size() <= 32 ? 3.75f : 2.5f;
            juce::Path glow, dots;
            const auto visible = g.getClipBounds().toFloat().expanded(radius + 3.f);
            for (size_t i = 0; i < draft.points.size(); ++i)
            {
                const auto& node = draft.points[i];
                const float px = x(node.frequencyHz);
                if (px > visible.getRight()) break;
                if (int(i) == selectedPoint || px < visible.getX()) continue;
                const float py = juce::jlimit(plot.getY(), plot.getBottom(), y(node.gainDb + draft.preampDb));
                if (!visible.contains(px, py)) continue;
                glow.addEllipse(px - radius - 2, py - radius - 2, radius * 2 + 4, radius * 2 + 4);
                dots.addEllipse(px - radius, py - radius, radius * 2, radius * 2);
            }
            g.setColour(targetColour.withAlpha(.06f)); g.fillPath(glow);
            g.setColour(targetColour.withAlpha(.65f)); g.fillPath(dots);
            if (hoveredPoint >= 0 && size_t(hoveredPoint) < draft.points.size() && canEdit() && !graphDragging)
            {
                const auto hover = pointPosition(draft.points[size_t(hoveredPoint)]);
                g.setColour(hifi::copper.withAlpha(.22f));
                g.fillEllipse(hover.x - 11, hover.y - 11, 22, 22);
                g.setColour(hifi::copper.brighter(.45f));
                g.drawEllipse(hover.x - 10, hover.y - 10, 20, 20, 1.25f);
            }
            if (selectedPoint >= 0 && size_t(selectedPoint) < draft.points.size())
            {
                const auto point = pointPosition(draft.points[size_t(selectedPoint)]);
                g.setColour(targetColour.withAlpha(.14f));
                g.fillEllipse(point.x - 7.f, point.y - 7.f, 14.f, 14.f);
                g.setColour(targetColour);
                g.fillEllipse(point.x - 5.f, point.y - 5.f, 10.f, 10.f);
                g.setColour(targetColour.withAlpha(.6f));
                g.drawEllipse(point.x - 8.f, point.y - 8.f, 16.f, 16.f, 1.f);
            }
        }
        const auto legend = responseNeedsRefresh ? u("目标曲线 · 正在加载频响预览") : authoring()
            ? u(response.isAvailable() ? "目标曲线   ·   淡线为已应用频响" : "目标曲线   dB")
            : u(response.isAvailable() ? "铜线 文件目标 · 亮线 MIX + TRIM 稳态预览 / dB" : "100% 文件目标 / dB · 准备后显示混合频响");
        // Leave the top tick and its glow in the scale gutter, even when
        // the editor is fitted to the smallest rack.
        auto legendBounds = compact ? layout.legend()
                                    : juce::Rectangle<int>{46,147,getWidth()-400,21};
        if (authoring() && selectedPoint >= 0 && size_t(selectedPoint) < draft.points.size())
        {
            const auto& point = draft.points[size_t(selectedPoint)];
            const auto reading = juce::String(point.frequencyHz, 1) + " Hz   "
                + (point.gainDb > 0 ? "+" : "") + juce::String(point.gainDb, 2) + " dB";
            if (graphDragging && layout.canFloatReading())
            {
                const auto box = dragReadoutBounds(point);
                g.setColour(juce::Colour(0xff191b1a));
                g.fillRoundedRectangle(box.toFloat(), 3.0f);
                hifi::screenText(g, reading, box.reduced(4, 0), 11, hifi::accent, juce::Justification::centred);
            }
            else if (layout.hasPointReading())
            {
                const auto pointBounds = legendBounds.removeFromRight(PanelLayout::readingWidth);
                legendBounds.removeFromRight(8);
                hifi::screenText(g, reading, pointBounds, 11, hifi::accent, juce::Justification::centredRight);
            }
        }
        if (liveEditing)
        {
            hifi::screenLabel(g, u("目标曲线"), legendBounds.removeFromLeft(78), 11, targetColour);
            if (showResponse)
                hifi::screenLabel(g, u(livePending || responseNeedsRefresh ? "上次确认的频响" : "已应用频响"), legendBounds, 11, responseColour);
            else
                hifi::screenLabel(g, u("正在载入频响"), legendBounds, 11, hifi::muted);
        }
        else hifi::screenLabel(g, legend, legendBounds, compact ? 10.f : 11.f, hifi::accent);
    }
    if (!compact) hifi::screenLabel(g, rateText, {36,432,getWidth()-72,22}, 13, hifi::accent);
    if (!compact) hifi::screenLabel(g, !authoring() && headroomNotice.isNotEmpty() ? headroomNotice
        : !authoring() && preparedRate > GraphicEqProcessor::maximumLiveSampleRate
        ? u("此内部采样率需停止后编辑曲线 · MIX / TRIM仍可实时调节")
        : linear ? u("线性相位 FIR · 包含群延迟，可能前振铃 · 不是整机实测延迟")
        : u("有限长度最小相位 · TRIM不改文件曲线 · 非自动响度补偿、实测耳机校准或整机延迟"), {36, 469, getWidth() - 72, 20}, 12, hifi::muted);
    if (authoring())
    {
        if (!sourceShown && g.getClipBounds().getBottom() < layout.controlsY - 10) return;
        const auto divider = float(layout.controlsY - 6);
        hifi::screenLine(g, 24, divider, float(getWidth()-24), divider, hifi::muted.withAlpha(.18f), .7f);
        dialTitle(frequency, "频率");
        dialTitle(gain, "增益");
        dialTitle(preamp, "前级");
        juce::String status;
        if (commitPending) status = u("正在检查曲线，请稍候…");
        else if (commitError.isNotEmpty()) status = u("曲线应用失败 · ") + commitError;
        else if (liveEditing)
            status = u(livePending ? "正在更新声音…" : responseNeedsRefresh ? "正在更新频响图…" : "实时调节中");
        else if (stagedPhase != savedPhase && GraphicEqDesign::isLinearPhase(stagedPhase))
            status = phaseLabel(stagedPhase) + u("未应用 · ")
                + linearPhaseMinimumDelay(previewRate ? previewRate : preparedRate, stagedPhase);
        else if (draftChanged()) status = u("点「应用曲线」更新机架草稿");
        else if (isDetailView()) status = u("与机架草稿一致");
        else if (!sourceShown) status = u("拖动频点调节，双击空白处加点");
        if (exportNotice.isNotEmpty() && !commitPending && commitError.isEmpty()
            && (!liveEditing || !effect.liveCurveEditPending())) status = exportNotice;
        if (headroomNotice.isNotEmpty() && !commitPending && commitError.isEmpty()
            && (!liveEditing || !effect.liveCurveEditPending())) status = headroomNotice;
        hifi::screenLabel(g, status, layout.status, 12, commitError.isNotEmpty() ? hifi::copper : hifi::accent);
        if (sourceShown)
            hifi::screenLabel(g, u("已应用曲线的文本 · 只读"), layout.graph.reduced(12).withHeight(18), 10, hifi::muted);
    }
}
juce::AudioProcessorEditor* GraphicEqProcessor::createEditor() { return new GraphicEqEditor(*this); }
}
