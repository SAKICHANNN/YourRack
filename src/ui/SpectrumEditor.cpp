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
    setName(u("频谱仪")); setSize(880, 480);
    setLookAndFeel(&look);
    hold.setButtonText(u("保持")); hold.setComponentID("spectrum-hold");
    range.setButtonText("96 dB"); range.setComponentID("spectrum-range");
    remember.setButtonText(u("记作参考")); remember.setComponentID("spectrum-remember-reference");
    clearReference.setButtonText(u("清除参考")); clearReference.setComponentID("spectrum-clear-reference");
    for (auto* button : {&hold, &range, &remember, &clearReference}) addAndMakeVisible(button);
    hold.onClick = [this] {
        held = !held; hold.setToggleState(held, juce::dontSendNotification);
        hold.setButtonText(held ? u("继续") : u("保持"));
        if (!held) {
            analysis.clear(); valid = false; abnormal = false; updatedAt = 0;
            if (observing) { effect.endObservation(); observing = effect.beginObservation(); }
        }
        updateReferenceButtons(); repaint();
    };
    range.onClick = [this] { wide = !wide; range.setButtonText(wide ? "144 dB" : "96 dB"); repaint(); };
    remember.onClick = [this] { rememberReference(); updateReferenceButtons(); repaint(); };
    clearReference.onClick = [this] { effect.clearSpectrumReference(); updateReferenceButtons(); repaint(); };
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
    const int y = getHeight() - 50;
    remember.setBounds(354, y, 124, 32); clearReference.setBounds(488, y, 124, 32);
    hold.setBounds(628, y, 92, 32); range.setBounds(730, y, 92, 32);
}
juce::Rectangle<float> SpectrumEditor::plotBounds() const { return {108, 121, float(getWidth() - 194), 209}; }
juce::Rectangle<int> SpectrumEditor::screenBounds() const noexcept { return {58, 72, getWidth() - 116, getHeight() - 130}; }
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
    clearReference.setEnabled(effect.spectrumReference() != nullptr);
}
void SpectrumEditor::mouseMove(const juce::MouseEvent& event) {
    const auto plot = plotBounds();
    const float position = plot.contains(event.position) ? (event.position.x - plot.getX()) / plot.getWidth() : -1;
    if (position == probePosition) return;
    probePosition = position;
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
    plotColumnCount = std::min(2048, int(plot.getWidth()) + 1);
    if (plotColumnCount <= 0 || upper <= lower) return;
    const double logSpan = std::log(upper / lower);
    binColumns[0] = -1;
    for (int bin = 1; bin < SpectrumAnalysis::bins; ++bin) {
        const double frequency = bin * sampleRate / SpectrumAnalysis::size;
        auto& column = binColumns[std::size_t(bin)];
        if (frequency < lower || frequency > upper) { column = -1; continue; }
        const auto x = plot.getX() + float(std::log(frequency / lower) / logSpan) * plot.getWidth();
        column = juce::jlimit(0, plotColumnCount - 1, int(x - plot.getX()));
    }
}
void SpectrumEditor::drawPlotUnderlay(juce::Graphics& g, double lower, double upper, float floor, bool showReference) const {
    const auto plot = plotBounds();
    for (int i = 0; i <= 4; ++i) {
        const float y = plot.getY() + plot.getHeight() * i / 4;
        hifi::screenLine(g, plot.getX(), y, plot.getRight(), y, amber.withAlpha(.1f));
        hifi::screenLabel(g, juce::String(int(floor * i / 4)), {64, int(y) - 7, 40, 15}, 10, amber.withAlpha(.6f));
    }
    if (upper <= lower || plot.getWidth() <= 0) return;
    const double logSpan = std::log(upper / lower);
    for (double hz : {20., 50., 100., 200., 500., 1000., 2000., 5000., 10000., 20000.}) if (hz >= lower && hz <= upper) {
        const auto x = plot.getX() + float(std::log(hz / lower) / logSpan) * plot.getWidth();
        hifi::screenLine(g, x, plot.getY(), x, plot.getBottom(), amber.withAlpha(.08f));
        hifi::screenText(g, hz >= 1000 ? juce::String(hz / 1000, 0) + "k" : juce::String(hz, 0),
            {int(x) - 18, 336, 36, 16}, 10, amber.withAlpha(.6f), juce::Justification::centred);
    }
    if (showReference) for (std::size_t ch : {1u, 0u})
        hifi::screenPath(g, referenceTraces[ch], (ch == 0 ? amber : cyan).withAlpha(.4f), 1.2f);
}
void SpectrumEditor::buildTrace(const std::array<float, SpectrumAnalysis::bins>& levels, float floor,
                                juce::Path& trace, juce::Path* stems) const {
    std::array<float, 2048> columns;
    std::fill_n(columns.begin(), plotColumnCount, floor);
    std::array<bool, 2048> present{};
    for (std::size_t bin = 1; bin < binColumns.size(); ++bin) {
        const auto column = binColumns[bin];
        if (column < 0) continue;
        const auto index = std::size_t(column);
        columns[index] = std::max(columns[index], juce::jlimit(floor, 0.0f, levels[bin]));
        present[index] = true;
    }
    trace.clear();
    if (stems) stems->clear();
    const auto bottom = plottedBounds.getBottom();
    for (int x = 0; x < plotColumnCount; ++x) if (present[std::size_t(x)]) {
        if (!stems && x % 8 >= 4) {
            // Dashed reference columns retain isolated bins and local peaks.
            const auto index = std::size_t(x);
            const bool isolated = x == 0 || x + 1 == plotColumnCount || !present[index - 1] || !present[index + 1];
            if (!isolated && !(columns[index] > columns[index - 1] && columns[index] >= columns[index + 1])) continue;
        }
        const float position = plottedBounds.getX() + float(x);
        const float y = bottom - (columns[std::size_t(x)] - floor) / -floor * plottedBounds.getHeight();
        if (stems) { stems->startNewSubPath(position, bottom); stems->lineTo(position, y); }
        trace.startNewSubPath(position, y); trace.lineTo(position + .8f, y);
    }
}
void SpectrumEditor::paint(juce::Graphics& g) {
    const auto glass = screenBounds();
    const auto plot = plotBounds();
    if (!fascia.isValid() || fascia.getWidth() != getWidth() * 2 || fascia.getHeight() != getHeight() * 2) {
        plotUnderlay = {};
        fascia = juce::Image(juce::Image::RGB, getWidth() * 2, getHeight() * 2, false);
        juce::Graphics face(fascia); face.addTransform(juce::AffineTransform::scale(2));
        hifi::machineShell(face, getLocalBounds(), hifi::MachineFinish::aluminium, float(getHeight()));
        face.setFont(juce::Font(juce::FontOptions(21))); face.setColour(juce::Colour(0xff353a39));
        face.drawText(u("AURA  /  频谱仪"), juce::Rectangle<int>{58, 22, 460, 30}, juce::Justification::centredLeft);
        face.setColour(juce::Colour(0xff737b7f)); face.fillRoundedRectangle(glass.toFloat().expanded(3), 8);
        hifi::lacquerGlass(face, glass.toFloat(), 6);
        face.setFont(juce::Font(juce::FontOptions(11))); face.setColour(juce::Colour(0xff353a39));
        face.drawText(u("STEREO SPECTRUM  /  信号直通"), juce::Rectangle<int>{58, getHeight() - 47, 284, 20}, juce::Justification::centredLeft);
    }
    g.drawImage(fascia, getLocalBounds().toFloat());
    const bool live = currentMeasurementIsLive();
    const double shownRate = displayedRate();
    const double upper = std::min(20000.0, .49 * shownRate), lower = std::max(20.0, shownRate / SpectrumAnalysis::size);
    const float floor = wide ? -144.0f : -96.0f;
    const auto* reference = effect.spectrumReference();
    const auto probe = probeReading();
    hifi::screenLabel(g, "L", {80, 88, 24, 18}, 13, amber);
    hifi::screenLabel(g, "R", {110, 88, 24, 18}, 13, cyan);
    hifi::screenLabel(g, "dBFS / BIN", {148, 88, 150, 18}, 11, amber.withAlpha(.65f));
    if (reference) hifi::screenLabel(g, u("参考 ") + juce::String(reference->sampleRate / 1000, 1) + " kHz",
        {306, 88, 232, 18}, 10, amber.withAlpha(.6f));
    static constexpr const char* statusLabels[]{"另一面板正在观察", "保持", "停止", "信号异常", "正在积累音频", "等待音频", "实时"};
    hifi::screenText(g, u(statusLabels[std::size_t(displayStatus())]), {getWidth() - 308, 88, 222, 18}, 12, amber, juce::Justification::centredRight);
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
    if (graphScaleChanged || referenceChanged) plotUnderlay = {};
    const auto scale = g.getInternalContext().getPhysicalPixelScaleFactor();
    const auto underlayBounds = glass.withY(110).withBottom(356).expanded(4, 0).getIntersection(getLocalBounds());
    // Rasterize just the stationary scope layer on an integer pixel grid.
    // Keep the original vector drawing for other DPI scales or vector exports.
    if ((scale == 1.0f || scale == 2.0f) && !g.getInternalContext().isVectorDevice() && !underlayBounds.isEmpty()) {
        const auto pixelBounds = underlayBounds * int(scale);
        if (!plotUnderlay.isValid() || plotUnderlay.getBounds() != pixelBounds.withZeroOrigin()) {
            plotUnderlay = juce::Image(juce::Image::RGB, pixelBounds.getWidth(), pixelBounds.getHeight(), false);
            juce::Graphics underlay(plotUnderlay);
            underlay.addTransform(juce::AffineTransform::translation(float(-underlayBounds.getX()), float(-underlayBounds.getY())).scaled(scale));
            underlay.drawImage(fascia, getLocalBounds().toFloat());
            drawPlotUnderlay(underlay, lower, upper, floor, showReference);
        }
        g.drawImage(plotUnderlay, underlayBounds.toFloat());
    } else drawPlotUnderlay(g, lower, upper, floor, showReference);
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
        hifi::screenLabel(g, juce::String(probe->frequency, 2) + " Hz / BIN " + juce::String(probe->bin), {80, 358, 274, 16}, 10, amber);
        hifi::screenLabel(g, "L " + levelText(probe->leftDb) + " dBFS", {366, 358, 180, 16}, 10, amber);
        hifi::screenLabel(g, "R " + levelText(probe->rightDb) + " dBFS", {558, 358, 180, 16}, 10, cyan);
        if (reference) {
            if (probe->leftReferenceDb && probe->rightReferenceDb) {
                hifi::screenLabel(g, u("参考 / dBFS"), {80, 380, 274, 16}, 10, amber.withAlpha(.65f));
                hifi::screenLabel(g, "L " + levelText(*probe->leftReferenceDb), {366, 380, 180, 16}, 10, amber.withAlpha(.65f));
                hifi::screenLabel(g, "R " + levelText(*probe->rightReferenceDb), {558, 380, 180, 16}, 10, cyan.withAlpha(.65f));
                hifi::screenLabel(g, u("当前 − 参考 / dB"), {80, 400, 274, 16}, 10, amber.withAlpha(.65f));
                hifi::screenLabel(g, "L " + (probe->leftDifferenceDb ? levelText(*probe->leftDifferenceDb) : "--"), {366, 400, 180, 16}, 10, amber);
                hifi::screenLabel(g, "R " + (probe->rightDifferenceDb ? levelText(*probe->rightDifferenceDb) : "--"), {558, 400, 180, 16}, 10, cyan);
            } else hifi::screenLabel(g, u("参考与当前采样率不同 · 差值不可用"), {80, 400, 658, 16}, 10, amber.withAlpha(.65f));
        }
    } else {
        hifi::screenLabel(g, "HANN 4096  /  " + (shownRate > 0 ? juce::String(shownRate / 4096, 2) + " Hz / BIN" : juce::String("-- Hz / BIN")),
            {80, 358, 600, 16}, 10, amber.withAlpha(.6f));
    }
    if (reference && !probe) {
        const auto note = shownRate > 0 && reference->sampleRate != shownRate ? u("参考与当前采样率不同 · 差值不可用")
            : held ? u("参考保留 · 当前频谱已保持") : live ? u("参考保留 · 移动探针查看差值")
            : u("参考保留 · 等待有效的当前频谱");
        hifi::screenLabel(g, note, {80, 400, 658, 16}, 10, amber.withAlpha(.65f));
    }
}
juce::String SpectrumEditor::screenshot(const juce::File& file) {
    refresh(); file.getParentDirectory().createDirectory(); auto out = file.createOutputStream();
    if (!out || !out->setPosition(0)) return "Cannot create spectrum screenshot.";
    out->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 2), *out) ? juce::String() : "Cannot write spectrum screenshot.";
}
}
