#include "LoudnessEditor.h"
#include <cmath>

namespace aura {
namespace { juce::String u(const char* value) { return juce::String::fromUTF8(value); } }
LoudnessEditor::LoudnessEditor(LoudnessProcessor& owner) : AudioProcessorEditor(owner), effect(owner) {
    setLookAndFeel(&theme);
    setName(u("响度仪表"));
    addAndMakeVisible(resetButton);
    resetButton.setComponentID("loudnessReset");
    resetButton.setButtonText(u("重新测量"));
    resetButton.setTooltip(u("清空三个响度读数，从下一段音频重新累计。播放音量保持不变。"));
    resetButton.onClick = [this] {
        effect.requestMeasurementReset(); // Audio applies it at the next block; never reset the effect from here.
        clearReading(); resetPending = true; timerCallback();
    };
    setSize(924, 338);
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
void LoudnessEditor::timerCallback() {
    refresh();
    const auto next = readings();
    const auto boxes = screens();
    for (size_t i = 0; i < next.size(); ++i)
        if (shown[i].changed(next[i])) repaint(boxes[i]);
}
void LoudnessEditor::resized() {
    const auto last = screens().back();
    resetButton.setBounds(last.getRight() - 116, last.getBottom() + 11, 116, 34);
}
std::array<juce::Rectangle<int>, 3> LoudnessEditor::screens() const {
    const auto available = getLocalBounds().withSizeKeepingCentre(
        juce::jmin(1248, getWidth() - 88), juce::jmin(234, getHeight() - 132)).translated(0, 10);
    const int gap = getWidth() >= 884 ? 18 : 12;
    const int width = (available.getWidth() - 2 * gap) / 3;
    const auto first = available.withWidth(width);
    return {first, first.translated(width + gap, 0), first.translated(2 * (width + gap), 0)};
}
namespace {
constexpr int cells = 60;
int pitchFor(juce::Rectangle<int> box) { return juce::jmax(3, (box.getWidth() - 24) / cells); }
juce::Rectangle<int> barFor(juce::Rectangle<int> box) {
    const int width = pitchFor(box) * cells;
    return {box.getCentreX() - width / 2, box.getCentreY() + 12, width, 12};
}
void paintScale(juce::Graphics& g, juce::Rectangle<int> box, const juce::String& title) {
    const auto light = hifi::accent;
    hifi::screenLabel(g, title, {box.getX() + 15, box.getY() + 14, box.getWidth() - 30, 18}, 12, light.withAlpha(.7f));
    hifi::screenLabel(g, "LUFS", {box.getRight() - 58, box.getCentreY() - 21, 48, 20}, 14, light);
    const auto bar = barFor(box);
    const int pitch = pitchFor(box);
    g.setColour(light.withAlpha(.06f));
    for (int i = 0; i < cells; ++i)
        g.fillRect(bar.getX() + i * pitch, bar.getY(), pitch - 1, bar.getHeight());
    for (int i = 0; i <= 4; ++i) {
        const int tx = bar.getX() + i * 15 * pitch - (i == 4 ? 1 : 0);
        hifi::screenLine(g, tx + .5f, float(bar.getBottom() + 3), tx + .5f, float(bar.getBottom() + 7), light.withAlpha(.45f));
        const juce::String mark(-60 + i * 15);
        hifi::screenLabel(g, mark, {tx - mark.length() * 3, bar.getBottom() + 10, 36, 14}, 10, light.withAlpha(.7f));
    }
}
}
LoudnessEditor::Reading LoudnessEditor::reading(double lufs, bool show, const juce::String& status) {
    // Exact zero energy is -inf. A finite value outside the two-digit readout
    // stays a valid measurement, expressed as a bound rather than silence.
    juce::String text("--.-");
    if (show && std::isfinite(lufs)) {
        const double tenths = std::round(lufs * 10);
        text = tenths < -999 ? juce::String("<-99.9") : tenths > 999 ? juce::String(">99.9")
            : juce::String(tenths == 0 ? 0.0 : tenths / 10, 1);
    }
    else if (show && std::isinf(lufs) && lufs < 0) text = u("-∞");
    const int lit = show && std::isfinite(lufs)
        ? int(juce::jlimit(0.0, double(cells), std::floor(lufs + 60.0))) : 0;
    return {text, status, lit};
}
std::array<LoudnessEditor::Reading, 3> LoudnessEditor::readings() const {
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
    const auto momentary = reading(o.momentaryLufs, live && o.momentaryReady && o.momentaryValid,
        windowStatus("400 ms", o.momentaryReady, o.momentaryValid));
    const auto shortTerm = reading(o.shortTermLufs, live && o.shortTermReady && o.shortTermValid,
        windowStatus("3 s", o.shortTermReady, o.shortTermValid));
    // I may hold its last value without recent audio, but only within the current session and reset epoch.
    const bool session = prepared && !resetPending && o.frames > 0;
    const bool integratedShown = session && !o.integratedFull && o.integratedReady && o.integratedValid;
    juce::String integratedStatus;
    if (!prepared) integratedStatus = u("停止");
    else if (resetPending) integratedStatus = u("正在复位");
    else if (o.integratedFull) integratedStatus = u("已满 · 请重新测量");
    else if (!session || !o.integratedReady) integratedStatus = live && session ? warming("400 ms") : u("等待音频");
    else if (!o.integratedValid) integratedStatus = u("信号异常");
    else if (!live) integratedStatus = u("保持上次读数");
    else if (std::isinf(o.integratedLufs)) integratedStatus = u("低于门限");
    return {momentary, shortTerm, reading(o.integratedLufs, integratedShown, integratedStatus)};
}
void LoudnessEditor::paintReading(juce::Graphics& g, juce::Rectangle<int> box, const Reading& value) {
    const auto light = hifi::accent;
    const int x = box.getX() + 14, inner = box.getWidth() - 28;
    const auto size = juce::jlimit(29.f, 54.f, float(inner - 54) / 3.8f);
    hifi::screenLabel(g, value.text, {x, box.getCentreY() - 62, inner - 52, 65}, size, light);
    if (value.lit > 0) {
        const auto bar = barFor(box);
        const int pitch = pitchFor(box);
        juce::ColourGradient leds(juce::Colour(0xff75c7be), float(bar.getX()), 0,
            juce::Colour(0xfff3ba77), float(bar.getRight()), 0, false);
        leds.addColour(.67, juce::Colour(0xffb1e0bb));
        g.setColour(light.withAlpha(.06f));
        g.fillRect(bar.withWidth(value.lit * pitch - 1).expanded(2));
        g.setGradientFill(leds);
        for (int i = 0; i < value.lit; ++i)
            g.fillRect(bar.getX() + i * pitch, bar.getY(), pitch - 1, bar.getHeight());
    }
    if (value.status.isNotEmpty())
        hifi::screenLabel(g, value.status, {x, box.getBottom() - 34, inner, 18}, 13, light);
}
void LoudnessEditor::paint(juce::Graphics& g) {
    refresh(); // A rapid prepare/reset must not repaint the previous playback's reading.
    const auto boxes = screens();
    fascia.paint(g, getLocalBounds(), true, [&](juce::Graphics& metal) {
        hifi::machineShell(metal, getLocalBounds(), hifi::MachineFinish::aluminium, float(getHeight()));
        // Engraved legend: dark cut with the lower wall catching the upper-left light.
        auto engrave = [&](const juce::String& value, juce::Rectangle<int> area, float size, bool bold,
                           float kerning, juce::Justification justification) {
            auto font = juce::Font(juce::FontOptions(size)).withExtraKerningFactor(kerning);
            metal.setFont(bold ? font.boldened() : font);
            metal.setColour(juce::Colours::white.withAlpha(.45f)); metal.drawText(value, area.translated(0, 1), justification);
            metal.setColour(juce::Colour(0xff252a29)); metal.drawText(value, area, justification);
        };
        const int left = boxes.front().getX(), right = boxes.back().getRight(), top = boxes.front().getY();
        engrave(u("响度仪表"), {left, top - 60, 290, 29}, 22, false, 0, juce::Justification::centredLeft);
        engrave(u("YourRack  /  立体声"), {right - 220, top - 58, 220, 22}, 11, true, .1f, juce::Justification::centredRight);
        const juce::String legends[] = {u("瞬时响度"), u("短期响度"), u("综合响度")};
        for (int i = 0; i < 3; ++i)
            engrave(legends[i], {boxes[size_t(i)].getX() + 2, top - 24, 180, 18}, 14, false, .05f, juce::Justification::centredLeft);
        engrave(u("只测量响度，播放音量保持不变。"),
                {left, boxes.front().getBottom() + 18, right - left - 130, 20}, 12, false, 0,
                juce::Justification::centredLeft);
        for (const auto& box : boxes) {
            // Milled pocket: the upper wall faces away from the light, the lower wall towards it.
            const auto cut = box.toFloat().expanded(3);
            juce::ColourGradient wall(juce::Colour(0xff7b8287), 0, cut.getY(), juce::Colour(0xffeef1f2), 0, cut.getBottom(), false);
            wall.addColour(.5, juce::Colour(0xffa9b1b6));
            metal.setGradientFill(wall); metal.fillRoundedRectangle(cut, 8.5f);
            hifi::lacquerGlass(metal, box.toFloat(), 6);
        }
        paintScale(metal, boxes[0], "M  400 ms");
        paintScale(metal, boxes[1], "S  3 s");
        paintScale(metal, boxes[2], u("I  自开始测量"));
    });
    const auto current = readings();
    for (size_t i = 0; i < current.size(); ++i) {
        if (!g.clipRegionIntersects(boxes[i])) continue;
        shown[i].painted(current[i]);
        paintReading(g, boxes[i], current[i]);
    }
}
juce::String LoudnessEditor::screenshot(const juce::File& file) {
    refresh(); file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create loudness screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 2), *stream) ? juce::String() : "Cannot write loudness screenshot.";
}
}
