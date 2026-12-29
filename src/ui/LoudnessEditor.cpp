#include "LoudnessEditor.h"
#include <cmath>

namespace aura {
namespace { juce::String u(const char* value) { return juce::String::fromUTF8(value); } }
LoudnessEditor::LoudnessEditor(LoudnessProcessor& owner) : AudioProcessorEditor(owner), effect(owner) {
    setLookAndFeel(&theme);
    setName(u("响度仪表"));
    addAndMakeVisible(resetButton);
    resetButton.setComponentID("loudnessReset");
    resetButton.setTooltip(u("重新累计此处的 M / S / I 测量，不改变声音。综合响度至少可累计四小时；显示 FULL 时请重置。"));
    resetButton.onClick = [this] {
        effect.requestMeasurementReset(); // Audio applies it at the next block; never reset the effect from here.
        clearReading(); resetPending = true; repaint();
    };
    setSize(1200, 370);
    startTimerHz(15);
}
void LoudnessEditor::clearReading() { observation = LoudnessObservation{}; updatedAt = 0; }
void LoudnessEditor::refresh() {
    if (!effect.isPrepared()) { clearReading(); resetPending = false; return; }
    LoudnessObservation next;
    const bool read = effect.readObservation(next);
    // Latest request is sampled after the snapshot: a request arriving meanwhile only hides, never shows, a reading.
    const auto latest = effect.measurementResetGeneration();
    if (read && next.resetGeneration == latest) {
        if (next.publication != observation.publication) updatedAt = juce::Time::getMillisecondCounterHiRes();
        observation = next; resetPending = false;
    }
    else if (read || observation.resetGeneration != latest) { clearReading(); resetPending = true; }
}
void LoudnessEditor::timerCallback() { refresh(); repaint(); }
void LoudnessEditor::resized() { resetButton.setBounds(getWidth() - 58 - 110, getHeight() - 56, 110, 34); }
std::array<juce::Rectangle<int>, 3> LoudnessEditor::screens() const {
    constexpr int margin = 58, gap = 20;
    const int width = (getWidth() - 2 * margin - 2 * gap) / 3;
    return {{ juce::Rectangle<int>{margin, 104, width, 196},
              juce::Rectangle<int>{margin + width + gap, 104, width, 196},
              juce::Rectangle<int>{margin + 2 * (width + gap), 104, width, 196} }};
}
// Screen content only; the glass, its machined pocket and the engraved legend live in the cached fascia.
void LoudnessEditor::paintReading(juce::Graphics& g, juce::Rectangle<int> box, const juce::String& title,
    const juce::String& span, double lufs, bool show, const juce::String& status) {
    const auto light = hifi::accent;
    const int x = box.getX() + 24, inner = box.getWidth() - 48;
    hifi::screenLabel(g, title + "  " + span, {x, box.getY() + 16, inner, 16}, 11, light.withAlpha(.7f));
    // Exact zero energy is -inf. A finite value outside the two-digit readout
    // stays a valid measurement, expressed as a bound rather than silence.
    juce::String text("--.-");
    if (show && std::isfinite(lufs)) {
        const double tenths = std::round(lufs * 10);
        text = tenths < -999 ? juce::String("<-99.9") : tenths > 999 ? juce::String(">99.9")
            : juce::String(tenths == 0 ? 0.0 : tenths / 10, 1);
    }
    else if (show && std::isinf(lufs) && lufs < 0) text = u("-∞");
    hifi::screenLabel(g, text, {x, box.getY() + 36, inner - 76, 62}, 52, light);
    hifi::screenLabel(g, "LUFS", {box.getRight() - 66, box.getY() + 70, 50, 20}, 15, light);
    // Segmented bar, one cell per dB over -60..0; separate from the numeric display range.
    constexpr int cells = 60;
    const int pitch = juce::jmax(3, inner / cells);
    const juce::Rectangle<int> bar{x, box.getY() + 116, pitch * cells, 12};
    const int lit = show && std::isfinite(lufs)
        ? int(juce::jlimit(0.0, double(cells), std::floor(lufs + 60.0))) : 0;
    if (lit > 0) { g.setColour(light.withAlpha(.06f)); g.fillRect(bar.withWidth(lit * pitch - 1).expanded(2)); }
    for (int i = 0; i < cells; ++i) {
        g.setColour(light.withAlpha(i < lit ? .9f : .06f));
        g.fillRect(bar.getX() + i * pitch, bar.getY(), pitch - 1, bar.getHeight());
    }
    for (int i = 0; i <= 4; ++i) {
        const int tx = bar.getX() + i * 15 * pitch - (i == 4 ? 1 : 0);
        hifi::screenLine(g, tx + .5f, float(bar.getBottom() + 3), tx + .5f, float(bar.getBottom() + 7), light.withAlpha(.45f));
        const juce::String mark(-60 + i * 15);
        hifi::screenLabel(g, mark, {tx - mark.length() * 3, bar.getBottom() + 10, 36, 14}, 10, light.withAlpha(.7f));
    }
    // Status appears only when there is no current, unqualified reading to trust.
    if (status.isNotEmpty())
        hifi::screenLabel(g, status, {x, box.getBottom() - 34, inner, 18}, 13, light);
}
void LoudnessEditor::paint(juce::Graphics& g) {
    refresh(); // A rapid prepare/reset must not repaint the previous playback's reading.
    const auto boxes = screens();
    if (!fascia.isValid() || fascia.getWidth() != getWidth() * 2 || fascia.getHeight() != getHeight() * 2) {
        fascia = juce::Image(juce::Image::RGB, getWidth() * 2, getHeight() * 2, false);
        juce::Graphics metal(fascia); metal.addTransform(juce::AffineTransform::scale(2));
        hifi::machineShell(metal, getLocalBounds(), hifi::MachineFinish::aluminium, float(getHeight()));
        // Engraved legend: dark cut with the lower wall catching the upper-left light.
        auto engrave = [&](const juce::String& value, juce::Rectangle<int> area, float size, bool bold,
                           float kerning, juce::Justification justification) {
            auto font = juce::Font(juce::FontOptions(size)).withExtraKerningFactor(kerning);
            metal.setFont(bold ? font.boldened() : font);
            metal.setColour(juce::Colours::white.withAlpha(.45f)); metal.drawText(value, area.translated(0, 1), justification);
            metal.setColour(juce::Colour(0xff252a29)); metal.drawText(value, area, justification);
        };
        engrave("YourRack", {58, 24, 160, 16}, 11, true, .25f, juce::Justification::centredLeft);
        engrave(u("立体声"), {getWidth() - 258, 24, 200, 16}, 11, true, .25f, juce::Justification::centredRight);
        engrave(u("响度仪表"), {58, 42, 320, 30}, 22, false, 0, juce::Justification::centredLeft);
        const juce::String legends[] = {u("瞬时响度"), u("短期响度"), u("综合响度")};
        for (int i = 0; i < 3; ++i)
            engrave(legends[i], {boxes[size_t(i)].getX() + 2, 80, 200, 18}, 14, false, .05f, juce::Justification::centredLeft);
        engrave(u("仅测量此处信号 · 不改变声音"), {58, getHeight() - 46, getWidth() - 116 - 130, 16}, 11, false, .05f,
                juce::Justification::centredLeft);
        for (const auto& box : boxes) {
            // Milled pocket: the upper wall faces away from the light, the lower wall towards it.
            const auto cut = box.toFloat().expanded(3);
            juce::ColourGradient wall(juce::Colour(0xff7b8287), 0, cut.getY(), juce::Colour(0xffeef1f2), 0, cut.getBottom(), false);
            wall.addColour(.5, juce::Colour(0xffa9b1b6));
            metal.setGradientFill(wall); metal.fillRoundedRectangle(cut, 8.5f);
            hifi::lacquerGlass(metal, box.toFloat(), 6);
        }
    }
    g.drawImage(fascia, getLocalBounds().toFloat());
    const bool prepared = effect.isPrepared();
    const bool recent = updatedAt > 0 && juce::Time::getMillisecondCounterHiRes() - updatedAt < 750;
    const bool live = prepared && !resetPending && observation.frames > 0 && recent;
    const auto warming = [](const char* span) { return u("正在积累 ") + span + u(" 音频"); };
    // M and S keep their original behaviour; a pending reset only adds one earlier status.
    const auto windowStatus = [&](const char* span, bool ready, bool valid) -> juce::String {
        return !prepared ? u("停止") : resetPending ? u("正在复位") : !live ? u("等待音频")
            : !ready ? warming(span) : !valid ? u("信号异常") : juce::String();
    };
    const auto& o = observation;
    paintReading(g, boxes[0], "M", "400 ms", o.momentaryLufs, live && o.momentaryReady && o.momentaryValid,
        windowStatus("400 ms", o.momentaryReady, o.momentaryValid));
    paintReading(g, boxes[1], "S", "3 s", o.shortTermLufs, live && o.shortTermReady && o.shortTermValid,
        windowStatus("3 s", o.shortTermReady, o.shortTermValid));
    // I may hold its last value without recent audio, but only within the current session and reset epoch.
    const bool session = prepared && !resetPending && o.frames > 0;
    const bool integratedShown = session && !o.integratedFull && o.integratedReady && o.integratedValid;
    juce::String integratedStatus;
    if (!prepared) integratedStatus = u("停止");
    else if (resetPending) integratedStatus = u("正在复位");
    else if (o.integratedFull) integratedStatus = "FULL · RESET";
    else if (!session || !o.integratedReady) integratedStatus = live && session ? warming("400 ms") : u("等待音频");
    else if (!o.integratedValid) integratedStatus = u("信号异常");
    else if (!live) integratedStatus = "HOLD";
    else if (std::isinf(o.integratedLufs)) integratedStatus = u("低于门限");
    paintReading(g, boxes[2], "I", u("自复位"), o.integratedLufs, integratedShown, integratedStatus);
}
juce::String LoudnessEditor::screenshot(const juce::File& file) {
    refresh(); file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create loudness screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 2), *stream) ? juce::String() : "Cannot write loudness screenshot.";
}
}
