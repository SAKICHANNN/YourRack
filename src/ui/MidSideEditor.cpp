#include "MidSideEditor.h"

namespace aura {
namespace {
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
const juce::Rectangle<int> input{50, 104, 220, 169}, output{590, 104, 220, 169};
const juce::Rectangle<int> readout{319, 276, 222, 28};
const std::array<juce::Point<int>, 4> meterOrigins{{{70, 170}, {70, 216}, {610, 170}, {610, 216}}};
const juce::Rectangle<int> meterSize{10, 180};
}
MidSideEditor::MidSideEditor(MidSideProcessor& owner) : AudioProcessorEditor(owner), effect(owner) {
    setName(u(effect.mode() == MidSideMode::encode ? "M/S 编码" : "M/S 解码"));
    setSize(860, 370);
    setTooltip(u("固定中侧矩阵：编码 M=(L+R)/2、S=(L-R)/2，解码 L=M+S、R=M-S。中间的立体声线左=M、右=S。处理后需解码再听音；只旁通其中一台会改变声道含义，请用整链原声对照。电平表显示矩阵两侧各声道的采样峰值（dBFS），矩阵输出在机架混合及旁通之前。红格表示内部浮点峰值超过 0 dBFS。0 采样仅指矩阵本身。"));
    effect.attachMatrixDisplay();
    startTimerHz(60);
}
MidSideEditor::~MidSideEditor() {
    stopTimer();
    effect.detachMatrixDisplay();
}
void MidSideEditor::timerCallback() {
    if (!isShowing()) return;
    const unsigned state = (effect.isPrepared() ? 1u : 0u) | (effect.processingFailed() ? 2u : 0u);
    if (state != lastState) { lastState = state; repaint(readout); }
    const auto peaks = effect.matrixDisplayPeaks();
    for (std::size_t i = 0; i < peaks.size(); ++i) {
        if (hifi::meterLadderCells(meterSize, peaks[i], peaks[i] >= 0)
            != hifi::meterLadderCells(meterSize, displayedPeaks[i], displayedPeaks[i] >= 0))
            repaint({meterOrigins[i].x, meterOrigins[i].y, meterSize.getHeight(), meterSize.getWidth()});
    }
    displayedPeaks = peaks;
}
void MidSideEditor::paint(juce::Graphics& g) {
    const bool encoding = effect.mode() == MidSideMode::encode;
    hifi::machineShell(g, getLocalBounds(), hifi::MachineFinish::aluminium, float(getHeight()));
    auto engrave = [&](const juce::String& text, juce::Rectangle<int> area, float size) {
        g.setFont(juce::Font(juce::FontOptions(size)));
        g.setColour(juce::Colours::white.withAlpha(.45f)); g.drawText(text, area.translated(0, 1), juce::Justification::centredLeft);
        g.setColour(juce::Colour(0xff262b2c)); g.drawText(text, area, juce::Justification::centredLeft);
    };
    engrave("YourRack  /  MATRIX", {50, 24, 440, 18}, 12);
    engrave(u(encoding ? "中侧编码" : "中侧解码"), {50, 47, 370, 32}, 23);
    engrave(encoding ? "LR  >  MS" : "MS  >  LR", {600, 45, 210, 30}, 21);
    const auto light = juce::Colour(0xffe5c797);
    for (const auto& box : {input, output}) {
        if (!g.clipRegionIntersects(box)) continue;
        hifi::lacquerGlass(g, box.toFloat(), 7);
        g.setColour(juce::Colour(0xffece8de).withAlpha(.18f)); g.drawRoundedRectangle(box.toFloat().reduced(.5f), 7, 1);
        auto heading = box.reduced(20, 16).withHeight(21);
        hifi::screenText(g, "dBFS", heading.removeFromRight(42), 11, light.withAlpha(.7f), juce::Justification::right);
        hifi::screenLabel(g, box == input ? "INPUT" : "OUTPUT", heading, 16, light);
        juce::Rectangle<int> scale{box.getX() + 20, 237, 180, 18};
        hifi::screenLabel(g, "-60", scale.removeFromLeft(32), 11, light.withAlpha(.7f));
        hifi::screenText(g, "0", scale.removeFromRight(32), 11, light.withAlpha(.7f), juce::Justification::right);
    }
    hifi::screenLabel(g, encoding ? "L / LEFT" : "M / MID", {70, 150, 180, 18}, 14, light);
    hifi::screenLabel(g, encoding ? "R / RIGHT" : "S / SIDE", {70, 196, 180, 18}, 14, light);
    hifi::screenLabel(g, encoding ? "M / MID" : "L / LEFT", {610, 150, 180, 18}, 14, light);
    hifi::screenLabel(g, encoding ? "S / SIDE" : "R / RIGHT", {610, 196, 180, 18}, 14, light);
    for (std::size_t i = 0; i < displayedPeaks.size(); ++i) {
        const auto origin = meterOrigins[i];
        const juce::Rectangle<int> lane{origin.x, origin.y, meterSize.getHeight(), meterSize.getWidth()};
        if (!g.clipRegionIntersects(lane)) continue;
        juce::Graphics::ScopedSaveState save(g);
        g.addTransform(juce::AffineTransform::rotation(juce::MathConstants<float>::halfPi)
            .translated(float(lane.getRight()), float(origin.y)));
        hifi::meterLadder(g, meterSize, displayedPeaks[i], displayedPeaks[i] >= 0);
    }
    // A passive transformer-style matrix on the panel, with two wound paths.
    // Main-cabinet jacks remain the actual interactive routing controls.
    for (float y : {166.f, 220.f}) {
        g.setColour(juce::Colour(0xff4b5355)); g.drawLine(290, y, 570, y, 3);
        juce::Path winding;
        winding.startNewSubPath(346, y);
        for (int i = 0; i < 6; ++i) {
            const float x = 346.f + float(i) * 25.f;
            winding.cubicTo(x + 3, y - 22, x + 22, y - 22, x + 25, y);
        }
        g.setColour(juce::Colours::black.withAlpha(.3f)); g.strokePath(winding, juce::PathStrokeType(7));
        g.setColour(hifi::copper.darker(.18f)); g.strokePath(winding, juce::PathStrokeType(3));
        g.setColour(juce::Colour(0xfff2d2ac).withAlpha(.65f)); g.strokePath(winding, juce::PathStrokeType(.6f));
    }
    g.setColour(juce::Colour(0xff808585)); g.drawLine(335, 186, 517, 186, 2); g.drawLine(335, 193, 517, 193, 2);
    hifi::lacquerGlass(g, readout.toFloat(), 4);
    const auto state = effect.processingFailed() ? "FAULT / STOP" : effect.isPrepared() ? "READY / 0 SMP" : "STOPPED / 0 SMP";
    hifi::screenLabel(g, state, readout.reduced(12, 4), 14, effect.processingFailed() ? juce::Colour(0xffffba9b) : light);
    engrave(u("编码  >  中侧处理  >  解码"), {50, 320, 500, 22}, 14);
    engrave("0 SAMPLES / MATRIX ONLY", {570, 321, 260, 20}, 12);
}
juce::String MidSideEditor::screenshot(const juce::File& file) {
    displayedPeaks = effect.matrixDisplayPeaks();
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create matrix screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 2), *stream)
        ? juce::String() : "Cannot write matrix screenshot.";
}
}
