#include "SpectrumEditor.h"
#include <cmath>
#include <limits>

namespace aura {
namespace {
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
const juce::Colour amber(0xffe7b77a), cyan(0xff91b9be);
}
SpectrumAnalysis::SpectrumAnalysis() {
    for (int i = 0; i < size; ++i) {
        window[std::size_t(i)] = float(.5 - .5 * std::cos(juce::MathConstants<double>::twoPi * i / (size - 1)));
        windowSum += window[std::size_t(i)];
    }
    clear();
}
void SpectrumAnalysis::clear() noexcept {
    cursor = count = 0;
    measuredSignal = false;
    for (auto& channel : levels) channel.fill(-std::numeric_limits<float>::infinity());
}
bool SpectrumAnalysis::append(const float* l, const float* r, std::size_t frames) noexcept {
    if (!l || !r) { clear(); return false; }
    for (std::size_t i = 0; i < frames; ++i) {
        if (!std::isfinite(l[i]) || !std::isfinite(r[i])) { clear(); return false; }
        history[0][std::size_t(cursor)] = l[i]; history[1][std::size_t(cursor)] = r[i];
        cursor = (cursor + 1) % size; count = std::min(size, count + 1);
    }
    return true;
}
bool SpectrumAnalysis::analyse() {
    if (!ready()) return false;
    measuredSignal = false;
    for (std::size_t ch = 0; ch < 2; ++ch) {
        work.fill(0);
        for (int i = 0; i < size; ++i)
            work[std::size_t(i)] = history[ch][std::size_t((cursor + i) % size)] * window[std::size_t(i)];
        fft.performRealOnlyForwardTransform(work.data(), true);
        for (int bin = 0; bin < bins; ++bin) {
            if (!std::isfinite(work[std::size_t(2 * bin)]) || !std::isfinite(work[std::size_t(2 * bin + 1)])) { clear(); return false; }
            const double magnitude = std::hypot(double(work[std::size_t(2 * bin)]), double(work[std::size_t(2 * bin + 1)]))
                * (bin == 0 || bin == size / 2 ? 1.0 : 2.0) / windowSum;
            measuredSignal |= magnitude > 0;
            levels[ch][std::size_t(bin)] = magnitude > 0 ? float(20 * std::log10(magnitude))
                : -std::numeric_limits<float>::infinity();
        }
    }
    return true;
}
SpectrumEditor::SpectrumEditor(SpectrumProcessor& owner) : AudioProcessorEditor(owner), effect(owner) {
    setName(u("频谱仪")); setComponentID("spectrum-editor"); setSize(880, 480);
    setLookAndFeel(&look);
    hold.setButtonText(u("冻结")); hold.setComponentID("spectrum-hold");
    range.setButtonText(u("量程 96 dB")); range.setComponentID("spectrum-range");
    remember.setButtonText(u("记作参考")); remember.setComponentID("spectrum-remember-reference");
    clearReference.setButtonText(u("清除参考")); clearReference.setComponentID("spectrum-clear-reference");
    int order = 1;
    for (auto* button : {&clearReference, &remember, &hold, &range}) {
        addAndMakeVisible(button);
        button->setWantsKeyboardFocus(true);
        button->setExplicitFocusOrder(order++);
    }
    hold.onClick = [this] {
        held = !held; hold.setToggleState(held, juce::dontSendNotification);
        hold.setButtonText(held ? u("继续") : u("冻结"));
        if (!held) {
            analysis.clear(); valid = false; abnormal = false; updatedAt = 0;
            if (observing) { effect.endObservation(); observing = effect.beginObservation(); }
        }
        updateReferenceButtons(); repaint(screenBounds());
    };
    range.onClick = [this] {
        wide = !wide;
        range.setButtonText(u(wide ? "量程 144 dB" : "量程 96 dB"));
        repaint(screenBounds());
    };
    remember.onClick = [this] { rememberReference(); updateReferenceButtons(); repaint(screenBounds()); };
    clearReference.onClick = [this] {
        const bool focused = clearReference.hasKeyboardFocus(false);
        effect.clearSpectrumReference();
        updateReferenceButtons();
        if (focused) (remember.isEnabled() ? remember : hold).grabKeyboardFocus();
        repaint(screenBounds());
    };
    range.setTooltip(u("Hann 4096 点。纵轴为频点正弦峰值 dBFS；不是 RMS、响度或噪声频带能量。非整频点正弦会产生谱泄漏与幅度偏差。分析仅在打开本面板时运行。在频谱内移动鼠标，读取最近实际 FFT 频点；保持后仍可查看，不插值。"));
    hold.setTooltip(u("冻结当前频谱；继续时重新积累新的音频。声音始终直通。"));
    remember.setTooltip(u("记住当前左右频谱，保留在这一台机器中；收起再打开仍可对照，不写入会话文件。全静音、异常或未积累完整的频谱不能记作参考。节目内容变化也会改变频谱，差值不是传递函数或音质测量。"));
    clearReference.setTooltip(u("清除这一台机器的临时参考，不改变声音。"));
    observing = effect.beginObservation(); updateReferenceButtons(); startTimerHz(30);
}
SpectrumEditor::~SpectrumEditor() {
    stopTimer(); if (observing) effect.endObservation(); setLookAndFeel(nullptr);
}
void SpectrumEditor::resized() {
    auto head = getLocalBounds().reduced(42, 12).removeFromTop(34);
    const auto wideHead = getWidth() >= 840;
    range.setBounds(head.removeFromRight(wideHead ? 126 : 108));
    head.removeFromRight(8);
    hold.setBounds(head.removeFromRight(wideHead ? 96 : 80));
    head.removeFromRight(18);
    remember.setBounds(head.removeFromRight(wideHead ? 108 : 90));
    head.removeFromRight(8);
    clearReference.setBounds(head.removeFromRight(wideHead ? 108 : 90));
}
juce::Rectangle<float> SpectrumEditor::plotBounds() const {
    return screenBounds().toFloat().withTrimmedLeft(48.f).withTrimmedRight(28.f)
        .withTrimmedTop(40.f).withTrimmedBottom(88.f);
}
juce::Rectangle<int> SpectrumEditor::screenBounds() const noexcept {
    return {42, 58, getWidth() - 84, getHeight() - 78};
}
double SpectrumEditor::displayedRate() const noexcept { return rate > 0 ? rate : effect.observationSampleRate(); }
bool SpectrumEditor::currentCaptureIsFresh() const noexcept {
    return observing && !held && rate > 0 && effect.observationSampleRate() == rate
        && measurementRevision != 0 && effect.observationRevision() == measurementRevision
        && updatedAt > 0 && juce::Time::getMillisecondCounterHiRes() - updatedAt < 250;
}
bool SpectrumEditor::currentMeasurementIsLive() const noexcept {
    return valid && !abnormal && currentCaptureIsFresh();
}
bool SpectrumEditor::canRememberReference() const noexcept {
    return observing && valid && !abnormal && rate > 0 && analysis.hasSignal() && (held || currentMeasurementIsLive());
}
bool SpectrumEditor::rememberReference() {
    refresh();
    if (!canRememberReference()) return false;
    return effect.rememberSpectrumReference({analysis.measuredLevels(), rate});
}
void SpectrumEditor::updateReferenceButtons() {
    remember.setEnabled(canRememberReference());
    const bool saved = effect.spectrumReference() != nullptr;
    if (clearReference.isVisible() != saved) {
        clearReference.setVisible(saved);
        remember.setButtonText(u(saved ? "更新参考" : "记作参考"));
    }
    clearReference.setEnabled(saved);
}
void SpectrumEditor::mouseMove(const juce::MouseEvent& event) {
    const auto plot = plotBounds();
    const float position = plot.contains(event.position) ? (event.position.x - plot.getX()) / plot.getWidth() : -1;
    if (position == probePosition) return;
    const auto before = probeReading();
    probePosition = position;
    const auto after = probeReading();
    if ((!before && !after) || (before && after && before->bin == after->bin)) return;
    repaint(screenBounds());
}
void SpectrumEditor::mouseDrag(const juce::MouseEvent& event) { mouseMove(event); }
void SpectrumEditor::mouseExit(const juce::MouseEvent&) {
    if (probePosition < 0) return;
    probePosition = -1;
    repaint(screenBounds());
}
std::optional<SpectrumEditor::ProbeReading> SpectrumEditor::probeReading() const {
    const bool live = currentMeasurementIsLive();
    if (probePosition < 0 || !valid || !(live || held) || rate <= 0) return std::nullopt;
    const double lower = std::max(20.0, rate / SpectrumAnalysis::size), upper = std::min(20000.0, .49 * rate);
    if (!(upper > lower)) return std::nullopt;
    const double spacing = rate / SpectrumAnalysis::size;
    const int first = int(std::ceil(lower / spacing)), last = int(std::floor(upper / spacing));
    if (first > last) return std::nullopt;
    const double fractionalBin = lower * std::pow(upper / lower, probePosition) / spacing;
    const int below = int(std::floor(fractionalBin));
    // Nearest rendered bin on the logarithmic screen: midpoint is geometric,
    // not the arithmetic midpoint in Hz. Never interpolate the measured level.
    const int bin = juce::jlimit(first, last, fractionalBin * fractionalBin > double(below) * (below + 1) ? below + 1 : below);
    ProbeReading result{bin, bin * spacing, analysis.level(0, bin), analysis.level(1, bin), {}, {}, {}, {}};
    if (const auto* reference = effect.spectrumReference(); reference && reference->sampleRate == rate) {
        result.leftReferenceDb = reference->levels[0][std::size_t(bin)];
        result.rightReferenceDb = reference->levels[1][std::size_t(bin)];
        // A held trace keeps its historical clock/levels, but is not current
        // audio. Never label it, stale data or a different clock as a live delta.
        if (currentMeasurementIsLive()) {
            if (std::isfinite(result.leftDb) && std::isfinite(*result.leftReferenceDb))
                result.leftDifferenceDb = result.leftDb - *result.leftReferenceDb;
            if (std::isfinite(result.rightDb) && std::isfinite(*result.rightReferenceDb))
                result.rightDifferenceDb = result.rightDb - *result.rightReferenceDb;
        }
    }
    return result;
}
bool SpectrumEditor::refresh() {
    if (!observing) { updateReferenceButtons(); return false; }
    const bool hadTrace = valid;
    const bool hadSignal = analysis.hasSignal();
    const double now = juce::Time::getMillisecondCounterHiRes();
    // A skipped/bypassed graph does not call the tap. Discard history before
    // consuming resumed capture so the two sides cannot form one FFT window.
    if (!held && updatedAt > 0 && now - updatedAt > 250) { analysis.clear(); valid = false; }
    bool received = false;
    for (int batch = 0; batch < 4; ++batch) {
        const auto next = effect.readObservation(left.data(), right.data(), left.size());
        if (next.gap || generation != next.generation || rate != next.sampleRate) {
            generation = next.generation; if (!held) rate = next.sampleRate;
            if (!held) { analysis.clear(); valid = false; abnormal = false; }
        }
        if (next.frames == 0) break;
        updatedAt = now; received = true;
        if (!held) {
            measurementRevision = next.lifecycleRevision;
            if (!analysis.append(left.data(), right.data(), next.frames)) { abnormal = true; valid = false; }
            else if (analysis.ready()) abnormal = false;
        }
    }
    if (!held && received && !abnormal) {
        const bool complete = analysis.ready(); valid = analysis.analyse();
        if (complete && !valid) abnormal = true;
    }
    updateReferenceButtons();
    const bool changed = !held && received && valid && (!hadTrace || hadSignal || analysis.hasSignal());
    traceDirty |= changed;
    return changed;
}
SpectrumEditor::DisplayStatus SpectrumEditor::displayStatus() const noexcept {
    if (!observing) return DisplayStatus::busy;
    if (held) return DisplayStatus::held;
    if (!effect.isPrepared()) return DisplayStatus::stopped;
    if (abnormal) return DisplayStatus::abnormal;
    const bool fresh = currentCaptureIsFresh();
    if (!valid && fresh) return DisplayStatus::filling;
    return valid && fresh ? DisplayStatus::live : DisplayStatus::waiting;
}
bool SpectrumEditor::refreshDisplay() {
    const bool measurementChanged = refresh();
    const auto status = displayStatus();
    const auto sampleRate = displayedRate();
    const auto reference = effect.spectrumReferenceRevision();
    const bool repaintNeeded = measurementChanged || status != lastDisplayStatus || sampleRate != lastDisplayRate
        || reference != lastDisplayReference;
    lastDisplayStatus = status;
    lastDisplayRate = sampleRate;
    lastDisplayReference = reference;
    return repaintNeeded;
}
void SpectrumEditor::timerCallback() { if (refreshDisplay()) repaint(screenBounds()); }
void SpectrumEditor::updatePlotColumns(juce::Rectangle<float> plot, double sampleRate, double lower, double upper) {
    plottedBounds = plot;
    plottedRate = sampleRate;
    // Store distinct plotted columns, not a fixed-width raster. At most one
    // new column per FFT bin, even on a display wider than the transform.
    plotColumnCount = 0;
    binColumns.fill(-1);
    if (plot.getWidth() <= 0 || upper <= lower) return;
    const double logSpan = std::log(upper / lower);
    int last = -1;
    for (int bin = 1; bin < SpectrumAnalysis::bins; ++bin) {
        const double frequency = bin * sampleRate / SpectrumAnalysis::size;
        if (frequency < lower || frequency > upper) continue;
        const int x = juce::roundToInt(std::log(frequency / lower) / logSpan * plot.getWidth());
        if (last != x) {
            columnX[std::size_t(plotColumnCount++)] = x;
            last = x;
        }
        binColumns[std::size_t(bin)] = plotColumnCount - 1;
    }
}
void SpectrumEditor::drawPlotUnderlay(juce::Graphics& g, double lower, double upper, float floor, bool showReference) const {
    const auto plot = plotBounds();
    for (int i = 0; i <= 4; ++i) {
        const float y = plot.getY() + plot.getHeight() * i / 4;
        hifi::screenLine(g, plot.getX(), y, plot.getRight(), y, amber.withAlpha(.1f));
        hifi::screenText(g, juce::String(int(floor * i / 4)), {int(plot.getX()) - 44, int(y) - 9, 35, 18},
                         12.f, amber.withAlpha(.78f), juce::Justification::centredRight);
    }
    if (upper <= lower || plot.getWidth() <= 0) return;
    const double logSpan = std::log(upper / lower);
    for (double hz : {20., 50., 100., 200., 500., 1000., 2000., 5000., 10000., 20000.}) if (hz >= lower && hz <= upper) {
        const auto x = plot.getX() + float(std::log(hz / lower) / logSpan) * plot.getWidth();
        hifi::screenLine(g, x, plot.getY(), x, plot.getBottom(), amber.withAlpha(.08f));
        hifi::screenText(g, hz >= 1000 ? juce::String(hz / 1000, 0) + "k" : juce::String(hz, 0),
            {int(x) - 20, int(plot.getBottom()) + 4, 40, 18}, 12.f, amber.withAlpha(.78f), juce::Justification::centred);
    }
    if (showReference) for (std::size_t ch : {1u, 0u})
        hifi::screenPath(g, referenceTraces[ch], (ch == 0 ? amber : cyan).withAlpha(.4f), 1.2f);
}
void SpectrumEditor::buildTrace(const std::array<float, SpectrumAnalysis::bins>& levels, float floor,
                                juce::Path& trace, juce::Path* stems) const {
    std::array<float, SpectrumAnalysis::bins> columns;
    std::fill_n(columns.begin(), plotColumnCount, floor);
    for (std::size_t bin = 1; bin < binColumns.size(); ++bin) {
        const auto column = binColumns[bin];
        if (column < 0) continue;
        const auto index = std::size_t(column);
        columns[index] = std::max(columns[index], juce::jlimit(floor, 0.0f, levels[bin]));
    }
    trace.clear();
    if (stems) stems->clear();
    const auto bottom = plottedBounds.getBottom();
    for (std::size_t i = 0; i < std::size_t(plotColumnCount); ++i) {
        const auto x = columnX[i];
        if (!stems && x % 8 >= 4) {
            const bool isolated = i == 0 || i + 1 == std::size_t(plotColumnCount)
                || columnX[i - 1] + 1 != x || columnX[i + 1] != x + 1;
            if (!isolated && !(columns[i] > columns[i - 1] && columns[i] >= columns[i + 1])) continue;
        }
        const float position = plottedBounds.getX() + float(x);
        const float y = bottom - (columns[i] - floor) / -floor * plottedBounds.getHeight();
        if (stems) { stems->startNewSubPath(position, bottom); stems->lineTo(position, y); }
        trace.startNewSubPath(position, y); trace.lineTo(position + .8f, y);
    }
}
void SpectrumEditor::paint(juce::Graphics& g) {
    const auto glass = screenBounds();
    const auto plot = plotBounds();
    const bool live = currentMeasurementIsLive();
    const double shownRate = displayedRate();
    const double upper = std::min(20000.0, .49 * shownRate), lower = std::max(20.0, shownRate / SpectrumAnalysis::size);
    const float floor = wide ? -144.0f : -96.0f;
    const auto* reference = effect.spectrumReference();
    const auto probe = probeReading();
    const bool mappingChanged = plottedBounds != plot || plottedRate != shownRate;
    const bool graphScaleChanged = mappingChanged || plottedFloor != floor;
    if (mappingChanged) updatePlotColumns(plot, shownRate, lower, upper);
    plottedFloor = floor;
    traceDirty |= graphScaleChanged;
    const auto referenceRevision = effect.spectrumReferenceRevision();
    const bool referenceChanged = plottedReference != referenceRevision;
    const bool showReference = reference && reference->sampleRate == shownRate && upper > lower && plot.getWidth() > 0;
    if (showReference && (graphScaleChanged || referenceChanged)) {
        for (std::size_t ch = 0; ch < referenceTraces.size(); ++ch)
            buildTrace(reference->levels[ch], floor, referenceTraces[ch], nullptr);
    }
    plottedReference = referenceRevision;
    // The case, grid and reference stay still during measurement. Cache them
    // together once at the peer's native density, including fractional DPI.
    panel.paint(g, getLocalBounds(), {shownRate, floor, referenceRevision}, [&](juce::Graphics& face) {
        hifi::machineShell(face, getLocalBounds(), hifi::MachineFinish::aluminium, float(getHeight()));
        face.setColour(juce::Colour(0xff2b3033));
        face.setFont(juce::Font(juce::FontOptions(21.f, juce::Font::bold)));
        face.drawText(u("频谱仪"), juce::Rectangle<int>{44, 12, 94, 34}, juce::Justification::centredLeft);
        if (getWidth() >= 835) {
            face.setFont(juce::Font(juce::FontOptions(14.f)));
            face.drawText(u("信号直通"), juce::Rectangle<int>{130, 12, 100, 34}, juce::Justification::centredLeft);
        }
        face.setColour(juce::Colour(0xff737b7f));
        face.fillRoundedRectangle(glass.toFloat().expanded(3), 8);
        hifi::lacquerGlass(face, glass.toFloat(), 6);
        drawPlotUnderlay(face, lower, upper, floor, showReference);
        auto row = glass.reduced(17, 7).removeFromTop(22);
        hifi::screenText(face, u("左 L"), row.removeFromLeft(54), 14.f, amber);
        hifi::screenText(face, u("右 R"), row.removeFromLeft(54), 14.f, cyan);
        hifi::screenText(face, "dBFS", row.removeFromLeft(65), 13.f, amber.withAlpha(.8f));
        if (reference)
            hifi::screenText(face, u("参考 ") + juce::String(reference->sampleRate / 1000, 1) + " kHz",
                             row.removeFromLeft(166), 13.f, amber.withAlpha(.8f));
        const auto edge = float(glass.getBottom() - 59);
        hifi::screenLine(face, float(glass.getX() + 14), edge, float(glass.getRight() - 14), edge, amber.withAlpha(.22f));
    });
    if (!g.clipRegionIntersects(glass)) return;
    static constexpr const char* statusLabels[]{"另一面板正在观察", "已冻结", "已停止", "信号异常", "正在接收音频", "等待音频", "实时"};
    const auto status = displayStatus();
    const auto statusText = (shownRate > 0 ? juce::String(shownRate / 1000, 1) + " kHz   " : juce::String())
        + u(statusLabels[std::size_t(status)]);
    hifi::screenText(g, statusText, glass.reduced(17, 7).removeFromTop(22).removeFromRight(214),
                     13.f, status == DisplayStatus::abnormal ? juce::Colour(0xffff8173) : amber, juce::Justification::centredRight);
    if (upper > lower && plot.getWidth() > 0) {
        if (valid && (live || held)) {
            if (traceDirty) {
                for (std::size_t ch = 0; ch < currentTraces.size(); ++ch)
                    buildTrace(analysis.measuredLevels()[ch], floor, currentTraces[ch], &currentStems[ch]);
                traceDirty = false;
            }
            for (std::size_t ch : {1u, 0u}) {
                const auto colour = ch == 0 ? amber : cyan;
                hifi::screenPath(g, currentStems[ch], colour.withAlpha(held ? .1f : .22f), .8f);
                hifi::screenPath(g, currentTraces[ch], colour.withAlpha(held ? .55f : .95f), 1.2f);
            }
        }
    }
    if (probe) {
        const float x = plot.getX() + float(std::log(probe->frequency / lower) / std::log(upper / lower)) * plot.getWidth();
        hifi::screenLine(g, x, plot.getY(), x, plot.getBottom(), amber.withAlpha(.4f));
        const auto levelText = [](float db) {
            if (std::isinf(db) && db < 0) return juce::String("-inf");
            if (!std::isfinite(db)) return juce::String("--");
            const double rounded = std::round(double(db) * 10) / 10;
            return (rounded > 0 ? "+" : "") + juce::String(rounded == 0 ? 0.0 : rounded, 1);
        };
        auto row = glass.reduced(18, 5).removeFromBottom(49);
        auto label = row.removeFromLeft(row.getWidth() * 32 / 100);
        auto leftReadout = row.removeFromLeft(row.getWidth() / 2);
        auto rightReadout = row;
        const auto frequency = juce::String(probe->frequency, 2) + " Hz";
        hifi::screenText(g, frequency, label.removeFromTop(25), 16.f, amber);
        hifi::screenText(g, "L   " + levelText(probe->leftDb) + " dBFS", leftReadout.removeFromTop(25), 15.f, amber);
        hifi::screenText(g, "R   " + levelText(probe->rightDb) + " dBFS", rightReadout.removeFromTop(25), 15.f, cyan);
        if (probe->leftReferenceDb && probe->rightReferenceDb) {
            const bool hasDiff = probe->leftDifferenceDb || probe->rightDifferenceDb;
            hifi::screenText(g, u(hasDiff ? "参考值  /  差值" : "参考值"), label, 12.f, amber.withAlpha(.8f));
            const auto pair = [&](float ref, const std::optional<float>& diff) {
                return levelText(ref) + " dBFS" + (hasDiff ? "   /   " + (diff ? levelText(*diff) + " dB" : juce::String("--")) : juce::String());
            };
            hifi::screenText(g, pair(*probe->leftReferenceDb, probe->leftDifferenceDb), leftReadout, 12.f, amber.withAlpha(.85f));
            hifi::screenText(g, pair(*probe->rightReferenceDb, probe->rightDifferenceDb), rightReadout, 12.f, cyan.withAlpha(.85f));
        } else if (reference) {
            hifi::screenText(g, u("采样率不同，无法比较"), glass.reduced(18, 5).removeFromBottom(24), 13.f, amber);
        } else {
            hifi::screenText(g, u("频点 ") + juce::String(probe->bin), label, 12.f, amber.withAlpha(.75f));
        }
    } else {
        const auto info = glass.reduced(18, 5).removeFromBottom(49);
        const auto note = reference && shownRate > 0 && !showReference ? u("采样率不同，无法比较")
            : !held && !live ? (reference ? u("已保留参考") : u("信号直通"))
            : reference && live ? u("指向频谱查看左右电平和差值") : u("指向频谱查看频率和左右电平");
        hifi::screenText(g, note, info.withTrimmedRight(212), 14.f, amber);
        const auto scaleText = "HANN 4096   " + (shownRate > 0 ? juce::String(shownRate / 4096, 2) + u(" Hz / 频点") : juce::String());
        hifi::screenText(g, scaleText, info.withTrimmedLeft(info.getWidth() - 212), 12.f,
                         amber.withAlpha(.72f), juce::Justification::centredRight);
    }
}
juce::String SpectrumEditor::screenshot(const juce::File& file) {
    refresh(); file.getParentDirectory().createDirectory(); auto out = file.createOutputStream();
    if (!out || !out->setPosition(0)) return "Cannot create spectrum screenshot.";
    out->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 2), *out) ? juce::String() : "Cannot write spectrum screenshot.";
}
}
