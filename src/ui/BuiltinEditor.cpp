#include "BuiltinEditor.h"
#include "SignalMeterStyle.h"
#if defined(AURA_DYNAMIC_EQ_EDITOR)
#include "DynamicEqEditor.h"
#endif
#include "ParametricEqEditor.h"
#include "CrossfeedEditor.h"
#include "ChannelAlignmentEditor.h"
#include "LoudnessEditor.h"
#include "MidSideEditor.h"
#include "ParameterText.h"
#include "audio/Processors.h"
#include "audio/ColorProcessor.h"
#include "audio/SpectralProcessor.h"
#include "audio/PeakLimiterProcessor.h"
#include "audio/CompressorProcessor.h"
#include "audio/IntuitiveProcessor.h"
#include "IntuitiveEditor.h"
#include "audio/QShelfProcessor.h"
#include "audio/BandLimitProcessor.h"
#include "BandLimitEditor.h"
#include "audio/StereoFieldProcessor.h"
#include "audio/StereoFieldProfile.h"
#include <cmath>
#include <complex>

namespace aura
{
namespace
{
// Mounting ears reach up to 38px. Dark engraved text belongs on the light face.
constexpr int spectralFaceInset = 40;
juce::String u(const char* s) { return juce::String::fromUTF8(s); }
float plain(juce::AudioProcessor& processor, const juce::String& id)
{
    for (auto* parameter : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == id)
            return ranged->convertFrom0to1(ranged->getValue());
    return 0;
}
void writePlain(juce::AudioProcessor& processor, const juce::String& id, float value)
{
    for (auto* parameter : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == id)
        {
            ranged->beginChangeGesture(); ranged->setValueNotifyingHost(ranged->convertTo0to1(value)); ranged->endChangeGesture();
            return;
        }
}
bool writeListeningMode(juce::AudioProcessor& processor, float mix, float delta)
{
    if (auto* spectral = dynamic_cast<SpectralProcessor*>(&processor))
    {
        const SpectralProcessor::ScopedParameterGroup group(*spectral);
        if (!group) return false;
        writePlain(processor, "mix", mix);
        writePlain(processor, "delta", delta);
    }
    else writePlain(processor, "mix", mix);
    return true;
}
juce::String shortName(juce::RangedAudioParameter& parameter)
{
    const auto id = parameter.getParameterID();
    if (id == "selectivity") return "Selectivity / dB";
    if (id == "lowHz") return "Low / Hz";
    if (id == "highHz") return "High / Hz";
    if (id == "thresholdDb") return "Threshold / dB";
    if (id == "attackMs") return "Attack / ms";
    if (id == "releaseMs") return "Release / ms";
    if (id == "kneeDb") return "Knee / dB";
    if (id == "makeupDb") return "Makeup / dB";
    if (id == "detectorHighpassHz") return u("检测高通 / Hz");
    if (id == "frequencyBias") return "Bias / dB per oct";
    if (id == "focusHz") return "Focus / Hz";
    if (id == "focusWidthOct") return "Width / oct";
    if (id == "focusGainDb") return "Sensitivity / dB";
    return parameter.getName(40);
}
juce::String spectralName(const juce::String& id, const juce::String& fallback)
{
if (id == "depth") return u("削减深度");
if (id == "maxCut") return u("最大削减 / dB");
if (id == "selectivity") return u("选择性 / dB");
if (id == "attack") return u("起音 / ms");
if (id == "release") return u("释放 / ms");
if (id == "lowHz") return u("低限 / Hz");
if (id == "highHz") return u("高限 / Hz");
if (id == "mix") return u("干湿比例");
if (id == "frequencyBias") return u("倾向 / dB/oct");
if (id == "focusHz") return u("中心 / Hz");
if (id == "focusWidthOct") return u("宽度 / oct");
if (id == "focusGainDb") return u("敏感度 / dB");
if (id == "protectLowHz") return u("保护低限 / Hz");
if (id == "protectHighHz") return u("保护高限 / Hz");
if (id == "stereoLink") return u("立体声联动 / %");
return fallback;
}
juce::String colourName(const juce::String& id, const juce::String& fallback)
{
    if (id == "drive") return u("染色力度 / dB");
    if (id == "bias") return u("半波偏置");
    if (id == "mix") return u("染色比例 / 0–1");
    if (id == "trim") return u("输出微调 / dB");
    return fallback;
}
juce::String compressorName(const juce::String& id, const juce::String& fallback)
{
    if (id == "thresholdDb") return u("阈值 / dBFS");
    if (id == "ratio") return u("比例 / x:1");
    if (id == "attackMs") return u("起音 / ms");
    if (id == "releaseMs") return u("释放 / ms");
    if (id == "kneeDb") return u("软拐点 / dB");
    if (id == "makeupDb") return u("手动补偿 / dB");
    if (id == "mix") return u("干湿比例 / 0–1");
    if (id == "detectorHighpassHz") return u("检测高通 / Hz");
    return fallback;
}
// Basic machines (Builtin Trim / Warmth / High-pass). The kind follows the Builtin DSP's own branch
// order: any type other than "Trim" or "Warmth" is the one-pole high-pass.
enum class BasicKind { none, trim, warmth, highPass };
BasicKind basicKindOf(juce::AudioProcessor& processor)
{
    auto* basic = dynamic_cast<Builtin*>(&processor);
    if (basic == nullptr) return BasicKind::none;
    return basic->type == "Trim" ? BasicKind::trim : basic->type == "Warmth" ? BasicKind::warmth : BasicKind::highPass;
}
struct BasicFace { const char* title; const char* model; const char* operation; const char* control; const char* unit; };
BasicFace basicFace(BasicKind kind)
{
    if (kind == BasicKind::trim) return {"音量", "TRIM", "两声道同等增益", "增益", "dB"};
    if (kind == BasicKind::warmth) return {"温暖染色", "WARMTH", "对称饱和", "驱动倍数", "×"};
    return {"低频清理", "HIGH-PASS", "一阶高通 · 6 dB/oct", "截止频率", "Hz"};
}
juce::String basicControl(BasicKind kind) { const auto face = basicFace(kind); return u(face.control) + " / " + u(face.unit); }
juce::Colour basicInk(BasicKind kind) { return juce::Colour(kind == BasicKind::warmth ? 0xff352c22u : 0xff24282bu); }
// Engraved legend on a light machined plate: dark cut, faint lit lower wall, no glow.
void engrave(juce::Graphics& g, const juce::String& text, juce::Rectangle<float> box, const juce::Font& font,
             juce::Colour ink, juce::Justification justification)
{
    g.setFont(font);
    g.setColour(juce::Colours::white.withAlpha(.38f)); g.drawText(text, box.translated(0.0f, .75f), justification, false);
    g.setColour(ink); g.drawText(text, box, justification, false);
}
// Dial range ends, formatted from the parameter's own range rather than restated constants.
juce::String rangeLegend(BasicKind kind, float value)
{
    if (kind == BasicKind::warmth) return u("×") + juce::String(juce::roundToInt(value));
    if (kind == BasicKind::highPass && value >= 1000.0f)
        return juce::String(value / 1000.0f, 1).trimCharactersAtEnd("0").trimCharactersAtEnd(".") + "k";
    if (kind == BasicKind::trim && value != 0.0f)
        return (value > 0.0f ? juce::String("+") : u("−")) + juce::String(juce::roundToInt(std::abs(value)));
    return juce::String(juce::roundToInt(value));
}
// Basic machine faceplate, baked once into the cached 2x fascia image. One full-height machined plate
// per kind (aluminium / champagne / bead-blasted pewter), dark engraved legends and glass behind the
// slider's numeric text box. Dial and readout are the attached slider's layout in editor coordinates.
void basicFascia(juce::Graphics& g, juce::Rectangle<int> plate, BasicKind kind, const juce::AudioParameterFloat* amount,
                 juce::Rectangle<int> dial, juce::Rectangle<int> readout)
{
    hifi::machineShell(g, plate, kind == BasicKind::warmth ? hifi::MachineFinish::champagne
        : kind == BasicKind::highPass ? hifi::MachineFinish::pewter : hifi::MachineFinish::aluminium, float(plate.getHeight()));
    const auto face = basicFace(kind);
    const auto ink = basicInk(kind), quiet = ink.withAlpha(.82f);
    const float ear = juce::jlimit(30.0f, 38.0f, float(plate.getWidth()) * .03f); // machineShell's mounting ear
    const auto text = plate.toFloat().reduced(ear + 18.0f, 0.0f);
    const float x = text.getX(), right = text.getRight(), top = float(plate.getY());
    const bool compact = plate.getHeight() <= 280;
    const float seam = kind == BasicKind::highPass ? 232.f : float(dial.getX()) - 18.f;
    const float headingWidth = compact ? juce::jmax(80.f,juce::jmin(kind == BasicKind::highPass ? 150.f : 242.f,seam-x-18.f)) : text.getWidth();
    const juce::Font legend(juce::FontOptions(10.0f));
    engrave(g, "YourRack", {x, top + 28.0f, 140.0f, 14.0f}, juce::Font(juce::FontOptions(11.0f)).boldened().withExtraKerningFactor(.32f),
        ink, juce::Justification::centredLeft);
    engrave(g, face.model, compact ? juce::Rectangle<float>(x,top+172.f,headingWidth,14.f)
        : juce::Rectangle<float>(right-180.f,top+28.f,180.f,14.f),legend.boldened().withExtraKerningFactor(.22f),
        ink,compact ? juce::Justification::centredLeft : juce::Justification::centredRight);
    engrave(g, u(face.title), {x - 1.0f, top + 50.0f, headingWidth, 34.0f}, juce::Font(juce::FontOptions(26.0f)),
        ink, juce::Justification::centredLeft);
    engrave(g, u(face.operation), {x, top + 88.0f, compact ? headingWidth : text.getWidth() - 100.0f, 14.0f}, legend, quiet, juce::Justification::centredLeft);
    engrave(g, "STEREO", {compact ? x : right - 100.f, top + (compact ? 126.f : 88.f), 100.0f, 14.0f}, juce::Font(juce::FontOptions(9.0f)).withExtraKerningFactor(.25f),
        quiet, juce::Justification::centredRight);
    // Cut line under the legends: shadowed upper wall, lit lower wall.
    if (compact)
    {
        g.setColour(juce::Colours::black.withAlpha(.22f)); g.fillRect(seam,top+60.f,1.f,float(plate.getHeight())-88.f);
        g.setColour(juce::Colours::white.withAlpha(.40f)); g.fillRect(seam+1.f,top+60.f,1.f,float(plate.getHeight())-88.f);
    }
    else
    {
        g.setColour(juce::Colours::black.withAlpha(.22f)); g.fillRect(x,top+118.f,text.getWidth(),1.f);
        g.setColour(juce::Colours::white.withAlpha(.40f)); g.fillRect(x,top+119.f,text.getWidth(),1.f);
    }
    if (!dial.isEmpty())
    {
        const auto bounds = dial.toFloat();
        const auto centre = bounds.getCentre();
        // Match the attached hifi rotary renderer's radius. The dark engraving
        // stays visible around its fine illuminated marks on a light plate.
        const float radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * .33f;
        auto point = [&](float angle, float reach)
        { return juce::Point<float>(centre.x + reach * std::sin(angle), centre.y - reach * std::cos(angle)); };
        juce::Path scale;
        scale.addCentredArc(centre.x, centre.y, radius + 3.0f, radius + 3.0f, 0,
            juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        g.setColour(ink.withAlpha(.68f)); g.strokePath(scale, juce::PathStrokeType(2.0f));
        for (int i = 0; i <= 16; ++i)
        {
            const float angle = juce::MathConstants<float>::pi * (1.25f + 1.5f * float(i) / 16.0f);
            g.drawLine({point(angle, radius + 5.0f), point(angle, radius + (i % 4 ? 7.0f : 9.0f))}, i % 4 ? 1.6f : 2.0f);
        }
        // Soft contact shadow under the knob, thrown away from the upper-left light.
        const auto cast = centre.translated(2.0f, 3.0f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.20f), cast.x, cast.y,
            juce::Colours::transparentBlack, cast.x + radius * 1.12f, cast.y, true));
        g.fillEllipse(juce::Rectangle<float>(radius * 2.24f, radius * 2.24f).withCentre(cast));
        if (amount != nullptr)
            for (const bool high : {false, true})
            {
                // Range ends engraved just outside the rotary stops (1.25 pi / 2.75 pi, as set on the slider).
                const float angle = juce::MathConstants<float>::pi * (high ? 2.75f : 1.25f), reach = radius + 11.0f;
                const juce::Point<float> stop(centre.x + reach * std::sin(angle), centre.y - reach * std::cos(angle));
                engrave(g, rangeLegend(kind, high ? amount->range.end : amount->range.start),
                    high ? juce::Rectangle<float>(stop.x + 4.0f, stop.y - 7.0f, 48.0f, 14.0f)
                         : juce::Rectangle<float>(stop.x - 52.0f, stop.y - 7.0f, 48.0f, 14.0f),
                    legend, quiet, high ? juce::Justification::centredLeft : juce::Justification::centredRight);
            }
    }
    if (!readout.isEmpty())
        hifi::lacquerGlass(g, readout.toFloat().expanded(5.0f, 3.0f), 3.0f);
}
// The spectral machine's static metalwork is baked at 2x. Display observations
// and the attached sliders remain live; mounting parts never indicate signal.
void spectralFascia(juce::Graphics& g, juce::Rectangle<int> plate,
                    const std::vector<std::pair<juce::Rectangle<int>, juce::Rectangle<int>>>& controls)
{
    hifi::machineShell(g, plate, hifi::MachineFinish::pewter, float(plate.getHeight()));
    const juce::Colour ink(0xff323b3b);
    for (const auto& [dial, readout] : controls)
    {
        if (dial.isEmpty())
        {
            hifi::lacquerGlass(g, readout.toFloat().expanded(3, 0), 3);
            continue;
        }
        const auto centre = dial.toFloat().getCentre();
        const float radius = juce::jmin(float(dial.getWidth()), float(dial.getHeight())) * .33f;
        const auto ring = juce::Rectangle<float>(radius * 2.24f, radius * 2.24f).withCentre(centre);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.24f), centre.x, centre.y + 3,
            juce::Colours::transparentBlack, centre.x + radius * 1.3f, centre.y + 3, true));
        g.fillEllipse(ring.expanded(radius * .12f).translated(1.5f, 3));
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xffe1e4df), ring.getX(), ring.getY(),
            juce::Colour(0xff656e6b), ring.getRight(), ring.getBottom(), false));
        g.fillEllipse(ring);
        g.setColour(ink.withAlpha(.58f)); g.drawEllipse(ring.reduced(.5f), .8f);
        for (int i = 0; i <= 16; ++i)
        {
            const float angle = juce::MathConstants<float>::pi * (1.25f + 1.5f * float(i) / 16);
            auto point = [&](float reach) { return juce::Point<float>(centre.x + reach * std::sin(angle),
                centre.y - reach * std::cos(angle)); };
            g.setColour(ink.withAlpha(i % 4 ? .44f : .75f));
            g.drawLine({point(radius + 7), point(radius + (i % 4 ? 10 : 13))}, i % 4 ? .8f : 1.2f);
        }
        hifi::lacquerGlass(g, readout.toFloat().expanded(5, 3), 3);
    }
}
// Harmonic Color fascia skin, baked once into the cached fascia image. Static materials and engraving
// only: stage marks follow each knob's parameter ID and never indicate signal state. Escutcheon centre
// geometry comes from the same attached Slider layout as the interactive controls.
struct ColourColumn { int stage; juce::Rectangle<int> bounds, dial, readout; };
void colourFascia(juce::Graphics& g, juce::Rectangle<int> plate, const std::vector<ColourColumn>& columns,
                  juce::Rectangle<int> rms, int auditionTop)
{
    const juce::Colour copperHi(0xff7c5a40), copperLo(0xff33231a), pewterHi(0xff76786f), pewterLo(0xff2c2e2b);
    const float controlTop = columns.empty() ? 100.f : float(columns.front().bounds.getY());
    const auto body = plate.toFloat().reduced(8.0f).withTop(controlTop - 10.f);
    const float left = float(plate.getX() + 22), span = float(plate.getWidth() - 44);
    {
        // Satin graphite paint: fixed-seed short brushing strokes and one soft upper-left lift.
        juce::Graphics::ScopedSaveState saved(g);
        juce::Path clip; clip.addRoundedRectangle(body, 6.0f); g.reduceClipRegion(clip);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff1e1f1d), 0, body.getY(),
            juce::Colour(0xff121312), 0, body.getBottom(), false));
        g.fillRect(body);
        juce::Random grain(0x434f4c52);
        for (int i = 0; i < 2600; ++i)
        {
            const float x = body.getX() + grain.nextFloat() * body.getWidth();
            const float y = body.getY() + grain.nextFloat() * body.getHeight();
            const bool lit = grain.nextBool();
            g.setColour((lit ? juce::Colours::white : juce::Colours::black).withAlpha(lit ? .018f : .05f));
            g.fillRect(x, y, 30.0f + grain.nextFloat() * 190.0f, .5f);
        }
        g.setGradientFill(juce::ColourGradient(juce::Colours::white.withAlpha(.05f), body.getX() + 140, body.getY(),
            juce::Colours::white.withAlpha(0.0f), body.getX() + 620, body.getBottom(), true));
        g.fillRect(body);
    }
    // Copper inlay closes the glass header; machined seams part the control, level and audition bays.
    g.setColour(copperLo); g.fillRect(left, controlTop - 5.f, span, 1.5f);
    g.setColour(copperHi.withAlpha(.6f)); g.fillRect(left, controlTop - 5.f, span, .5f);
    for (const float y : {float(rms.getY() - 4), float(auditionTop - 6)})
    {
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.fillRect(left, y, span, 1.0f);
        g.setColour(juce::Colours::white.withAlpha(.06f)); g.fillRect(left, y + 1.0f, span, .5f);
    }
    // One raised lacquer plate per stage run: warm smoked copper shapes the curve, cool graphite
    // blends and trims. The engraved legend and chevron state order of operation only.
    g.setFont(juce::Font(juce::FontOptions(10.0f)));
    int previous = 0;
    for (size_t a = 0; a < columns.size();)
    {
        size_t b = a;
        while (b + 1 < columns.size() && columns[b + 1].stage == columns[a].stage) ++b;
        const int stage = columns[a].stage;
        const auto run = columns[a].bounds.getUnion(columns[b].bounds).toFloat();
        a = b + 1;
        if (stage != 0)
        {
            const juce::Rectangle<float> face(run.getX() + 3, run.getY() - 2, run.getWidth() - 6, run.getHeight() + 4);
            g.setColour(juce::Colours::black.withAlpha(.45f)); g.fillRoundedRectangle(face.translated(0, 1.5f), 4.0f);
            g.setGradientFill(juce::ColourGradient(juce::Colour(stage == 1 ? 0xff241d18 : 0xff1c1f1f), 0, face.getY(),
                juce::Colour(stage == 1 ? 0xff16120f : 0xff121414), 0, face.getBottom(), false));
            g.fillRoundedRectangle(face, 4.0f);
            g.setColour(juce::Colours::white.withAlpha(.07f)); g.fillRect(face.getX() + 4, face.getY(), face.getWidth() - 8, .5f);
            g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawRoundedRectangle(face, 4.0f, .6f);
            const juce::Rectangle<float> legend(face.getX() + 6, face.getY() - 14, 110, 14);
            const auto text = stage == 1 ? u("I  非线性曲线") : u("II  叠加 · 输出");
            g.setColour(juce::Colours::black.withAlpha(.7f)); g.drawText(text, legend.translated(0, 1), juce::Justification::centredLeft, false);
            g.setColour(hifi::muted.withAlpha(.75f)); g.drawText(text, legend, juce::Justification::centredLeft, false);
            const float rule = legend.getRight() + 4, ruleY = legend.getCentreY();
            g.setColour(juce::Colours::black.withAlpha(.55f)); g.fillRect(rule, ruleY, face.getRight() - 6 - rule, 1.0f);
            g.setColour((stage == 1 ? copperHi : pewterHi).withAlpha(.25f)); g.fillRect(rule, ruleY + 1, face.getRight() - 6 - rule, .5f);
        }
        if (previous == 1 && stage == 2)
        {
            const float x = run.getX(), y = run.getY() - 11;
            juce::Path flow; flow.startNewSubPath(x - 2.5f, y - 4); flow.lineTo(x + 1.5f, y); flow.lineTo(x - 2.5f, y + 4);
            g.setColour(hifi::muted.withAlpha(.55f)); g.strokePath(flow, juce::PathStrokeType(1.0f));
        }
        previous = stage;
    }
    for (const auto& column : columns)
    {
        const auto stage = column.stage;
        const auto hi = stage == 1 ? copperHi : pewterHi, lo = stage == 1 ? copperLo : pewterLo;
        const float cx = float(column.dial.getCentreX()), cy = float(column.dial.getCentreY()), r = 46.0f;
        // Black-glass recess behind the existing numeric text box.
        const auto window = column.readout.toFloat().expanded(8.f, 10.f);
        g.setColour(juce::Colour(0xff0a0b0b)); g.fillRoundedRectangle(window, 3.0f);
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.6f), 0, window.getY(),
            juce::Colours::transparentBlack, 0, window.getY() + 7, false));
        g.fillRoundedRectangle(window, 3.0f);
        g.setColour(juce::Colours::white.withAlpha(.022f)); g.fillRect(window.reduced(3.0f).withHeight(window.getHeight() * .4f));
        g.setColour(juce::Colours::white.withAlpha(.07f)); g.fillRect(window.getX() + 3, window.getBottom(), window.getWidth() - 6, .5f);
        // Turned escutcheon seated under the dark cap, D-cut where it meets the window.
        juce::Graphics::ScopedSaveState saved(g);
        g.reduceClipRegion(juce::Rectangle<float>(cx - r - 3, cy - r - 3, 2 * r + 6, window.getY() - cy + r).toNearestInt());
        const juce::Rectangle<float> disc(cx - r, cy - r, 2 * r, 2 * r);
        g.setColour(juce::Colours::black.withAlpha(.55f)); g.fillEllipse(disc.expanded(1.0f).translated(0, 1.5f));
        g.setGradientFill(juce::ColourGradient(hi, disc.getX(), disc.getY(), lo, disc.getRight(), disc.getBottom(), false));
        g.fillEllipse(disc);
        for (float ring = 33.0f; ring < r - 1; ring += 1.5f)
        {
            g.setColour((int(ring * 2) % 2 == 0 ? juce::Colours::white : juce::Colours::black).withAlpha(.035f));
            g.drawEllipse(cx - ring, cy - ring, 2 * ring, 2 * ring, .5f);
        }
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.drawEllipse(disc.reduced(r - 33), 1.2f);
        g.setColour(hi.withAlpha(.35f)); g.drawEllipse(disc.reduced(r - 34).translated(0, .6f), .5f);
        g.setColour(juce::Colour(0xff0d0d0c)); g.fillEllipse(disc.reduced(r - 32));
        juce::Path lip; lip.addCentredArc(cx, cy, r - .6f, r - .6f, 0, -2.3f, -.2f, true);
        g.setColour(juce::Colours::white.withAlpha(.16f)); g.strokePath(lip, juce::PathStrokeType(.8f));
        g.setColour(juce::Colours::black.withAlpha(.6f)); g.fillRect(cx - r, window.getY() - 4, 2 * r, 1.0f);
    }

}
// Editor conveniences only. Mix/Delta remain the user's current audition route.
constexpr std::array<const char*, 11> spectralStartIds{
    "depth", "maxCut", "selectivity", "attack", "release", "lowHz", "highHz",
    "frequencyBias", "focusHz", "focusWidthOct", "focusGainDb"};
std::array<float, 11> spectralStartValues(juce::AudioProcessor& owner, int setting)
{
    std::array<float, 11> values{};
    if (setting == 1)
    {
        for (size_t i = 0; i < values.size(); ++i)
            for (auto* parameter : owner.getParameters())
                if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
                    ranged && ranged->getParameterID() == spectralStartIds[i])
                    values[i] = ranged->convertFrom0to1(ranged->getDefaultValue());
        return values;
    }
    const bool bass = static_cast<SpectralProcessor&>(owner).mode() == SpectralProcessor::AnalysisMode::bassLong;
    if (setting == 2)
        return {.25f, 2, 12, bass ? 30.0f : 20.0f, bass ? 300.0f : 250.0f,
            bass ? 30.0f : 200.0f, bass ? 1000.0f : 12000.0f, 0, 1000, 1, 0};
    return {.35f, 4, 10, bass ? 25.0f : 10.0f, bass ? 300.0f : 150.0f,
        bass ? 80.0f : 2000.0f, bass ? 1000.0f : 10000.0f, 0, 1000, 1, 0};
}
juce::String spectralStartName(juce::AudioProcessor& owner, int setting)
{
    if (setting == 1) return u("原厂");
    if (setting == 2) return u("轻度");
    if (setting == 3) return static_cast<SpectralProcessor&>(owner).mode() == SpectralProcessor::AnalysisMode::bassLong
        ? u("80 Hz 起") : u("中高频");
    return u("手动调音");
}

}
class BuiltinEditor::Knob final : public juce::Component
{
public:
    explicit Knob(juce::RangedAudioParameter& parameter, bool spectralLabels = false, bool colourLabels = false,
                  BasicKind basicKind = BasicKind::none, bool compressorLabels = false, bool outputTrim = false)
        : title(basicKind != BasicKind::none ? basicControl(basicKind)
              : spectralLabels ? spectralName(parameter.getParameterID(), shortName(parameter))
              : colourLabels ? colourName(parameter.getParameterID(), shortName(parameter))
              : compressorLabels ? compressorName(parameter.getParameterID(), shortName(parameter)) : shortName(parameter)),
          basic(basicKind), spectralPlate(spectralLabels), spectralRow(spectralLabels
              && parameter.getParameterID() != "depth" && parameter.getParameterID() != "maxCut" && parameter.getParameterID() != "selectivity")
    {
        setComponentID("knob:" + parameter.getParameterID());
        const auto meterId = parameter.getParameterID();
        if (basicKind == BasicKind::trim || meterId == "trim" || meterId == "makeupDb" || meterId == "gain"
            || outputTrim)
            hifi::installSignalMeter(slider);
        slider.setComponentID(parameter.getParameterID()); slider.setTitle(spectralLabels ? title : parameter.getName(128));
        slider.setTooltip(parameter.getName(128) + u(" · 双击恢复默认值"));
        if (spectralLabels && (parameter.getParameterID() == "attack" || parameter.getParameterID() == "release"))
            slider.setTooltip(u("频谱削减包络的时间常数，按分析步长更新；不是整机延迟或精确的声音响应时间。短窗和标准窗的更新步长不同。 · 双击恢复默认值"));
        if (spectralLabels && parameter.getParameterID() == "lowHz")
            slider.setTooltip(u("目标低限；实际检测中心从面板亮段起点开始，受分析间距限制。调低此值不会增加窗口分辨率。 · 双击恢复默认值"));
        if (colourLabels)
        {
            slider.setTitle(title);
            const auto id = parameter.getParameterID();
            if (id == "drive") slider.setTooltip(u("改变非线性曲线的推动强度，影响染色方式；不是输出音量。可用染色比例控制叠加量。 · 双击恢复默认值"));
            if (id == "bias") slider.setTooltip(u("0 时曲线对称；正负偏置改变正负半波的非对称染色，不是声像或音量。 · 双击恢复默认值"));
            if (id == "mix") slider.setTooltip(u("0–1，不是百分比。将去直流后的非线性残差叠加到延迟对齐的原声；不是普通干湿交叉淡化。0 保留原声、处理延迟与输出微调。 · 双击恢复默认值"));
            if (id == "trim") slider.setTooltip(u("本实例最后一级输出增益，可留出余量或应用电平补偿；它也影响染色比例为0时的原声。 · 双击恢复默认值"));
        }
        if (parameter.getParameterID() == "ceilingDb")
            slider.setTooltip(u("本实例输出的采样峰值上限，不是 true peak。建议放在 MASTER 最后插槽；MASTER 增益、后级插件或原声对照仍可能绕过 / 抬高该上限。"));
        if (parameter.getParameterID() == "releaseMs")
            slider.setTooltip(u("压低增益后的释放时间；更短释放会改变波形和听感。固定约 3 ms 前视计入图的 PDC。"));
        if (compressorLabels)
        {
            slider.setTitle(title);
            const auto id = parameter.getParameterID();
            if (id == "thresholdDb") slider.setTooltip(u("左右瞬时峰值中较大者与此阈值比较，单位 dBFS；不是 RMS 或 LUFS。 · 双击恢复默认值"));
            if (id == "ratio") slider.setTooltip(u("阈值之外的静态压缩比例；1 为 1:1，保留已有包络的正常释放。 · 双击恢复默认值"));
            if (id == "attackMs" || id == "releaseMs") slider.setTooltip(u("增益削减的 63.2% 一阶时间常数；不是完整稳定时间、前瞻或整机延迟。本机不增加 PDC。 · 双击恢复默认值"));
            if (id == "kneeDb") slider.setTooltip(u("以阈值为中心的软拐点宽度，0 为硬拐点；不是另一段 EQ。 · 双击恢复默认值"));
            if (id == "makeupDb") slider.setTooltip(u("仅湿声通道的手动补偿，不自动匹配响度。MIX 为0时不改变干声；提升可能过载。 · 双击恢复默认值"));
            if (id == "mix") slider.setTooltip(u("0–1 干湿比例，不是百分数；0 为原声，1 为压缩与手动补偿。检测包络在干声时继续运行，混合变化有20ms平滑。 · 双击恢复默认值"));
            if (id == "detectorHighpassHz") slider.setTooltip(u("OFF 为全频检测；1–300 Hz 一阶高通仅过滤检测支路，不删除节目低频。通常减轻强低频牵动整段压缩；跳变仍可能触发更多削减。实时平滑，双击恢复 OFF。"));
        }
        if (parameter.getParameterID() == "shelfQ")
            slider.setTooltip(u("真实 RBJ Q，不是 shelf slope S。较高 Q 会产生共振、响应过冲和更长衰减；需留出前级余量。"));
        if (spectralLabels && parameter.getParameterID() == "stereoLink")
            slider.setTooltip(u("100% 左右合并检测；0% 两侧各自检测，中间值混合两种削减目标。调整后各侧削减沿起音／释放收敛，可能改变声像；图表显示两侧较大削减。 · 双击恢复100%"));
        if (parameter.getParameterID() == "frequencyBias")
            slider.setTooltip(u("以1kHz为基准，正值更侧重高频共振，负值更侧重低频。每倍频程改变削减目标的权重，受总削减上限约束；不是静态EQ，不直接提升输出。0保持原算法。"));
        if (parameter.getParameterID() == "focusHz")
            slider.setTooltip(u("局部共振关注区中心频率；关注区只调整削减目标权重，不提升音频。超过当前 Nyquist 的频率没有对应 FFT 频点。"));
        if (parameter.getParameterID() == "focusWidthOct")
            slider.setTooltip(u("以倍频程表示的关注区全宽：在中心上下半宽处，敏感度 dB 为中心的一半。不是滤波器 Q，也不是削减截止区间。"));
        if (parameter.getParameterID() == "focusGainDb")
            slider.setTooltip(u("正值加强此区的共振抑制敏感度，负值减弱；0 关闭局部权重。与 Bias 合并后的线性权重限于 0.125–8，最终削减仍受 Maximum cut 限制。不是音频 EQ 增益。"));
        if(bool(slider.getProperties()["auraSignalMeter"]))
            slider.setTooltip(slider.getTooltip() + u(" · 灯环显示本机器输出峰值（dBFS）"));
        slider.setSliderStyle(spectralRow ? juce::Slider::LinearHorizontal : juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTextBoxStyle(spectralRow ? juce::Slider::TextBoxRight : juce::Slider::TextBoxBelow, false, 118, 26);
        slider.setDoubleClickReturnValue(true, parameter.convertFrom0to1(parameter.getDefaultValue()));
        addAndMakeVisible(slider);
        attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        configureParameterText(slider, parameter);
        if (basic == BasicKind::warmth)
            slider.setTooltip(slider.getTooltip() + u(" · 波形示例使用峰值为 −12 dBFS 的正弦波，显示驱动稳定后的输出。"));
        if (basic == BasicKind::trim)
            slider.setTooltip(slider.getTooltip() + u(" · 表针显示目标增益，屏幕显示振幅倍率。0 dB 保持原振幅。"));
        // JUCE's attachment updates the same slider on the message thread for
        // automation, typed values and resets. Keep its meter timer independent.
        if (basic != BasicKind::none)
            slider.onValueChange = [this]
            {
                if (auto* panel = findParentComponentOfClass<BuiltinEditor>())
                    panel->repaint(panel->basicDisplayBounds());
            };
        if (spectralRow) slider.setTooltip(slider.getTooltip().replace(u("双击旋钮"),u("双击推杆")));
        if (spectralPlate)
            for (auto* child : slider.getChildren())
                if (auto* readout = dynamic_cast<juce::Label*>(child))
                {
                    // The parent fascia supplies the glass. Keep this same
                    // editable attached label, without a second box outline.
                    readout->setColour(juce::Label::backgroundColourId, juce::Colours::transparentBlack);
                    readout->setColour(juce::Label::outlineColourId, juce::Colours::transparentBlack);
                }
    }
    void paint(juce::Graphics& g) override
    {
        if (basic != BasicKind::none)
        {
            engrave(g, title, {0.0f, 3.0f, float(getWidth()), 25.0f}, juce::Font(juce::FontOptions(12.0f)).withExtraKerningFactor(.06f),
                basicInk(basic), juce::Justification::centred);
            return;
        }
        if (spectralPlate)
        {
            const int captionX = juce::jmax(4, spectralFaceInset - getX());
            engrave(g, title, spectralRow ? juce::Rectangle<float>(float(captionX), 0, float(getWidth() - captionX - 4), 14)
                : juce::Rectangle<float>(0, 3, float(getWidth()), 25), juce::Font(juce::FontOptions(12)),
                juce::Colour(0xff323b3b), spectralRow ? juce::Justification::centredLeft : juce::Justification::centred);
            return;
        }
        g.setColour(hifi::muted); g.setFont(juce::Font(juce::FontOptions(12)));
        hifi::glowText(g, title, {0, 3, getWidth(), 25}, g.getCurrentFont(), hifi::muted, juce::Justification::centred);
    }
    void resized() override
    {
        if (spectralRow)
        {
            // Style and the original attached Label are created once. A drawer
            // resize must never replace a numeric editor containing a draft.
            slider.setBounds(2, 14, getWidth() - 4, 26);
            return;
        }
        const int width = juce::jmax(1, getWidth() - 16);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, juce::jmin(118, width), 26);
        slider.setBounds(8, 29, width, getHeight() - 33);
    }
    // Attached slider's own layout in the editor's coordinates; read only by the baked basic faceplate.
    void faceGeometry(juce::Rectangle<int>& dial, juce::Rectangle<int>& readout)
    {
        if (auto* methods = dynamic_cast<juce::Slider::LookAndFeelMethods*>(&slider.getLookAndFeel()))
        {
            const auto layout = methods->getSliderLayout(slider);
            const auto origin = getPosition() + slider.getPosition();
            dial = layout.sliderBounds + origin; readout = layout.textBoxBounds + origin;
            if (spectralRow) dial = {};
        }
    }
    void attachShelf(BuiltinEditor& panel)
    {
        // The attachment dispatches host edits on the message thread too.
        slider.onValueChange = [&panel]
        {
            // Point edits and recovery refresh once after the grouped writes.
            if (!panel.writingShelfGroup) panel.refreshShelfPresentation();
        };
    }
private:
    juce::String title;
    BasicKind basic = BasicKind::none;
    bool spectralPlate = false, spectralRow = false;
    MeteredSlider slider;
    std::unique_ptr<juce::SliderParameterAttachment> attachment;
};
// A control surface over the existing LCD. It edits the existing three parameters;
// no duplicate state, analyser or audio-thread work belongs to the editor.
class BuiltinEditor::FocusControl final : public juce::Component, public juce::SettableTooltipClient
{
public:
    explicit FocusControl(BuiltinEditor& editor) : owner(editor)
    {
        setComponentID("spectralFocusPlot");
        setTitle(u("局部敏感度控制点")); setWantsKeyboardFocus(true);
        setTooltip(u("拖动圆点：左右选频率，上下调敏感度；Shift细调。图内滚轮调宽度。方向键调频率/敏感度，[ ]调宽度，Home将敏感度归零。增加敏感度会加强该区域的共振检测，不是音频EQ增益。"));
        for (auto* p : owner.processor.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
                for (int i = 0; i < 3; ++i)
                    if (ranged->getParameterID() == ids[size_t(i)]) controls[size_t(i)] = ranged;
    }
    ~FocusControl() override { endDrag(); }
    bool gestureActive() const noexcept { return dragging; }
    void paint(juce::Graphics& g) override
    {
        g.addTransform(juce::AffineTransform::translation(-float(getX()), -float(getY())));
        owner.paintSpectralFocus(g);
    }
    void mouseDown(const juce::MouseEvent& e) override
    {
        endDrag();
        if (!isVisible() || !isEnabled() || !e.mods.isLeftButtonDown()
            || e.position.getDistanceFrom(point()) > 18 || !complete()) return;
        grabKeyboardFocus();
        dragStart = e.position; startHz = plain(owner.processor, ids[0]);
        startGain = plain(owner.processor, ids[1]); startTop = topHz(); startRate = displayRate();
        fineDrag = e.mods.isShiftDown();
        dragging = true;
        controls[0]->beginChangeGesture(); controls[1]->beginChangeGesture();
        repaint();
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (!dragging) return;
        if (!isVisible() || !isEnabled() || displayRate() != startRate) { endDrag(); return; }
        if (e.mods.isShiftDown() != fineDrag)
        {
            fineDrag = e.mods.isShiftDown(); dragStart = e.position;
            startHz = plain(owner.processor, ids[0]); startGain = plain(owner.processor, ids[1]);
            return; // A precision-mode transition must not rescale an earlier displacement.
        }
        const float scale = fineDrag ? .1f : 1.f;
        const double hz = startHz * std::pow(startTop / 20., double((e.position.x - dragStart.x) * scale / plot().getWidth()));
        // A zero delta after a diagonal move restores that axis. Keep the
        // actual centre at the anchor even if it is above today's Nyquist.
        const float nextHz = controls[0]->convertTo0to1(e.position.x == dragStart.x
            ? startHz : float(juce::jlimit(20., startTop, hz)));
        const float nextGain = controls[1]->convertTo0to1(
            juce::jlimit(-12.f, 12.f, startGain - (e.position.y - dragStart.y) * scale / 6.f));
        const bool moveHz = controls[0]->getValue() != nextHz;
        const bool moveGain = controls[1]->getValue() != nextGain;
        if (!moveHz && !moveGain) return;
        {
            const SpectralProcessor::ScopedParameterGroup group(static_cast<SpectralProcessor&>(owner.processor));
            if (!group) return;
            if (moveHz) controls[0]->setValueNotifyingHost(nextHz);
            if (moveGain) controls[1]->setValueNotifyingHost(nextGain);
        }
        changed();
    }
    void mouseUp(const juce::MouseEvent&) override { endDrag(); }
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override
    {
        if (dragging || !isVisible() || !isEnabled() || !complete()
            || !plot().expanded(12).contains(e.position) || !std::isfinite(wheel.deltaY) || wheel.deltaY == 0) return;
        // JUCE's Windows backend reports one 120-unit notch as 120/512.
        // About a quarter octave per notch; preserve its physical wheel direction.
        const float change = wheel.deltaY * (wheel.isReversed ? -1.f : 1.f) * (e.mods.isShiftDown() ? .1f : 1.f);
        writePlain(owner.processor, ids[2], juce::jlimit(.25f, 4.f, plain(owner.processor, ids[2]) + change));
        changed();
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (!isVisible() || !isEnabled() || !complete() || dragging
            || key.getModifiers().isCtrlDown() || key.getModifiers().isAltDown() || key.getModifiers().isCommandDown()) return false;
        const bool fine = key.getModifiers().isShiftDown();
        const int code = key.getKeyCode();
        if (code == juce::KeyPress::leftKey || code == juce::KeyPress::rightKey)
        {
            const double direction = code == juce::KeyPress::rightKey ? 1 : -1;
            const double current = plain(owner.processor, ids[0]);
            if (current > topHz() && direction > 0) return true;
            writePlain(owner.processor, ids[0], float(juce::jlimit(20., topHz(), std::min(current, topHz())
                * std::pow(2., direction / (fine ? 120. : 12.)))));
        }
        else if (code == juce::KeyPress::upKey || code == juce::KeyPress::downKey)
            writePlain(owner.processor, ids[1], juce::jlimit(-12.f, 12.f, plain(owner.processor, ids[1])
                + (code == juce::KeyPress::upKey ? 1.f : -1.f) * (fine ? .05f : .25f)));
        else if (key.getTextCharacter() == '[' || key.getTextCharacter() == ']')
            writePlain(owner.processor, ids[2], juce::jlimit(.25f, 4.f, plain(owner.processor, ids[2])
                + (key.getTextCharacter() == ']' ? 1.f : -1.f) * (fine ? .05f : .25f)));
        else if (code == juce::KeyPress::homeKey) writePlain(owner.processor, ids[1], 0);
        else return false;
        changed(); return true;
    }
    void focusLost(FocusChangeType) override { endDrag(); repaint(); }
    void focusGained(FocusChangeType) override { repaint(); }
    void visibilityChanged() override { if (!isVisible()) endDrag(); }
    void enablementChanged() override { if (!isEnabled()) endDrag(); }
    void endDrag()
    {
        if (!dragging) return;
        dragging = false;
        controls[0]->endChangeGesture(); controls[1]->endChangeGesture();
        repaint();
    }
    void refresh() { if (dragging && displayRate() != startRate) endDrag(); }
    juce::Rectangle<float> plot() const
    { return owner.spectralLayout().focusPlot - getPosition().toFloat(); }
    double topHz() const
    {
        const auto rate = displayRate();
        return rate > 0 ? std::min(20000., double(rate) / 2.) : 20000.;
    }
    juce::Point<float> point() const
    {
        const auto area = plot(); const auto hz = std::min(topHz(), double(plain(owner.processor, ids[0])));
        return {area.getX() + area.getWidth() * float(std::log(hz / 20.) / std::log(topHz() / 20.)),
            area.getCentreY() - plain(owner.processor, ids[1]) * area.getHeight() / 24};
    }
private:
    float displayRate() const { return static_cast<SpectralProcessor&>(owner.processor).reductionDisplay().sampleRate; }
    bool complete() const { return controls[0] && controls[1] && controls[2]; }
    void changed() { owner.refreshSpectralStart(); owner.refreshSpectralAdvanced(); owner.repaint(); }
    BuiltinEditor& owner;
    const std::array<juce::String, 3> ids{"focusHz", "focusGainDb", "focusWidthOct"};
    std::array<juce::RangedAudioParameter*, 3> controls{};
    juce::Point<float> dragStart;
    float startHz = 0, startGain = 0;
    double startTop = 0;
    float startRate = 0;
    bool dragging = false;
    bool fineDrag = false;
};
// Two boundary handles on the reduction screen; parameters remain owned by DSP.
class BuiltinEditor::ProtectionControl final : public juce::Component, public juce::SettableTooltipClient
{
public:
    explicit ProtectionControl(BuiltinEditor& editor) : owner(editor)
    {
        setComponentID("spectralProtectionPlot"); setTitle(u("保护频段边界")); setWantsKeyboardFocus(true);
        setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
        setTooltip(u("开启保护后拖动两侧边界。双击任一边界恢复默认频段。方向键调当前边界，Shift细调；Home选择低限，End选择高限。区内频点不再产生新削减，已有削减按释放时间退出。"));
        for (auto* p : owner.processor.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p))
                for (size_t i = 0; i < ids.size(); ++i)
                    if (ranged->getParameterID() == ids[i]) controls[i] = ranged;
    }
    ~ProtectionControl() override { endDrag(); }
    bool gestureActive() const noexcept { return dragging; }
    int selectedEdge() const noexcept { return selected; }
    bool active() const { return plain(owner.processor, "protectEnabled") != 0 && controls[0] && controls[1]; }
    float displayRate() const { return static_cast<SpectralProcessor&>(owner.processor).reductionDisplay().sampleRate; }
    double topHz() const { const auto rate = displayRate();
        return rate > 0 ? std::min(20000., double(rate) / 2.) : 20000.; }
    juce::Point<float> point(int edge) const
    {
        const double hz = juce::jlimit(20., topHz(), double(plain(owner.processor, ids[size_t(edge)])));
        return {float(std::log(hz / 20.) / std::log(topHz() / 20.)) * getWidth(), float(getHeight() - (edge ? 23 : 7))};
    }
    bool hitTest(int x, int y) override { return active() && (juce::Point<float>(float(x),float(y)).getDistanceFrom(point(0)) <= 13
        || juce::Point<float>(float(x),float(y)).getDistanceFrom(point(1)) <= 13); }
    void paint(juce::Graphics& g) override
    {
        if (!active()) return;
        const auto a = point(0), b = point(1);
        const bool valid = plain(owner.processor, ids[0]) < plain(owner.processor, ids[1]);
        const auto ink = valid ? juce::Colour(0xffe9b362) : juce::Colour(0xffe59480);
        if (valid && b.x > a.x)
        {
            g.setColour(ink.withAlpha(.12f));
            g.fillRect(a.x, 0.f, b.x - a.x, float(getHeight()));
            if (b.x - a.x >= 38.f)
                hifi::screenText(g, u("保护"), {int(a.x) + 4, 4, int(b.x - a.x) - 8, 15},
                    10.f, ink, juce::Justification::centred);
        }
        for (int edge=0; edge<2; ++edge)
        {
            const auto p = point(edge);
            hifi::screenLine(g,p.x,0,p.x,float(getHeight()),ink.withAlpha(.5f));
            hifi::screenBar(g,{p.x-3,p.y-5,6,10},ink.withAlpha(hasKeyboardFocus(false)&&selected==edge?1.f:.7f));
        }
    }
    void mouseDown(const juce::MouseEvent& e) override
    {
        endDrag(); if (!active() || !isEnabled() || !e.mods.isLeftButtonDown()) return;
        selected=e.position.getDistanceFrom(point(0))<=e.position.getDistanceFrom(point(1))?0:1;
        if (e.position.getDistanceFrom(point(selected))>13) return;
        grabKeyboardFocus();
        if (e.getNumberOfClicks() == 2)
        {
            const auto defaultLow = controls[0]->convertFrom0to1(controls[0]->getDefaultValue());
            const size_t first = plain(owner.processor, ids[1]) <= defaultLow ? 1 : 0;
            const SpectralProcessor::ScopedParameterGroup group(static_cast<SpectralProcessor&>(owner.processor));
            if (!group) return;
            for (const size_t edge : {first, 1 - first})
            {
                auto* parameter = controls[edge];
                if (parameter->getValue() == parameter->getDefaultValue()) continue;
                parameter->beginChangeGesture();
                parameter->setValueNotifyingHost(parameter->getDefaultValue());
                parameter->endChangeGesture();
            }
            owner.refreshSpectralStart(); owner.repaint(); repaint();
            return;
        }
        dragging=true; dragTop=topHz(); dragRate=displayRate();
        dragOffsetX = point(selected).x - e.position.x;
        controls[size_t(selected)]->beginChangeGesture(); repaint();
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (!dragging) return;
        if (!active() || !isEnabled() || displayRate()!=dragRate || topHz()!=dragTop) { endDrag(); return; }
        const double hz=20.*std::pow(dragTop/20.,juce::jlimit(0.,1.,double(e.position.x + dragOffsetX)/getWidth()));
        setBoundary(hz);
    }
    void mouseUp(const juce::MouseEvent&) override { endDrag(); }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (!active() || !isEnabled() || dragging || key.getModifiers().isCtrlDown() || key.getModifiers().isAltDown() || key.getModifiers().isCommandDown()) return false;
        const int code=key.getKeyCode();
        if (code==juce::KeyPress::homeKey) { selected=0; repaint(); return true; }
        if (code==juce::KeyPress::endKey) { selected=1; repaint(); return true; }
        if (code!=juce::KeyPress::leftKey && code!=juce::KeyPress::rightKey) return false;
        controls[size_t(selected)]->beginChangeGesture();
        setBoundary(plain(owner.processor,ids[size_t(selected)])*std::pow(2.,(code==juce::KeyPress::rightKey?1.:-1.)/(key.getModifiers().isShiftDown()?120.:12.)));
        controls[size_t(selected)]->endChangeGesture(); return true;
    }
    void setBoundary(double hz)
    {
        const double lower=selected?double(plain(owner.processor,ids[0]))+1.:20.;
        const double upper=selected?topHz():std::min(topHz(),double(plain(owner.processor,ids[1]))-1.);
        if (lower>upper) return;
        auto* p=controls[size_t(selected)]; const float value=float(std::round(juce::jlimit(lower,upper,hz)));
        p->setValueNotifyingHost(p->convertTo0to1(value));
        owner.refreshSpectralStart(); owner.repaint(); repaint();
    }
    void endDrag() { if (dragging) { dragging=false; controls[size_t(selected)]->endChangeGesture(); } }
    void refresh()
    {
        const auto rate = displayRate();
        if (dragging && (!active() || rate != dragRate || topHz() != dragTop)) endDrag();
        const Visual current{plain(owner.processor, ids[0]), plain(owner.processor, ids[1]), rate,
            active(), hasKeyboardFocus(false), isEnabled(), selected, getLocalBounds()};
        if (!observedVisual || *observedVisual != current) { observedVisual = current; repaint(); }
    }
    void focusLost(FocusChangeType) override { endDrag(); repaint(); }
    void focusGained(FocusChangeType) override { repaint(); }
    void visibilityChanged() override { if (!isVisible()) endDrag(); }
    void enablementChanged() override { if (!isEnabled()) endDrag(); }
private:
    struct Visual
    {
        float low = 0, high = 0, rate = 0;
        bool active = false, focused = false, enabled = false;
        int selected = 0; juce::Rectangle<int> bounds;
        bool operator==(const Visual&) const = default;
    };
    std::optional<Visual> observedVisual;
    BuiltinEditor& owner;
    std::array<juce::String,2> ids{"protectLowHz","protectHighHz"};
    std::array<juce::RangedAudioParameter*,2> controls{};
    int selected=0;
    bool dragging=false;
    double dragTop=0;
    float dragOffsetX=0;
    float dragRate=0;
};
BuiltinEditor::BuiltinEditor(juce::AudioProcessor& owner) : AudioProcessorEditor(owner)
{
    setLookAndFeel(&theme); spectral = dynamic_cast<SpectralProcessor*>(&owner) != nullptr;
    if (auto* colour = dynamic_cast<ColorProcessor*>(&owner))
    {
        addAndMakeVisible(colourQuality);
        colourQuality.setComponentID("colour-quality");
        colourQuality.setTitle(u("染色机本机过采样"));
        colourQuality.addItem(u("4× FIR"), 4); colourQuality.addItem(u("8× FIR"), 8);
        colourQuality.setSelectedId(colour->oversamplingFactor(), juce::dontSendNotification);
        colourQuality.setEnabled(false);
        colourQuality.setTooltip(u("切换倍率会保留 A/B 两组调音和原声对照。电平差需重新测量。本机倍率会与全链过采样叠加。"));
        colourQuality.onChange = [this, colour]
        {
            const int requested = colourQuality.getSelectedId();
            const auto callback = colourQualityAction;
            colourQuality.setSelectedId(colour->oversamplingFactor(), juce::dontSendNotification);
            if (callback && requested != colour->oversamplingFactor()) callback(requested);
        };
    }
    for (auto* parameter : owner.getParameters())
    {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
        if (!ranged) continue;
        if (dynamic_cast<juce::AudioParameterBool*>(parameter))
        {
            if (ranged->getParameterID() == "swapChannels")
            {
                fieldSwap.setComponentID("swapChannels");
                fieldSwap.setTitle(u("交换左右声道"));
                fieldSwap.setClickingTogglesState(true);
                fieldSwap.setWantsKeyboardFocus(true);
                fieldSwap.setTooltip(u("按下交换左右声道，再按一次恢复。宽度与输出衰减保持原值。"));
                addAndMakeVisible(fieldSwap);
                fieldSwapAttachment = std::make_unique<juce::ButtonParameterAttachment>(*ranged, fieldSwap);
                continue;
            }
            if (spectral && ranged->getParameterID() == "protectEnabled")
            {
                protect.setComponentID("protectEnabled"); protect.setTitle(u("保护频段"));
                protect.setClickingTogglesState(true); protect.setWantsKeyboardFocus(true);
                protect.setTooltip(u("保护屏幕上选定的频段；拖动屏幕两侧边界调整。已有削减按释放时间退出，不增加另一台机器或处理延迟。"));
                addAndMakeVisible(protect);
                protectAttachment = std::make_unique<juce::ButtonParameterAttachment>(*ranged, protect);
                continue;
            }
            delta.setComponentID(ranged->getParameterID()); delta.setTitle(parameter->getName(128));
            delta.setClickingTogglesState(true);
            delta.setTooltip(u("监听原信号与处理后信号的差值，保留既有处理延迟；关闭后恢复常规输出。"));
            addAndMakeVisible(delta);
            deltaAttachment = std::make_unique<juce::ButtonParameterAttachment>(*ranged, delta);
        }
        else
        {
            if (spectral && ranged->getParameterID().startsWith("protect")) continue;
            auto knob = std::make_unique<Knob>(*ranged, spectral, dynamic_cast<ColorProcessor*>(&owner) != nullptr, basicKindOf(owner), dynamic_cast<CompressorProcessor*>(&owner) != nullptr,
                (dynamic_cast<StereoFieldProcessor*>(&owner) != nullptr || dynamic_cast<QShelfProcessor*>(&owner) != nullptr)
                    && ranged->getParameterID() == "gainDb");
            addAndMakeVisible(*knob); knobs.push_back(std::move(knob));
        }
    }
    if (auto* colour = dynamic_cast<ColorProcessor*>(&owner))
    {
        measure.setComponentID("measureRms"); applyMatch.setComponentID("applyRms");
        measure.setTooltip(u("播放音乐后点击：先稳定约半秒，再测量一秒延迟对齐的原声与本实例输出。只测量，不自动改音量；RMS 不是 LUFS、感知响度或整链校准。"));
        applyMatch.setTooltip(u("手动应用最近有效测量的输出补偿：修正量须在±6 dB内，目标输出微调须在范围内，测得峰值推算余量至少1 dB。应用后请重测；未来瞬态仍需留余量。"));
        measure.onClick = [this, colour] { colour->requestLevelMatch(); refreshLevelMatch(); repaint(); };
        applyMatch.onClick = [this, colour] { colour->applyLevelMatch(); refreshLevelMatch(); repaint(); };
        addAndMakeVisible(measure); addAndMakeVisible(applyMatch); refreshLevelMatch();
    }
    if (spectral)
    {
        spectralFocus = std::make_unique<FocusControl>(*this);
        addChildComponent(*spectralFocus);
        spectralProtection = std::make_unique<ProtectionControl>(*this);
        addAndMakeVisible(*spectralProtection);
        spectralDetails.setComponentID("spectralDetails");
        dryCompare.setButtonText(u("听原声 · 延迟对齐"));
        returnCompare.setButtonText(u("返回对照前"));
        delta.setButtonText(u("听被移除的声音"));
        spectralDetails.setWantsKeyboardFocus(true);
        addAndMakeVisible(spectralDetails);
        spectralDetails.onClick = [this]
        {
            spectralAdvanced = !spectralAdvanced;
            refreshSpectralAdvanced();
            // Same physical chassis: the cache includes visible control wells.
            fascia = {}; resized();
            repaint();
        };
        refreshSpectralAdvanced();
        spectralStart.setComponentID("spectralStart");
        spectralStart.setTitle(u("共振抑制调音起点"));
        spectralStart.setWantsKeyboardFocus(true);
        addAndMakeVisible(spectralStart);
        spectralStart.onClick = [this] { showSpectralStartMenu(); };
        refreshSpectralStart();
        for (auto* button : {&toneA, &toneB, &toneCopy})
        { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        toneA.setComponentID("spectralToneA"); toneB.setComponentID("spectralToneB"); toneCopy.setComponentID("spectralToneCopy");
        toneA.setTitle(u("共振抑制调音 A")); toneB.setTitle(u("共振抑制调音 B"));
        const auto tip = u("两套临时调音：削减、频率、响应、Focus与保护区。Mix、Delta和可返回干声试听保持。收起仍保留，重载会话重置；保存只采用当前参数，不自动等响，削减按响应时间变化。");
        toneA.setTooltip(tip); toneB.setTooltip(tip);
        const auto choose = [this](int bank)
        {
            auto& effect = static_cast<SpectralProcessor&>(processor);
            spectralProfileNotice = effect.selectTuningComparison(bank) ? juce::String()
                : u("调音频率范围无效，A/B未切换；先核对低限与高限。");
            refreshToneComparison(); refreshSpectralStart(); refreshSpectralAdvanced(); refreshComparison(); repaint();
        };
        toneA.onClick = [choose] { choose(0); }; toneB.onClick = [choose] { choose(1); };
        toneCopy.onClick = [this]
        {
            auto& effect = static_cast<SpectralProcessor&>(processor);
            // A recall can invalidate the action between two display ticks.
            // Never turn a click on an obsolete Undo key into a new copy.
            if (toneCopy.getToggleState() == effect.canUndoTuningCopy()
                && toneA.getToggleState() == (effect.tuningComparisonSelection() == 0))
            {
                const bool done = toneCopy.getToggleState() ? effect.undoTuningCopy() : effect.copyTuningComparison();
                spectralProfileNotice = done ? juce::String() : u("请先核对频率上下限，再复制调音。");
            }
            refreshToneComparison(); repaint();
        };
        refreshToneComparison();
    }
    if (spectral || dynamic_cast<ColorProcessor*>(&owner))
    {
        for (auto* parameter : owner.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "mix")
            {
                comparisonMixParameter = parameter;
                parameter->addListener(this);
                break;
            }
        if (!spectral)
        {
            dryCompare.setButtonText(u("关闭染色"));
            returnCompare.setButtonText(u("恢复染色"));
        }
        dryCompare.setComponentID(spectral ? "spectralDry" : "colourDry");
        returnCompare.setComponentID(spectral ? "spectralReturn" : "colourReturn");
        for (auto* button : {&dryCompare, &returnCompare}) { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        dryCompare.setTooltip(u(spectral
            ? "将本实例 Mix 设为0、关闭 Delta，监听保留处理延迟的干声；保存会话保留当前设置。"
            : "把染色比例设为零，保留处理延迟和输出微调。此时保存会话，染色比例也会保存为零。"));
        returnCompare.setTooltip(u(spectral
            ? "恢复进入原声对照前的混合比例和监听方式。可在原声和移除信号之间来回试听。手动改变混合比例或关闭窗口会清除返回记录。"
            : "恢复关闭前的染色比例，保留其他调整。手动修改比例或关闭面板会清除返回记录。"));
        dryCompare.onClick = [this]
        {
            refreshComparison();
            if (plain(processor, "mix") == 0 && (!spectral || plain(processor, "delta") == 0)) return;
            if (!comparisonReturn)
            {
                comparisonMix = plain(processor, "mix");
                comparisonDelta = spectral ? plain(processor, "delta") : 0;
            }
            if (!writeListeningMode(processor, 0, 0)) return;
            comparisonGeneration = comparisonChanges.load(std::memory_order_relaxed); comparisonReturn = true;
            refreshComparison(); repaint();
        };
        returnCompare.onClick = [this]
        {
            refreshComparison(); if (!comparisonReturn) return;
            if (!writeListeningMode(processor, comparisonMix, comparisonDelta)) return;
            comparisonReturn = false;
            refreshComparison(); repaint();
        };
        refreshComparison();
    }
    if (auto* colour = dynamic_cast<ColorProcessor*>(&owner))
    {
        for (auto* button : {&toneA, &toneB, &toneCopy})
        { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        toneA.setComponentID("colourToneA"); toneB.setComponentID("colourToneB"); toneCopy.setComponentID("colourToneCopy");
        toneA.setTitle(u("染色调音 A")); toneB.setTitle(u("染色调音 B"));
        const auto tip = u("每组保留力度、偏置、比例和输出微调。切换会结束原声对照。保存会话只保留当前组，重载后两组相同。");
        toneA.setTooltip(tip); toneB.setTooltip(tip);
        const auto choose = [this, colour](int bank)
        {
            refreshComparison();
            // Preserve the outgoing wet tone in its bank only. Publishing its
            // old Mix here would briefly end dry listening before the recall.
            if (colour->toneComparisonSelection() != bank
                && colour->selectToneComparison(bank, comparisonReturn ? std::optional<float>(comparisonMix) : std::nullopt))
                comparisonReturn = false;
            refreshToneComparison(); refreshComparison(); refreshLevelMatch(); repaint();
        };
        toneA.onClick = [choose] { choose(0); }; toneB.onClick = [choose] { choose(1); };
        toneCopy.onClick = [this, colour]
        {
            refreshComparison();
            if (toneCopy.getToggleState() == colour->canUndoToneCopy()
                && toneA.getToggleState() == (colour->toneComparisonSelection() == 0))
            {
                if (toneCopy.getToggleState()) colour->undoToneCopy();
                else colour->copyToneComparison(comparisonReturn ? std::optional<float>(comparisonMix) : std::nullopt);
            }
            refreshToneComparison(); repaint();
        };
        refreshToneComparison();
    }
    if (dynamic_cast<StereoFieldProcessor*>(&owner))
    {
        for(auto* button : {&fieldMono,&fieldStereo,&fieldLoad,&fieldSave}) {addAndMakeVisible(button);button->setWantsKeyboardFocus(true);}
        fieldMono.setComponentID("fieldMono"); fieldStereo.setComponentID("fieldStereo");
        fieldMono.setTooltip(u("宽度设为0%，左右声道取平均；反相信号会抵消。输出衰减保持不变，保存会话保留当前参数。"));
        fieldStereo.setTooltip(u("宽度恢复100%；输出衰减保持不变，不是整链原声对照。"));
        fieldMono.onClick=[this]{writePlain(processor,"widthPercent",0);repaint();};
        fieldStereo.onClick=[this]{writePlain(processor,"widthPercent",100);repaint();};
        fieldLoad.setComponentID("fieldLoad"); fieldSave.setComponentID("fieldSave");
        fieldLoad.setTooltip(u("从 .stf 载入宽度、输出衰减和左右声道顺序。"));
        fieldSave.setTooltip(u("将宽度、输出衰减和左右声道顺序导出为可用于设备 APO 的 .stf 文件。"));
        fieldLoad.onClick=[this]{chooseStereoProfile(false);}; fieldSave.onClick=[this]{chooseStereoProfile(true);};
    }
    if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&owner))
    {
        for (auto* button : {&limiterLoad, &limiterSave}) { addAndMakeVisible(button); button->setWantsKeyboardFocus(true); }
        limiterLoad.setComponentID("limiterLoad"); limiterSave.setComponentID("limiterSave");
        limiterLoad.setTooltip(u("载入 .lmp 峰值上限与释放时间，仅作用于本实例；前视和处理延迟不变。"));
        limiterSave.setTooltip(u("保存本实例 .lmp 参数，可用于 AURA APO 配置准备；不应用系统设备。"));
        limiterLoad.onClick = [this] { chooseLimiterProfile(false); };
        limiterSave.onClick = [this] { chooseLimiterProfile(true); };
        addAndMakeVisible(peakClear); peakClear.setComponentID("peakHoldClear");
        peakClear.setWantsKeyboardFocus(true);
        peakClear.setTooltip(u("从下一个音频块重新记录最大峰值；不复位限幅、前视或音频。停止处理时请求会等待下次处理。"));
        peakClear.onClick = [this, limiter] { limiter->requestPeakHoldClear(); refreshPeakHold(); repaint(); };
    }
    if (auto* shelf = dynamic_cast<QShelfProcessor*>(&owner))
    {
        for (auto& knob : knobs) knob->attachShelf(*this);
        using Mode = GraphicEqDesign::PhaseMode;
        const auto current = shelf->phaseMode() == QShelfProcessor::Phase::shortLinear ? Mode::shortLinearPhase
            : shelf->isLinear() ? Mode::linearPhase : Mode::minimumPhase;
        setupGraphicEqPhaseChoices(shelfPhase, current);
        shelfPhase.setComponentID("shelfMachinePhase");
        shelfPhase.setTitle(u("搁架相位"));
        shelfPhase.setTooltip(u("在机架编辑页切换相位，保留频率、增益、Q 和接线。"));
        shelfPhase.setEnabled(false);
        shelfPhase.onChange = [this, current]
        {
            const auto requested = static_cast<Mode>(shelfPhase.getSelectedId() - 1);
            shelfPhase.setSelectedId(int(current) + 1, juce::dontSendNotification);
            if (shelfPhaseAction && requested != current && GraphicEqDesign::validPhase(requested)) shelfPhaseAction(requested);
        };
        addAndMakeVisible(shelfPhase);
        if (shelf->isLinear())
        {
            addChildComponent(restoreShelf);
            restoreShelf.setComponentID("restoreShelfTuning");
            restoreShelf.setWantsKeyboardFocus(true);
            restoreShelf.onClick = [this, shelf]
            {
                if (!shelfDragging)
                {
                    const juce::ScopedValueSetter<bool> group(writingShelfGroup, true);
                    shelf->restoreLinearAudibleTuning();
                }
                refreshShelfPresentation();
            };
        }
    }
    const bool highPassMachine = dynamic_cast<Builtin*>(&owner) != nullptr && basicKindOf(owner) == BasicKind::highPass;
    const bool basicMachine = basicKindOf(owner) != BasicKind::none;
    setSize(basicMachine ? (highPassMachine ? 900 : 680) : spectral ? 1080 : knobs.size() <= 1 ? 470 : 860, basicMachine ? 270 : spectral ? 426 : dynamic_cast<ColorProcessor*>(&owner) ? 540
        : dynamic_cast<CompressorProcessor*>(&owner) ? 418 : dynamic_cast<StereoFieldProcessor*>(&owner) ? 720 : dynamic_cast<QShelfProcessor*>(&owner) ? 670 : dynamic_cast<PeakLimiterProcessor*>(&owner) ? 560 : 450);
    if (highPassMachine) observedHighPassRate = highPassRate();
    if (dynamic_cast<QShelfProcessor*>(&owner)) refreshShelfPresentation();
    if (!basicMachine || highPassMachine) startTimerHz(15);
}
BuiltinEditor::~BuiltinEditor()
{
    endShelfDrag();
    endHighPassDrag();
    stopTimer();
    if (comparisonMixParameter) comparisonMixParameter->removeListener(this);
    spectralFocus.reset(); spectralProtection.reset(); protectAttachment.reset(); deltaAttachment.reset(); knobs.clear(); setLookAndFeel(nullptr);
}
void BuiltinEditor::setColourQualityAction(std::function<void(int)> action)
{
    colourQualityAction = std::move(action);
    colourQuality.setEnabled(bool(colourQualityAction) && dynamic_cast<ColorProcessor*>(&processor) != nullptr);
}
std::optional<float> BuiltinEditor::colourReturnMix()
{
    if (!dynamic_cast<ColorProcessor*>(&processor)) return {};
    refreshComparison();
    return comparisonReturn ? std::optional<float>(comparisonMix) : std::nullopt;
}
void BuiltinEditor::restoreColourReturnMix(float mix)
{
    // Carry only the return destination to the new panel. The audible
    // control must stay at zero until the listener presses Restore.
    if (!dynamic_cast<ColorProcessor*>(&processor) || !(mix > 0 && mix <= 1)
        || plain(processor, "mix") != 0) return;
    comparisonMix = mix;
    comparisonGeneration = comparisonChanges.load(std::memory_order_relaxed);
    comparisonReturn = true;
    refreshComparison(); refreshToneComparison(); repaint();
}
void BuiltinEditor::setShelfPhaseAction(std::function<void(GraphicEqDesign::PhaseMode)> action)
{
    shelfPhaseAction = std::move(action);
    shelfPhase.setEnabled(bool(shelfPhaseAction));
}
bool BuiltinEditor::supportsResponsiveColourLayout() const noexcept
{ return dynamic_cast<const ColorProcessor*>(&processor) != nullptr; }
bool BuiltinEditor::supportsResponsiveCompressorLayout() const noexcept
{ return dynamic_cast<const CompressorProcessor*>(&processor) != nullptr; }
bool BuiltinEditor::supportsResponsiveSpectralLayout() const noexcept
{ return spectral; }
BuiltinEditor::SpectralLayout BuiltinEditor::spectralLayout() const
{
    SpectralLayout result;
    const int inner = getWidth() - 48, right = juce::jlimit(300, 380, juce::roundToInt(inner * .29f));
    const int left = inner - right - 16, screenX = 24 + left + 16;
    result.title = {spectralFaceInset, 8, 270 - spectralFaceInset, 30}; result.start = {282, 10, 180, 28}; result.details = {474, 10, 160, 28};
    result.compareA = {getWidth() - 320, 10, 44, 28}; result.compareB = {getWidth() - 268, 10, 44, 28};
    result.copy = {getWidth() - 216, 10, 192, 28};
    for (int i = 0; i < 3; ++i)
    {
        const int x = 24 + i * left / 3, end = 24 + (i + 1) * left / 3;
        result.controls[size_t(i)] = {x, 48, end - x, 150};
        const int hintX = juce::jmax(spectralFaceInset, x + 8);
        result.hints[size_t(i)] = {hintX, 210, end - hintX - 8, 36};
        const int columnX = x + (i ? 1 : 0), columnEnd = end - (i < 2 ? 1 : 0);
        const int groupX = juce::jmax(spectralFaceInset, columnX + 4);
        result.groups[size_t(i)] = {groupX, 198, columnEnd - groupX - 4, 14};
        static constexpr int groups[3][4] = {{5, 6, 8, -1}, {3, 4, 7, 12}, {9, 10, 11, -1}};
        for (int row = 0; row < 4; ++row)
            if (groups[i][row] >= 0) result.controls[size_t(groups[i][row])] = {columnX, 212 + row * 40, columnEnd - columnX, 40};
    }
    result.summary = {spectralFaceInset, 266, left - 24, 72};
    result.band = {screenX, 48, right, 56}; result.bandTitle = {screenX + 12, 52, right - 24, 16};
    result.bandPlot = {float(screenX + 12), 73, float(right - 24), 3}; result.bandScope = {screenX + 12, 84, right - 24, 16};
    result.reduction = {screenX, 112, right, 174}; result.reductionTitle = {screenX + 12, 116, 132, 14};
    result.reductionMaximum = {screenX + right - 144, 116, 132, 14}; result.reductionStatus = {screenX + 12, 130, right - 24, 12};
    result.reductionPlot = {float(screenX + 38), 148, float(right - 52), 104};
    result.protectToggle = {screenX + 8, 264, 106, 22}; result.protectValue = {screenX + 122, 268, right - 130, 16};
    result.focus = {screenX, 294, right, 82}; result.focusTitle = {screenX + 12, 298, right - 24, 14};
    result.focusValue = {screenX + 12, 314, right - 24, 14}; result.focusPlot = {float(screenX + 38), 333, float(right - 52), 32};
    result.note = {spectralFaceInset, getHeight() - 50, getWidth() - 2 * spectralFaceInset, 16};
    result.dry = {spectralFaceInset, getHeight() - 34, 170, 28}; result.restore = {spectralFaceInset + 182, getHeight() - 34, 180, 28};
    result.difference = {spectralFaceInset + 374, getHeight() - 34, 220, 28};
    result.listening = {spectralFaceInset + 606, getHeight() - 34, getWidth() - 2 * spectralFaceInset - 606, 28};
    return result;
}
BuiltinEditor::CompressorLayout BuiltinEditor::compressorLayout() const
{
    CompressorLayout result;
    const int inner = getWidth() - 48;
    const int right = juce::jlimit(260, 340, juce::roundToInt(inner * .30));
    const int left = inner - right - 16, screenX = 24 + left + 16;
    const int rowGap = juce::jlimit(0, 24, getHeight() - 418);
    result.title = {24, 12, inner, 30};
    for (int i = 0; i < 8; ++i)
    {
        const int column = i % 4;
        const int x = 24 + column * left / 4, end = 24 + (column + 1) * left / 4;
        result.controls[size_t(i)] = {x, 54 + (i / 4) * (166 + rowGap), end - x, 166};
    }
    result.reduction = {screenX, 54, right, 78};
    result.reductionTitle = {screenX + 12, 60, right - 24, 16};
    result.reductionValue = {screenX + 12, 80, right - 24, 28};
    result.detector = {screenX + 12, 112, right - 24, 14};
    result.plot = {screenX, 144, right, getHeight() - 176};
    result.plotTitle = {screenX + 12, 152, right - 24, 18};
    result.transfer = {float(screenX + 42), 180.f, float(right - 58), float(getHeight() - 260)};
    result.plotScope = {screenX + 12, result.plot.getBottom() - 24, right - 24, 16};
    result.note = {24, getHeight() - 24, inner, 16};
    return result;
}
BuiltinEditor::ColourLayout BuiltinEditor::colourLayout() const
{
    ColourLayout result;
    result.title = {24, 12, getWidth() - 350, 32};
    result.compareA = {getWidth() - 302, 12, 48, 32};
    result.compareB = {getWidth() - 246, 12, 48, 32};
    result.copy = {getWidth() - 190, 12, 166, 32};
    result.qualityLabel = {24, 54, 64, 30}; result.quality = {94, 54, 154, 30};
    result.latency = {getWidth() / 2, 54, getWidth() / 2 - 24, 30};
    result.controls = {24, 100, getWidth() - 48, 166};
    result.rms = {24, getHeight() - 136, getWidth() - 48, 64};
    result.measure = {34, result.rms.getY() + 8, 160, 30};
    result.apply = {204, result.rms.getY() + 8, 172, 30};
    result.match = {390, result.rms.getY() + 7, getWidth() - 424, 34};
    result.matchScope = {34, result.rms.getY() + 43, getWidth() - 68, 14};
    result.dry = {24, getHeight() - 62, 160, 30};
    result.restore = {194, result.dry.getY(), 172, 30};
    result.mix = {382, result.dry.getY(), getWidth() - 406, 30};
    result.note = {24, getHeight() - 26, getWidth() - 48, 16};
    return result;
}
void BuiltinEditor::resized()
{
    if (supportsResponsiveCompressorLayout())
    {
        const auto layout = compressorLayout();
        for (size_t i = 0; i < knobs.size() && i < layout.controls.size(); ++i) knobs[i]->setBounds(layout.controls[i]);
        return;
    }
    if (supportsResponsiveColourLayout())
    {
        const auto layout = colourLayout();
        for (size_t i = 0; i < knobs.size(); ++i)
        {
            const int left = layout.controls.getX() + int(i) * layout.controls.getWidth() / int(knobs.size());
            const int right = layout.controls.getX() + int(i + 1) * layout.controls.getWidth() / int(knobs.size());
            knobs[i]->setBounds(left, layout.controls.getY(), right - left, layout.controls.getHeight());
        }
        colourQuality.setBounds(layout.quality); measure.setBounds(layout.measure); applyMatch.setBounds(layout.apply);
        dryCompare.setBounds(layout.dry); returnCompare.setBounds(layout.restore);
        toneA.setBounds(layout.compareA); toneB.setBounds(layout.compareB); toneCopy.setBounds(layout.copy);
        return;
    }
    if (spectral)
    {
        const auto layout = spectralLayout();
        spectralProtection->setBounds(layout.reductionPlot.toNearestInt());
        protect.setBounds(layout.protectToggle);
        spectralFocus->setBounds(layout.focus);
        spectralFocus->setVisible(spectralAdvanced);
        spectralDetails.setBounds(layout.details); spectralStart.setBounds(layout.start);
        toneA.setBounds(layout.compareA); toneB.setBounds(layout.compareB); toneCopy.setBounds(layout.copy);
        for (size_t i = 0; i < knobs.size() && i < layout.controls.size(); ++i)
        {
            knobs[i]->setVisible(i < 3 || spectralAdvanced);
            knobs[i]->setBounds(layout.controls[i]);
        }
        if (deltaAttachment) delta.setBounds(layout.difference);
        dryCompare.setBounds(layout.dry); returnCompare.setBounds(layout.restore);
        return;
    }
    const int columns = juce::jmin(spectral ? 6 : 4, juce::jmax(1, int(knobs.size())));
    if (basicKindOf(processor) != BasicKind::none && getHeight() <= 300 && knobs.size()==1)
    {
        knobs.front()->setBounds(getWidth()-248,30,216,210);
        return;
    }
    const int width = (getWidth() - 64) / columns;
    for (size_t i = 0; i < knobs.size(); ++i)
        knobs[i]->setBounds(32 + int(i % size_t(columns)) * width, 196 + int(i / size_t(columns)) * 174, width, 166);
    if (!highPassPlot().isEmpty() && !knobs.empty()) knobs.front()->setBounds(32, 196, juce::jmin(240, getWidth() - 64), 166);
    if(dynamic_cast<StereoFieldProcessor*>(&processor)){
        fieldMono.setBounds(50,408,170,32);fieldStereo.setBounds(236,408,185,32);
        fieldSwap.setBounds(445,408,170,32);
        fieldLoad.setBounds(480,54,130,32);fieldSave.setBounds(626,54,130,32);
    }
    if (dynamic_cast<PeakLimiterProcessor*>(&processor)) {
        peakClear.setBounds(getWidth()-178, 386, 128, 32);
        limiterLoad.setBounds(480, 54, 130, 32); limiterSave.setBounds(626, 54, 130, 32);
    }
    if (deltaAttachment) delta.setBounds(getWidth() - 292, getHeight() - 77, 252, 32);
    if (restoreShelf.getParentComponent()) restoreShelf.setBounds(getWidth() - 226, 598, 176, 32);
    if (shelfPhase.getParentComponent()) shelfPhase.setBounds(50, 141, 215, 29);
    if (spectral) { dryCompare.setBounds(32, getHeight() - 77, 170, 32); returnCompare.setBounds(216, getHeight() - 77, 180, 32); }
}
void BuiltinEditor::refreshLevelMatch()
{
    auto* colour = dynamic_cast<ColorProcessor*>(&processor);
    if (!colour) return;
    const auto state = colour->levelMatchState();
    const bool busy = state == ColorProcessor::MatchState::requested || state == ColorProcessor::MatchState::measuring;
    measure.setEnabled(!busy && state != ColorProcessor::MatchState::inactive);
    measure.setButtonText(busy ? u("测量中 · 保持播放") : u("① 测量电平差"));
    ColorProcessor::LevelMatch result;
    const bool completed = colour->readLevelMatch(result);
    const bool usable = completed && colour->levelMatchIsCurrent(result);
    applyMatch.setEnabled(usable);
    applyMatch.setButtonText(usable ? u("② 应用 ") + juce::String(result.correctionDb > 0 ? "+" : "") + juce::String(result.correctionDb, 2) + " dB" : u("② 应用输出补偿"));
    matchNote = busy ? u("约1.5秒音频 · 保持播放与参数不变") : u("播放音乐，再测本机处理前后电平");
    if (state == ColorProcessor::MatchState::inactive) matchNote = u("本机未在处理音频 · 暂不能测量");
    if (completed)
    {
        using Issue = ColorProcessor::MatchIssue;
        switch (result.issue)
        {
            case Issue::none: matchNote = usable ? u("输出比原声 ") + juce::String(result.correctionDb < 0 ? "+" : "")
                + juce::String(-result.correctionDb, 2) + " dB / RMS"
                : u("设置已变化 · 请重新测量"); break;
            case Issue::changed: matchNote = u("测量时参数有变化 · 请重试"); break;
            case Issue::nonfinite: matchNote = u("信号异常 · 不提供补偿"); break;
            case Issue::silence: matchNote = u("信号过低或静音 · 请播放音频再测量"); break;
            case Issue::correctionRange: matchNote = u("补偿超过 ±6 dB · 请手动调整后重测"); break;
            case Issue::trimRange: matchNote = u("目标超出输出微调范围 · 请手动调整"); break;
            case Issue::headroom: matchNote = u("测量峰值余量不足 1 dB · 不提供补偿"); break;
        }
    }
}
void BuiltinEditor::refreshPeakHold()
{
    if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&processor))
    {
        const bool pending = limiter->peakHoldClearPending();
        peakClear.setEnabled(!pending);
        peakClear.setButtonText(pending ? u("等待处理") : u("清零峰值"));
    }
}
void BuiltinEditor::timerCallback()
{
    if (auto* basic = dynamic_cast<Builtin*>(&processor))
    {
        // Only the high-pass has display state outside the attached amount.
        // prepareToPlay/releaseResources publish this rate without a UI event.
        if (basicKindOf(processor) == BasicKind::highPass)
        {
            const auto rate = basic->responseSampleRate();
            if (rate != observedHighPassRate)
            {
                observedHighPassRate = rate;
                repaint(basicDisplayBounds());
            }
        }
        return;
    }
    if (dynamic_cast<QShelfProcessor*>(&processor))
    {
        refreshShelfPresentation();
        return;
    }
    refreshPeakHold();
    const auto colour = delta.getToggleState() ? juce::Colour(0xff756141) : juce::Colour(0xff30383b);
    if (delta.findColour(juce::TextButton::buttonColourId) != colour)
        delta.setColour(juce::TextButton::buttonColourId, colour);
    refreshLevelMatch(); refreshSpectralDisplay(); refreshComparison(); refreshToneComparison();
    if (spectralProtection) spectralProtection->refresh();
    refreshSpectralAdvanced();
    refreshSpectralStart();
    refreshStereoObservation();
    if (!spectral) { repaint(); return; }
    const auto current = spectralPaintState(spectralObservation(), spectralNow());
    const auto damage = observedSpectralPaint ? spectralPaintDamage(*observedSpectralPaint, current) : spectralFull;
    if (!observedSpectralPaint || observedSpectralPaint->skin != current.skin || observedSpectralPaint->scale != current.scale
        || observedSpectralPaint->bounds != current.bounds || observedSpectralPaint->advanced != current.advanced)
        fascia = {};
    observedSpectralPaint = current;
    for (const auto& area : spectralDamageRegions(damage)) repaint(area);
}
BuiltinEditor::ShelfTransition BuiltinEditor::shelfTransition() const
{
    const auto& shelf = static_cast<QShelfProcessor&>(processor);
    const auto rate = shelf.sampleRate();
    if (rate <= 0) return {};
    const auto pending = shelf.linearEditPending();
    return {1000. * shelf.getLatencySamples() / rate, pending, !pending && !shelf.linearRequestedIsAudible()};
}
void BuiltinEditor::refreshShelfPresentation()
{
    const auto response = shelfResponse();
    if (observedShelfSkin != hifi::currentSkin())
    {
        observedShelfSkin = hifi::currentSkin();
        repaint();
    }
    if (observedShelfResponse != response)
    {
        observedShelfResponse = response;
        repaint(shelfResponseBounds());
    }
    if (observedShelfCorner != response.corner())
    {
        observedShelfCorner = response.corner();
        repaint(shelfCornerBounds().expanded(1));
    }
    if (!restoreShelf.getParentComponent()) return;
    const auto transition = shelfTransition();
    if (observedShelfTransition != transition)
    {
        observedShelfTransition = transition;
        repaint(shelfTransitionBounds().expanded(1));
    }
    const auto& shelf = static_cast<QShelfProcessor&>(processor);
    const bool rejected = transition.unapplied && shelf.canRestoreLinearAudibleTuning();
    restoreShelf.setVisible(rejected);
    restoreShelf.setEnabled(rejected && !shelfDragging);
    if (rejected) restoreShelf.setTooltip(u("恢复频率、增益和 Q 到当前播放的值。\n") + shelf.linearError());
}
void BuiltinEditor::refreshStereoObservation()
{
    auto* field = dynamic_cast<StereoFieldProcessor*>(&processor);
    if (!field) return;
    StereoObservation value;
    if (!field->readOutputObservation(value)) return;
    if (value.publication != fieldObservation.publication)
        fieldUpdatedAt = juce::Time::getMillisecondCounterHiRes();
    fieldObservation = value;
}
void BuiltinEditor::paintStereoObservation(juce::Graphics& g)
{
    const auto* field = static_cast<StereoFieldProcessor*>(&processor);
    const bool observed = fieldObservation.frames != 0;
    const bool fresh = observed && field->isPrepared()
        && juce::Time::getMillisecondCounterHiRes() - fieldUpdatedAt <= 1000.;
    const auto ink = fresh ? hifi::accent : hifi::muted;
    const auto warning = juce::Colour(0xffe59480);
    hifi::inset(g, {32, 468, getWidth()-64, 166});
    hifi::label(g, "OUTPUT / L-R CORRELATION / 300 ms", {50,478,500,18},10,hifi::accent);
    hifi::label(g, !observed ? u("等待音频窗口") : !fresh ? u("保留读数 / 暂无新窗口")
        : !fieldObservation.validSignal ? u("无有效信号读数") : u("最近完整窗口"), {560,478,244,18},10,hifi::muted);
    const float x=50, y=508, width=610;
    const juce::Rectangle<float> track{x,y,width,14};
    g.setColour(hifi::base);g.fillRoundedRectangle(track,4);
    g.setColour(warning.withAlpha(.16f));g.fillRoundedRectangle(track.withWidth(width*.5f),4);
    for (int tick=0;tick<=20;++tick) {
        const float tx=x+width*float(tick)/20;
        g.setColour(hifi::muted.withAlpha(tick%5==0?.5f:.2f));
        g.drawLine(tx,y+2,tx,y+12,tick%5==0?1.f:.5f);
    }
    if (observed && fieldObservation.validCorrelation) {
        const float markerX=x+width*float((fieldObservation.correlation+1)*.5);
        g.setColour(fresh && fieldObservation.correlation<0 ? warning : ink);
        g.fillRoundedRectangle(markerX-2,y-3,4,20,1);
    }
    hifi::label(g,"-1 / ANTI",{50,527,150,17},9,hifi::muted);
    hifi::label(g,"0",{348,527,30,17},9,hifi::muted);
    hifi::label(g,"+1 / IN PHASE",{570,527,125,17},9,hifi::muted);
    const auto correlation = !observed || !fieldObservation.validCorrelation ? u("—")
        : (fieldObservation.correlation>=0?"+":"")+juce::String(fieldObservation.correlation,2);
    hifi::screenLabel(g,correlation,{692,505,112,28},22,fresh && fieldObservation.correlation<0?warning:ink);
    const auto rmsText=[&](double value) {
        return !observed || !fieldObservation.validSignal ? u("—")
            : value>0 ? juce::String(20*std::log10(value),1)+" dBFS RMS" : u("−∞ dBFS RMS");
    };
    for (int channel=0;channel<2;++channel) {
        const int left=50+channel*380;
        const double rms=channel==0?fieldObservation.leftRms:fieldObservation.rightRms;
        hifi::label(g,channel==0?"L":"R",{left,553,30,22},12,hifi::muted);
        hifi::screenLabel(g,rmsText(rms),{left+35,553,300,22},14,ink);
        const juce::Rectangle<float> level{float(left),583,330,6};
        g.setColour(hifi::base);g.fillRoundedRectangle(level,3);
        if(observed && fieldObservation.validSignal && rms>0) {
            const auto amount=float(std::clamp((20*std::log10(rms)+60)/60,0.,1.));
            g.setColour(fresh && rms>1?warning:ink);g.fillRoundedRectangle(level.withWidth(level.getWidth()*amount),3);
        }
    }
    hifi::label(g,u("本实例输出，含 DC · 任一声道 ≤ −120 dBFS RMS 时不提供相关度 · 负值提示相消风险"),{50,606,740,17},10,hifi::muted);
}
void BuiltinEditor::refreshComparison()
{
    if (!spectral && !dynamic_cast<ColorProcessor*>(&processor)) return;
    const bool zeroMix = plain(processor, "mix") == 0;
    const bool removed = spectral && plain(processor, "delta") != 0;
    // Delta can audition the removed signal without replacing the saved mix.
    if (!zeroMix || comparisonGeneration != comparisonChanges.load(std::memory_order_relaxed)) comparisonReturn = false;
    dryCompare.setEnabled(!zeroMix || removed);
    returnCompare.setEnabled(comparisonReturn);
}
void BuiltinEditor::refreshToneComparison()
{
    const auto update = [this](bool a, bool undo, bool differs)
    {
        toneA.setToggleState(a, juce::dontSendNotification); toneB.setToggleState(!a, juce::dontSendNotification);
        toneCopy.setToggleState(undo, juce::dontSendNotification);
        toneCopy.setEnabled(undo || differs);
        const auto caption = u(undo ? "撤销复制" : a ? "复制 A → B" : "复制 B → A");
        if (toneCopy.getButtonText() == caption) return;
        toneCopy.setButtonText(caption);
        toneCopy.setTitle(caption);
        toneCopy.setTooltip(undo ? u("恢复被覆盖的调音，保留当前调整。切换 A/B 或重载会话后失效。")
            : spectral ? u("复制到另一组，保留混合比例和监听方式。切换前可撤销。")
                       : u("复制到另一组。原声试听时复制试听前的混合比例，监听保持不变。切换前可撤销。"));
    };
    if (auto* effect = dynamic_cast<SpectralProcessor*>(&processor))
        update(effect->tuningComparisonSelection() == 0, effect->canUndoTuningCopy(), effect->tuningComparisonDiffers());
    else if (auto* colour = dynamic_cast<ColorProcessor*>(&processor))
        update(colour->toneComparisonSelection() == 0, colour->canUndoToneCopy(),
               colour->toneComparisonDiffers(comparisonReturn ? std::optional<float>(comparisonMix) : std::nullopt));
}
void BuiltinEditor::refreshSpectralAdvanced()
{
    if (!spectral) return;
    bool changed = false;
    auto detail = u("只展开控制面板，不改变声音。精细参数当前值：");
    for (auto* parameter : processor.getParameters())
    {
        auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
        if (!ranged || dynamic_cast<juce::AudioParameterBool*>(parameter)) continue;
        const auto id = ranged->getParameterID();
        if (id == "depth" || id == "maxCut" || id == "selectivity") continue;
        changed |= std::abs(ranged->getValue() - ranged->getDefaultValue()) > 1e-6f;
        detail += "\n" + spectralName(id, ranged->getName(40)) + ": " + ranged->getText(ranged->getValue(), 40);
    }
    spectralDetails.setButtonText(spectralAdvanced ? u("收起精细调音")
        : changed ? u("精细调音 · 已调整") : u("精细调音"));
    spectralDetails.setToggleState(spectralAdvanced, juce::dontSendNotification);
    spectralDetails.setTooltip(detail);
}
int BuiltinEditor::currentSpectralStart() const
{
    if (spectral && (plain(processor,"protectEnabled")!=0 || plain(processor,"protectLowHz")!=2000
        || plain(processor,"protectHighHz")!=6000)) return 0;
    if (!spectral) return 0;
    for (int setting = 1; setting <= 3; ++setting)
    {
        const auto values = spectralStartValues(processor, setting);
        bool matches = true;
        for (size_t i = 0; i < values.size(); ++i)
        {
            bool found = false;
            for (auto* parameter : processor.getParameters())
                if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
                    ranged && ranged->getParameterID() == spectralStartIds[i])
                {
                    found = true;
                    matches &= std::abs(ranged->getValue() - ranged->convertTo0to1(values[i])) <= 1e-6f;
                }
            matches &= found;
        }
        if (matches) return setting;
    }
    return 0;
}
bool BuiltinEditor::applySpectralStart(int setting)
{
    if (!spectral || setting < 1 || setting > 3) return false;
    const auto values = spectralStartValues(processor, setting);
    // Validate the entire known parameter set before the first user-visible edit.
    for (size_t i = 0; i < values.size(); ++i)
    {
        juce::RangedAudioParameter* found = nullptr;
        for (auto* parameter : processor.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
                ranged && ranged->getParameterID() == spectralStartIds[i]) found = ranged;
        if (!found || !std::isfinite(values[i]) || values[i] < found->getNormalisableRange().start
            || values[i] > found->getNormalisableRange().end) return false;
    }
    if (values[5] >= values[6]) return false;
    const SpectralProcessor::ScopedParameterGroup group(static_cast<SpectralProcessor&>(processor));
    if (!group) return false;
    // Preserve a valid band between its two separate host parameter writes.
    const bool highFirst = values[5] >= plain(processor, "highHz");
    writePlain(processor, highFirst ? "highHz" : "lowHz", values[highFirst ? 6 : 5]);
    writePlain(processor, highFirst ? "lowHz" : "highHz", values[highFirst ? 5 : 6]);
    for (size_t i = 0; i < values.size(); ++i)
        if (i != 5 && i != 6) writePlain(processor, spectralStartIds[i], values[i]);
    spectralProfileNotice.clear();
    refreshSpectralStart(); refreshSpectralAdvanced(); refreshComparison(); repaint();
    return true;
}
void BuiltinEditor::refreshSpectralStart()
{
    if (!spectral) return;
    spectralStart.setButtonText(u("起点 · ") + spectralStartName(processor, currentSpectralStart()));
    spectralStart.setTooltip(u("选择起点或保存／载入我的 .asr 调音参数，旋钮仍可手调；不会自动测量或校正。起点保留保护区、立体声联动、Mix、Delta、分析窗口和延迟；参数文件包含保护区和联动，须匹配当前分析窗口。菜单取消不改声音。"));
}
void BuiltinEditor::showSpectralStartMenu()
{
    if (!spectral) return;
    juce::PopupMenu menu;
    menu.addSectionHeader(u("替换调音参数 · Mix / Delta 保持"));
    const int current = currentSpectralStart();
    for (int setting = 1; setting <= 3; ++setting)
    {
        const auto values = spectralStartValues(processor, setting);
        const auto band = juce::String(values[5], 0) + "–" + juce::String(values[6], 0) + " Hz";
        menu.addItem(setting, spectralStartName(processor, setting) + " · " + band
            + u(" · 最大削减 ") + juce::String(values[1], 0) + " dB", true, setting == current);
    }
    const juce::Component::SafePointer<BuiltinEditor> safe(this);
    menu.addSeparator();
    menu.addItem(100, u("载入我的调音参数…"));
    menu.addItem(101, u("保存当前调音参数…"));
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&spectralStart), [safe](int setting)
    {
        if (!safe) return;
        if (setting == 100 || setting == 101) safe->chooseSpectralProfile(setting == 101);
        else if (setting) safe->applySpectralStart(setting);
    });
}
juce::String BuiltinEditor::saveSpectralProfile(const juce::File& file)
{
    auto* effect = dynamic_cast<SpectralProcessor*>(&processor);
    if (!effect || file == juce::File() || file.isDirectory()) return u("请选择共振抑制参数文件路径。");
    // Export tuning only. Never change the live processor or retain audition
    // Mix/Delta as a surprising side effect of opening this file elsewhere.
    SpectralProcessor copy(effect->mode());
    for (const auto* id : spectralStartIds) writePlain(copy, id, plain(processor, id));
    for (const auto* id : {"protectEnabled","protectLowHz","protectHighHz","stereoLink"}) writePlain(copy,id,plain(processor,id));
    juce::MemoryBlock bytes; copy.getStateInformation(bytes);
    if (!copy.stateSaveSucceeded() || bytes.getSize() == 0) return u("当前共振抑制参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(bytes.getData(), bytes.getSize())) return u("无法写入共振抑制参数文件。");
        stream->flush(); if (stream->getStatus().failed()) return u("参数写入未完成。");
    }
    return temporary.overwriteTargetFileWithTemporary() ? juce::String() : u("无法替换参数文件，请检查路径权限。");
}
juce::String BuiltinEditor::loadSpectralProfile(const juce::File& file)
{
    auto* effect = dynamic_cast<SpectralProcessor*>(&processor);
    const auto invalid = u("参数文件无效或分析窗口不匹配，当前参数保持不变。");
    auto stream = file.createInputStream();
    const auto size = stream ? stream->getTotalLength() : 0;
    if (!effect || !stream || (size != 40 && size != 44 && size != 56 && size != 68 && size != 72)) return invalid;
    juce::MemoryBlock bytes(static_cast<size_t>(size)); uint8_t extra = 0;
    if (stream->read(bytes.getData(), int(size)) != int(size) || stream->read(&extra, 1) != 0) return invalid;
    SpectralProcessor copy(effect->mode());
    copy.setStateInformation(bytes.getData(), int(size));
    if (!copy.stateWasAccepted()) return invalid;
    // Validate off the live machine first, then use normal host gestures.
    // Do not reset history, latency, Mix/Delta or a pending dry recall.
    const SpectralProcessor::ScopedParameterGroup group(*effect);
    if (!group) return u("另一项调音尚未完成，请重试。");
    const bool highFirst = plain(copy, "lowHz") >= plain(processor, "highHz");
    writePlain(processor, highFirst ? "highHz" : "lowHz", plain(copy, highFirst ? "highHz" : "lowHz"));
    writePlain(processor, highFirst ? "lowHz" : "highHz", plain(copy, highFirst ? "lowHz" : "highHz"));
    for (const auto* id : spectralStartIds)
        if (juce::String(id) != "lowHz" && juce::String(id) != "highHz") writePlain(processor, id, plain(copy, id));
    const bool protectHighFirst=plain(copy,"protectLowHz")>=plain(processor,"protectHighHz");
    const auto* first=protectHighFirst?"protectHighHz":"protectLowHz";
    const auto* second=protectHighFirst?"protectLowHz":"protectHighHz";
    writePlain(processor,first,plain(copy,first)); writePlain(processor,second,plain(copy,second));
    writePlain(processor,"protectEnabled",plain(copy,"protectEnabled"));
    writePlain(processor,"stereoLink",plain(copy,"stereoLink"));
    refreshSpectralStart(); refreshSpectralAdvanced(); refreshComparison(); repaint(); return {};
}
void BuiltinEditor::chooseSpectralProfile(bool saving)
{
    if (fieldChooser || !spectral) return;
    spectralStart.setEnabled(false);
    fieldChooser = std::make_unique<juce::FileChooser>(saving ? u("保存共振抑制调音参数") : u("载入共振抑制调音参数"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("AURA-spectral.asr"), "*.asr", true, false, this);
    juce::Component::SafePointer<BuiltinEditor> safe(this);
    const int flags = juce::FileBrowserComponent::canSelectFiles | (saving
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting : juce::FileBrowserComponent::openMode);
    fieldChooser->launchAsync(flags, [safe, saving](const juce::FileChooser& chooser)
    {
        if (!safe) return;
        const auto file = chooser.getResult();
        if (file != juce::File())
        {
            const auto error = saving ? safe->saveSpectralProfile(file) : safe->loadSpectralProfile(file);
            safe->spectralProfileNotice = error.isNotEmpty() ? error : saving ? u("调音参数已保存 · Mix / Delta 不保存")
                : u("已载入调音参数 · Mix / Delta 与分析窗口保持");
        }
        safe->spectralStart.setEnabled(true); safe->repaint();
        juce::MessageManager::callAsync([safe] { if (safe) safe->fieldChooser.reset(); });
    });
}
double BuiltinEditor::spectralNow() const
{
    return spectralTimeForChecks ? *spectralTimeForChecks : juce::Time::getMillisecondCounterHiRes();
}
BuiltinEditor::SpectralObservation BuiltinEditor::spectralObservation() const
{
    SpectralObservation result;
    if (!spectral) return result;
    const auto& effect = static_cast<const SpectralProcessor&>(processor);
    const auto value = effect.reductionDisplay();
    result.cutDb = value.cutDb; result.sampleRate = value.sampleRate;
    result.frames = value.frames; result.maximum = effect.maximumObservedCutDb();
    return result;
}
BuiltinEditor::SpectralPaintState BuiltinEditor::spectralPaintState(const SpectralObservation& value, double now) const
{
    SpectralPaintState result;
    if (!spectral) return result;
    const auto& controls = processor.getParameters();
    jassert(controls.size() == int(result.parameters.size()));
    for (size_t i = 0; i < result.parameters.size() && i < size_t(controls.size()); ++i)
        result.parameters[i] = controls[int(i)]->getValue();
    result.cutDb = value.cutDb; result.sampleRate = value.sampleRate; result.maximum = value.maximum;
    result.observed = value.frames > 0; result.available = result.observed && value.sampleRate > 0;
    result.current = result.available && now - spectralUpdatedAt < 500;
    const auto& effect = static_cast<const SpectralProcessor&>(processor);
    result.prepared = effect.isPrepared(); result.mode = int(effect.mode()); result.latency = effect.getLatencySamples();
    result.advanced = spectralAdvanced; result.comparisonReturn = comparisonReturn;
    result.focusFocused = spectralFocus && spectralFocus->hasKeyboardFocus(false);
    result.protectionFocused = spectralProtection && spectralProtection->hasKeyboardFocus(false);
    result.focusDragging = spectralFocus && spectralFocus->gestureActive();
    result.protectionDragging = spectralProtection && spectralProtection->gestureActive();
    result.protectionEdge = spectralProtection ? spectralProtection->selectedEdge() : 0;
    result.bounds = getLocalBounds(); result.skin = hifi::currentSkin(); result.notice = spectralProfileNotice;
    result.scale = juce::Component::getApproximateScaleFactorForComponent(this);
    return result;
}
unsigned BuiltinEditor::spectralPaintDamage(const SpectralPaintState& before, const SpectralPaintState& after) const
{
    // Parameter and chassis changes retain full refresh. Observation-only
    // changes have explicit regions; frames alone are not painted content.
    if (before.parameters != after.parameters || before.prepared != after.prepared
        || before.advanced != after.advanced || before.comparisonReturn != after.comparisonReturn
        || before.focusFocused != after.focusFocused || before.protectionFocused != after.protectionFocused
        || before.focusDragging != after.focusDragging || before.protectionDragging != after.protectionDragging
        || before.protectionEdge != after.protectionEdge || before.mode != after.mode || before.latency != after.latency
        || before.bounds != after.bounds || before.scale != after.scale || before.skin != after.skin || before.notice != after.notice) return spectralFull;
    unsigned damage = spectralNone;
    if (before.sampleRate != after.sampleRate)
        damage |= spectralBand | spectralReduction | (after.advanced ? spectralFocusRegion : spectralNone);
    if (before.cutDb != after.cutDb || before.maximum != after.maximum || before.observed != after.observed
        || before.available != after.available || before.current != after.current) damage |= spectralReduction;
    return damage;
}
juce::RectangleList<int> BuiltinEditor::spectralDamageRegions(unsigned damage) const
{
    juce::RectangleList<int> result;
    if (damage == spectralNone) return result;
    if (damage & spectralFull) { result.add(getLocalBounds()); return result; }
    const auto layout = spectralLayout();
    const auto add = [&](juce::Rectangle<int> area) { result.add(area.expanded(4).getIntersection(getLocalBounds())); };
    if (damage & spectralBand) add(layout.band);
    if (damage & spectralReduction) add(layout.reduction);
    if (damage & spectralFocusRegion) add(layout.focus);
    return result;
}
void BuiltinEditor::refreshSpectralDisplay()
{
    if (!spectral) return;
    spectralFocus->refresh();
    const auto value = static_cast<SpectralProcessor&>(processor).reductionDisplay();
    if (value.frames != spectralFrames) { spectralFrames = value.frames; spectralUpdatedAt = spectralNow(); }
}
void BuiltinEditor::paintSpectral(juce::Graphics& g)
{
    const auto layout = spectralLayout();
    const auto& effect = static_cast<SpectralProcessor&>(processor);
    const auto title = effect.mode() == SpectralProcessor::AnalysisMode::bassLong ? u("低频共振抑制 · 长窗")
        : effect.mode() == SpectralProcessor::AnalysisMode::shortWindow ? u("共振抑制 · 短窗") : u("共振抑制");
    if (g.clipRegionIntersects(layout.title.expanded(2)))
        engrave(g, title, layout.title.toFloat(), juce::Font(juce::FontOptions(22)), juce::Colour(0xff323b3b), juce::Justification::centredLeft);
    if (g.clipRegionIntersects(layout.band.expanded(4)))
    {
        hifi::lacquerGlass(g, layout.band.toFloat(), 4);
        const auto observation = effect.reductionDisplay(); const double rate = observation.sampleRate;
        const int size = SpectralProcessor::fftSizeForSampleRate(rate, effect.mode());
        const float low = plain(processor,"lowHz"), high = plain(processor,"highHz");
        const double spacing = size > 0 ? rate / size : 0;
        const int first = spacing > 0 ? juce::jmax(3, int(std::ceil(double(low) / spacing))) : 0;
        const int last = spacing > 0 ? juce::jmin(size / 2 - 3, int(std::floor(double(high) / spacing))) : 0;
        const auto colour = low < high ? hifi::accent : juce::Colour(0xffe59480);
        hifi::screenLabel(g, low < high ? u("处理频带 ") + juce::String(low,0) + "–" + juce::String(high,0) + " Hz"
            : u("频带无效 · 请在精细调音核对高低限"), layout.bandTitle, 11, colour);
        const auto x = [&](float hz) { return layout.bandPlot.getX() + layout.bandPlot.getWidth()
            * std::log10(juce::jlimit(20.f,20000.f,hz) / 20.f) / 3.f; };
        hifi::screenBar(g, layout.bandPlot, hifi::muted.withAlpha(.3f));
        if (low < high)
        {
            hifi::screenBar(g, {x(low), layout.bandPlot.getY()-2, x(high)-x(low), 7}, colour.withAlpha(.18f));
            if (size > 0 && first <= last)
                hifi::screenBar(g, {x(float(first*spacing)), layout.bandPlot.getY()-2,
                    juce::jmax(1.f,x(float(last*spacing))-x(float(first*spacing))), 7}, colour);
        }
        hifi::screenLabel(g, size > 0 ? u("间距 ") + juce::String(spacing,2) + u(" Hz · ")
            + (first <= last ? u("起点 ") + juce::String(first*spacing,1) + " Hz" : u("无检测频点"))
            + " · " + juce::String(effect.getLatencySamples()*1000./rate,2) + " ms"
            : u("停止时显示参数 · 运行后显示实际频点与延迟"), layout.bandScope, 9, hifi::muted);
    }
    paintSpectralGroups(g); paintSpectralDisplay(g);
    const auto note = spectralProfileNotice.isNotEmpty() ? spectralProfileNotice
        : effect.mode() == SpectralProcessor::AnalysisMode::bassLong
            ? u("低频长窗 · 较长延迟与计算突发，建议增大缓冲 · 视频或对话可能不同步")
            : u("Focus 调整检测敏感度，不是音频 EQ");
    if (g.clipRegionIntersects(layout.note.expanded(2)))
        engrave(g, note, layout.note.toFloat(), juce::Font(juce::FontOptions(11)), juce::Colour(0xff323b3b), juce::Justification::centredLeft);
    if (g.clipRegionIntersects(layout.listening.expanded(4)))
    {
        const float mix = plain(processor, "mix");
        const bool removed = plain(processor, "delta") != 0;
        hifi::lacquerGlass(g, layout.listening.toFloat(), 3);
        const auto caption = removed ? u("监听移除信号") : mix == 0 ? u("监听原声 · 延迟对齐")
            : u("处理后 · 混合 ") + juce::String(100.f * mix, 1) + "%";
        hifi::screenLabel(g, caption, layout.listening.reduced(6,2), 11, mix == 0 || removed ? hifi::accent : hifi::muted);
    }
}
void BuiltinEditor::paintSpectralDisplay(juce::Graphics& g)
{
    const auto layout = spectralLayout();
    if (!g.clipRegionIntersects(layout.reduction.expanded(4))) return;
    const auto value = static_cast<SpectralProcessor&>(processor).reductionDisplay();
    const bool available = value.sampleRate > 0 && value.frames > 0;
    const bool current = available && spectralNow() - spectralUpdatedAt < 500;
    hifi::lacquerGlass(g, layout.reduction.toFloat(), 4);
    hifi::screenLabel(g, u("湿声削减 / dB"), layout.reductionTitle, 11, hifi::accent);
    const auto& effect = static_cast<SpectralProcessor&>(processor);
    hifi::screenLabel(g, available ? u("峰值保持 ") + juce::String(effect.maximumObservedCutDb(), 1) + " dB" : u("峰值保持 —"),
        layout.reductionMaximum, 11, available ? hifi::accent : hifi::muted);
    auto status = available ? u("暂无新处理帧 · 保留最近读数") : u("等待实际处理帧");
    if (current)
    {
        // Use the same pre-Mix band observations as the trace. The peak hold
        // above can stay high long after the last envelope has released.
        const float cut = *std::max_element(value.cutDb.begin(), value.cutDb.end());
        const bool zeroDepth = plain(processor, "depth") == 0;
        const auto amount = cut > 0 && cut < .05f ? juce::String("< 0.1") : juce::String(cut, 1);
        status = u("当前最大 ") + amount + " dB";
        if (zeroDepth) status += cut > 0 ? u(" · 释放中") : u(" · 深度为零");
        else if (plain(processor, "mix") == 0 && plain(processor, "delta") == 0)
            status += u(" · 原声试听");
    }
    hifi::screenLabel(g, status, layout.reductionStatus, 10, current ? hifi::accent : hifi::muted);
    const auto plot = layout.reductionPlot;
    const double top = value.sampleRate > 0 ? std::min(20000., double(value.sampleRate) * .5) : 20000.;
    for (int cut : {0, 3, 6, 9, 12})
    {
        const float y = plot.getY() + plot.getHeight() * float(cut) / 12;
        hifi::screenLine(g, plot.getX(), float(int(y)), plot.getRight(), float(int(y)), hifi::muted.withAlpha(.16f));
        hifi::screenLabel(g, juce::String(-cut), {int(plot.getX()) - 33, int(y) - 5, 26, 11}, 9, hifi::muted);
    }
    for (const auto& tick : spectralFrequencyTicks(plot, top))
        if (tick.text)
        {
            hifi::screenLine(g, float(tick.x), plot.getY(), float(tick.x), plot.getBottom(), hifi::muted.withAlpha(.12f));
            hifi::screenText(g, tick.text, tick.label.translated(0, 1), 9, hifi::muted, juce::Justification::centred);
        }
    if (available)
    {
        juce::Path curve;
        curve.startNewSubPath(plot.getX(), plot.getY());
        for (int i = 0; i < SpectralProcessor::displayBands; ++i)
            curve.lineTo(plot.getX() + plot.getWidth() * (float(i) + .5f) / SpectralProcessor::displayBands,
                plot.getY() + plot.getHeight() * juce::jlimit(0.0f, 12.0f, value.cutDb[size_t(i)]) / 12);
        curve.lineTo(plot.getRight(), plot.getY());
        auto fill = curve; fill.closeSubPath();
        g.setGradientFill(juce::ColourGradient(hifi::accent.withAlpha(current ? .05f : .02f), plot.getX(), plot.getY(),
            hifi::accent.withAlpha(current ? .35f : .10f), plot.getX(), plot.getBottom(), false));
        g.fillPath(fill);
        hifi::screenPath(g, curve, hifi::accent.withAlpha(current ? 1.0f : .35f), 1.7f);
    }
    const float protectedLow=plain(processor,"protectLowHz"), protectedHigh=plain(processor,"protectHighHz");
    const bool protectedBand=plain(processor,"protectEnabled")!=0, valid=protectedLow<protectedHigh;
    hifi::screenLabel(g,valid?juce::String(protectedLow,0)+"–"+juce::String(protectedHigh,0)+" Hz"
        :u("低限须小于高限"),layout.protectValue,10,!valid?juce::Colour(0xffe59480):protectedBand?hifi::accent:hifi::muted);
}
void BuiltinEditor::paintSpectralGroups(juce::Graphics& g)
{
    const juce::Colour ink(0xff323b3b);
    const auto layout = spectralLayout();
    bool intersects = !spectralAdvanced && g.clipRegionIntersects(layout.summary.expanded(2));
    for (const auto& area : spectralAdvanced ? layout.groups : layout.hints)
        intersects |= g.clipRegionIntersects(area.expanded(2));
    if (!intersects) return;
    auto legend = [&](const juce::String& text, juce::Rectangle<int> box, float size)
    { if (g.clipRegionIntersects(box.expanded(2)))
        engrave(g, text, box.toFloat(), juce::Font(juce::FontOptions(size)), ink, juce::Justification::centredLeft); };
    if (!spectralAdvanced)
    {
        const char* hints[] = {"越大，共振削减越强", "任何频点最多压低这么多", "越高，只处理更突出的尖峰"};
        for (int i = 0; i < 3; ++i)
            legend(u(hints[i]), layout.hints[size_t(i)], 11);
        legend(u("处理范围 ") + juce::String(plain(processor,"lowHz"),0) + "–" + juce::String(plain(processor,"highHz"),0) + " Hz",
            layout.summary.withHeight(20), 13);
        legend(u("起音 ") + juce::String(plain(processor,"attack"),0) + u(" ms · 释放 ") + juce::String(plain(processor,"release"),0)
            + u(" ms · 联动 ") + juce::String(plain(processor,"stereoLink"),0) + "%", layout.summary.withY(layout.summary.getY()+24).withHeight(20), 12);
        legend(u("精细调音可调整范围、响应与局部敏感度；当前设置一直保留。"),
            layout.summary.withY(layout.summary.getY()+48).withHeight(20), 11);
        return;
    }
    const char* titles[] = {"范围 · RANGE", "响应与联动 · RESPONSE", "局部关注 · FOCUS"};
    for (size_t i = 0; i < layout.groups.size(); ++i)
    {
        legend(u(titles[i]), layout.groups[i], 11);
        const auto line = layout.groups[i]; g.setColour(ink.withAlpha(.16f));
        g.drawHorizontalLine(line.getBottom()-1, float(line.getX()), float(line.getRight()));
    }
}
void BuiltinEditor::paintSpectralFocus(juce::Graphics& g)
{
    const auto layout = spectralLayout();
    if (!g.clipRegionIntersects(layout.focus.expanded(4))) return;
    hifi::lacquerGlass(g, layout.focus.toFloat(), 4);
    hifi::screenLabel(g, u("FOCUS · 敏感度 / 非音频 EQ"), layout.focusTitle, 10, hifi::accent);
    const auto display = static_cast<SpectralProcessor&>(processor).reductionDisplay();
    const double top = display.sampleRate > 0 ? std::min(20000., double(display.sampleRate) / 2.) : 20000.;
    const float centre = plain(processor, "focusHz"), width = plain(processor, "focusWidthOct"), gain = plain(processor, "focusGainDb");
    hifi::screenLabel(g, juce::String(centre, 0) + " Hz / " + juce::String(width, 2) + " oct / "
        + (gain > 0 ? "+" : "") + juce::String(gain, 2) + " dB"
        + (centre > top ? u(" · 屏外中心") : juce::String()), layout.focusValue, 10, hifi::accent);
    const auto area = layout.focusPlot;
    hifi::screenLine(g, area.getX(), area.getCentreY(), area.getRight(), area.getCentreY(), hifi::muted.withAlpha(.25f));
    hifi::screenLabel(g, "+12", {int(area.getX())-35, int(area.getY())-5, 29, 13}, 8, hifi::muted);
    hifi::screenLabel(g, "-12", {int(area.getX())-35, int(area.getBottom())-8, 29, 13}, 8, hifi::muted);
    juce::Path curve;
    for (int i = 0; i <= 256; ++i)
    {
        const double hz = 20. * std::pow(top / 20., double(i) / 256.);
        const double db = SpectralProcessor::focusSensitivityDb(hz, centre, width, gain);
        if (!std::isfinite(db)) return;
        const float x = area.getX() + area.getWidth() * float(i) / 256;
        const float y = area.getCentreY() - float(db) * area.getHeight() / 24;
        if (i == 0) curve.startNewSubPath(x, y); else curve.lineTo(x, y);
    }
    hifi::screenPath(g, curve, gain == 0 ? hifi::muted : hifi::accent, 1.6f);
    const auto point = spectralFocus->point() + spectralFocus->getPosition().toFloat();
    const bool focused = spectralFocus->hasKeyboardFocus(false);
    g.setColour(hifi::accent.withAlpha(focused ? .22f : .12f)); g.fillEllipse(point.x - 7, point.y - 7, 14, 14);
    g.setColour(hifi::base); g.fillEllipse(point.x - 5, point.y - 5, 10, 10);
    juce::Path marker; marker.addEllipse(point.x - 5, point.y - 5, 10, 10);
    hifi::screenPath(g, marker, hifi::accent, focused ? 2.f : 1.4f);
    for (const auto& tick : spectralFrequencyTicks(area, top))
        if (tick.text) hifi::screenText(g, tick.text, tick.label, 8, hifi::muted, juce::Justification::centred);
}
std::array<BuiltinEditor::SpectralFrequencyTick, 5> BuiltinEditor::spectralFrequencyTicks(juce::Rectangle<float> plot, double top)
{
    constexpr std::array<double, 5> frequencies{20, 100, 1000, 10000, 20000};
    constexpr std::array<const char*, 5> labels{"20", "100", "1k", "10k", "20k"};
    std::array<SpectralFrequencyTick, 5> ticks{};
    const auto logSpan = std::log(top / frequencies.front());
    for (size_t index = 0; index < ticks.size() && frequencies[index] <= top; ++index)
    {
        const int x = juce::roundToInt(plot.getX() + plot.getWidth() * std::log(frequencies[index] / frequencies.front()) / logSpan);
        // The display's side margins accommodate half a label beyond the
        // plot, keeping the end ticks aligned without cramming text inboard.
        ticks[index] = {x, labels[index], {x - 10, int(plot.getBottom()), 20, 11}};
    }
    return ticks;
}
juce::Rectangle<float> BuiltinEditor::shelfPlot() const { return {78,421,float(getWidth()-118),129}; }
juce::Rectangle<int> BuiltinEditor::shelfResponseBounds() const
{
    // The last frequency label extends 23 px beyond the plot, plus its halo.
    return {32, 379, getWidth() - 48, 213};
}
BuiltinEditor::ShelfResponse BuiltinEditor::shelfResponse() const
{
    const auto& shelf = static_cast<QShelfProcessor&>(processor);
    return {shelf.settings(), shelf.sampleRate(), shelfPlot()};
}
juce::Point<float> BuiltinEditor::ShelfResponse::point() const
{
    const auto top = std::min(20000., .45 * rate());
    return {area.getX() + float(std::log(std::min(double(settings.frequencyHz),top)/20.)/std::log(top/20.))*area.getWidth(),
        area.getCentreY() - settings.gainDb/144.f*area.getHeight()};
}
juce::Point<float> BuiltinEditor::shelfPoint() const
{
    if (!dynamic_cast<QShelfProcessor*>(&processor)) return {};
    return shelfResponse().point();
}
juce::Rectangle<int> BuiltinEditor::basicDisplayBounds() const
{
    const auto kind = basicKindOf(processor);
    if (kind == BasicKind::warmth || kind == BasicKind::trim)
    {
        // Leave both the engraved name and the dial's full hit area clear.
        if (getHeight() > 300 || getHeight() < 230 || getWidth() < 654) return {};
        return {174, 44, getWidth() - 450, getHeight() - 88};
    }
    const auto plot = highPassPlot();
    if (plot.isEmpty()) return {};
    return juce::Rectangle<float>(plot.getX() - 6.f, plot.getY() - 26.f, plot.getWidth() + 12.f,
        getHeight() <= 300 ? plot.getHeight() + 68.f : 260.f).getSmallestIntegerContainer();
}
BuiltinEditor::TrimReadout BuiltinEditor::trimReadout() const
{
    // Sample the target once so an automation update cannot split the two
    // readings across different parameter values. This is not an output meter.
    const float db = static_cast<const Builtin&>(processor).amount->get();
    return {db, u("×") + juce::String(juce::Decibels::decibelsToGain(db), 3)};
}

void BuiltinEditor::paintTrimScale(juce::Graphics& g, bool fixedLayer) const
{
    const auto screen = basicDisplayBounds();
    if (screen.isEmpty() || !g.clipRegionIntersects(screen)) return;
    // Give everyday +/-6 dB moves room around the centre detent. The last
    // attenuation sectors compress progressively but retain the full range.
    constexpr std::array<int, 7> marks{-60, -18, -6, 0, 6, 12, 18};
    constexpr float step = juce::MathConstants<float>::pi / 8.f;
    const auto glass = screen.reduced(15, 9);
    auto footer = screen.reduced(15, 9).removeFromBottom(juce::jmin(42, screen.getHeight() / 4));
    const juce::Point<float> pivot(float(screen.getCentreX()), float(footer.getY() - 13));
    const float radius = juce::jmin(float(screen.getWidth()) * .39f, pivot.y - float(screen.getY() + 18));
    const auto point = [&](float index, float r)
    {
        const auto angle = (index - 3.f) * step;
        return pivot.translated(r * std::sin(angle), -r * std::cos(angle));
    };
    const auto pale = juce::Colour(0xffbdcace), cyan = juce::Colour(0xff77dace), amber = juce::Colour(0xffffb66b);
    if (fixedLayer)
    {
        hifi::lacquerGlass(g, screen.toFloat(), 4.f);
        for (int i = 0; i < 7; ++i)
        {
            const auto db = marks[size_t(i)];
            const auto ink = db > 0 ? amber : db < 0 ? pale : hifi::ink;
            const auto label = juce::String(db > 0 ? "+" : "") + juce::String(db);
            hifi::screenText(g, label, juce::Rectangle<int>(32, 17).withCentre(point(float(i), radius).roundToInt()),
                13.f, ink, juce::Justification::centred);
            g.setColour(ink);
            g.drawLine({point(float(i), radius - 11.f), point(float(i), radius - 20.f)}, i == 3 ? 2.f : 1.4f);
            if (i == 6) break;
            g.setColour(ink.withAlpha(.57f));
            const int divisions = i == 0 ? 7 : 6;
            for (int j = 1; j < divisions; ++j)
            {
                const float index = float(i) + float(j) / float(divisions);
                g.drawLine({point(index, radius - 13.f), point(index, radius - 17.f)}, 1.f);
            }
        }
        juce::Path track;
        track.addCentredArc(pivot.x, pivot.y, radius - 23.f, radius - 23.f, 0.f, -3.f * step, 3.f * step, true);
        hifi::screenPath(g, track, pale.withAlpha(.36f), 1.2f);
        hifi::screenText(g, u("增益 dB"), {glass.getX(), int(pivot.y) - 13, 65, 18}, 12.f, pale);
        g.setColour(pale.withAlpha(.24f));
        g.drawHorizontalLine(footer.getY() - 2, float(footer.getX()), float(footer.getRight()));
        return;
    }
    const auto [db, amplitude] = trimReadout();
    int i = 0;
    while (i < 5 && db > marks[size_t(i + 1)]) ++i;
    const float index = float(i) + (db - marks[size_t(i)]) / float(marks[size_t(i + 1)] - marks[size_t(i)]);
    const auto ink = db > .004f ? amber : db < -.004f ? cyan : hifi::ink;
    const auto tip = point(index, radius - 16.f);
    hifi::screenLine(g, pivot.x, pivot.y, tip.x, tip.y, ink, 1.9f);
    g.setColour(ink); g.fillEllipse(juce::Rectangle<float>(8.f, 8.f).withCentre(pivot));
    g.setColour(juce::Colour(0xff232624)); g.fillEllipse(juce::Rectangle<float>(4.f, 4.f).withCentre(pivot));
    hifi::screenText(g, u(db > .004f ? "振幅增大" : db < -.004f ? "振幅减小" : "振幅不变"),
        footer.removeFromLeft(68), 15.f, ink);
    hifi::screenText(g, amplitude, footer, 26.f, ink, juce::Justification::centredRight);
}

const BuiltinEditor::WarmthCycle& BuiltinEditor::warmthInput()
{
    static const auto input = []
    {
        WarmthCycle cycle{};
        const auto peak = juce::Decibels::decibelsToGain(-12.f);
        for (size_t i = 0; i < cycle.size(); ++i)
            cycle[i] = peak * float(std::sin(juce::MathConstants<double>::twoPi * double(i) / double(cycle.size() - 1)));
        return cycle;
    }();
    return input;
}
BuiltinEditor::WarmthCycle BuiltinEditor::warmthOutput() const
{
    // The steady-state transfer in Builtin::processBlock, applied only to
    // reference samples. No capture, smoothing state or audio callback here.
    const auto drive = static_cast<const Builtin&>(processor).amount->get();
    const float normalisation = std::tanh(drive);
    auto cycle = warmthInput();
    for (auto& x : cycle) x = std::tanh(x * drive) / normalisation;
    return cycle;
}
void BuiltinEditor::paintWarmthExample(juce::Graphics& g, bool fixedLayer) const
{
    const auto screen = basicDisplayBounds();
    if (screen.isEmpty() || !g.clipRegionIntersects(screen)) return;
    const auto plot = screen.reduced(15, 41).toFloat();
    const auto grey = juce::Colour(0xffb4bec1), amber = juce::Colour(0xffffb56f);
    const auto trace = [&](const WarmthCycle& samples, juce::Colour ink, float width)
    {
        juce::Path path;
        path.preallocateSpace(int(samples.size() * 3));
        for (size_t i = 0; i < samples.size(); ++i)
        {
            const float x = plot.getX() + plot.getWidth() * float(i) / float(samples.size() - 1);
            const float y = plot.getCentreY() - samples[i] * plot.getHeight() * .5f;
            if (i == 0) path.startNewSubPath(x, y);
            else path.lineTo(x, y);
        }
        hifi::screenPath(g, path, ink, width);
    };
    auto legend = screen.reduced(15, 10).removeFromBottom(21);
    const auto inputLegend = legend.removeFromLeft(legend.getWidth() / 2);
    if (fixedLayer)
    {
        hifi::lacquerGlass(g, screen.toFloat(), 4.f);
        auto header = screen.reduced(15, 10).removeFromTop(21);
        hifi::screenText(g, u("波形示例"), header.removeFromLeft(86), 15.f, hifi::ink);
        hifi::screenText(g, u("峰值 dBFS"), header, 12.f, grey, juce::Justification::centredRight);
        for (int i = 0; i <= 8; ++i)
        {
            g.setColour(grey.withAlpha(i == 4 ? .26f : .11f));
            g.drawVerticalLine(juce::roundToInt(plot.getX() + plot.getWidth() * i / 8.f), plot.getY(), plot.getBottom());
            if (i % 2 == 0)
                g.drawHorizontalLine(juce::roundToInt(plot.getY() + plot.getHeight() * i / 8.f), plot.getX(), plot.getRight());
        }
        trace(warmthInput(), grey, 1.25f);
        hifi::screenText(g, u("输入 −12.0"), inputLegend, 13.5f, grey);
        return;
    }
    const auto output = warmthOutput();
    trace(output, amber, 1.8f);
    const auto peak = output[(output.size() - 1) / 4];
    const auto level = juce::String(juce::Decibels::gainToDecibels(peak), 1).replace("-", u("−"));
    hifi::screenText(g, u("输出 ") + level, legend, 13.5f, amber, juce::Justification::centredRight);
}
static double highPassTop(double rate) { return std::max(21.0, std::min(20000.0, .48 * (rate > 0 ? rate : 48000.0))); }
double BuiltinEditor::highPassRate() const
{
    const auto* basic = dynamic_cast<Builtin*>(&processor);
    return basic ? basic->responseSampleRate() : 0.0;
}
juce::Rectangle<float> BuiltinEditor::highPassPlot() const
{
    const auto* basic = dynamic_cast<Builtin*>(&processor);
    if (!basic || !basic->amount || basicKindOf(processor) != BasicKind::highPass) return {};
    if (getHeight() <= 300)
    {
        const float right = float(getWidth()) - 280.f;
        return right - 252.f < 120.f ? juce::Rectangle<float>() : juce::Rectangle<float>(252.f,40.f,right-252.f,172.f);
    }
    const float left = 296.0f, right = float(getWidth()) - 52.0f;
    return right - left < 120.0f ? juce::Rectangle<float>() : juce::Rectangle<float>(left, 168.0f, right - left, 172.0f);
}
static double highPassTargetDb(double hz, double cutoff, double sampleRate)
{
    const double rate = sampleRate > 0 ? sampleRate : 48000.0;
    // The audio recurrence's own float coefficient: y = alpha * (prevY + x - prevX).
    const double alpha = double(static_cast<float>(rate / (rate + 2.0 * juce::MathConstants<double>::pi * cutoff)));
    const double s = std::sin(juce::MathConstants<double>::pi * hz / rate), edge = 4.0 * alpha * s * s;
    return 10.0 * std::log10(std::max(alpha * edge / ((1.0 - alpha) * (1.0 - alpha) + edge), 1e-300));
}
double BuiltinEditor::highPassResponseDb(double hz) const
{
    const auto* basic = dynamic_cast<Builtin*>(&processor);
    return basic && basic->amount ? highPassTargetDb(hz, basic->amount->get(), highPassRate()) : -48.0;
}
juce::Point<float> BuiltinEditor::highPassPoint() const
{
    const auto area = highPassPlot(); const auto* basic = dynamic_cast<Builtin*>(&processor);
    if (area.isEmpty() || !basic) return {};
    const double rate = highPassRate(), cutoff = basic->amount->get();
    const double top = highPassTop(rate), hz = juce::jlimit(20.0, top, cutoff);
    const double db = juce::jlimit(-48.0, 0.0, highPassTargetDb(hz, cutoff, rate));
    return {area.getX() + float(std::log(hz / 20.0) / std::log(top / 20.0)) * area.getWidth(), area.getY() + float(-db / 48.0) * area.getHeight()};
}
void BuiltinEditor::paintHighPassResponse(juce::Graphics& g)
{
    const auto area = highPassPlot(); const auto* basic = dynamic_cast<Builtin*>(&processor);
    if (area.isEmpty() || !basic) return;
    const double rate = highPassRate(), top = highPassTop(rate), cutoff = basic->amount->get();
    const auto trace = juce::Colour(0xff8db58f), copper = juce::Colour(0xffd0905c);
    auto xAt = [&](double hz) { return area.getX() + float(std::log(juce::jlimit(20.0, top, hz) / 20.0) / std::log(top / 20.0)) * area.getWidth(); };
    auto yAt = [&](double db) { return area.getY() + float(-juce::jlimit(-48.0, 0.0, db) / 48.0) * area.getHeight(); };
    // An exposed sliver can see a rate transition before the next poll.
    // Refresh the whole display once even if the rate changes back by then.
    if (observedHighPassRate != rate) observedHighPassRate.reset();
    hifi::lacquerGlass(g, basicDisplayBounds().toFloat(), 3.f);
    g.saveState(); g.reduceClipRegion(area.toNearestInt());
    g.setColour(trace.withAlpha(.14f));
    for (const double db : {-12.0, -24.0, -36.0}) g.fillRect(area.getX(), yAt(db), area.getWidth(), 1.0f);
    for (const double hz : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0})
        if (hz < top) g.fillRect(xAt(hz), area.getY(), 1.0f, area.getHeight());
    g.setColour(copper.withAlpha(.30f)); g.fillRect(xAt(cutoff), area.getY(), 1.0f, area.getHeight());
    juce::Path curve;
    for (int i = 0; i <= 160; ++i)
    {
        const double hz = 20.0 * std::pow(top / 20.0, double(i) / 160.0);
        const float x = area.getX() + area.getWidth() * float(i) / 160.0f, y = yAt(highPassTargetDb(hz, cutoff, rate));
        if (i == 0) curve.startNewSubPath(x, y); else curve.lineTo(x, y);
    }
    g.setColour(trace.withAlpha(.16f)); g.strokePath(curve, juce::PathStrokeType(4.5f));
    g.setColour(trace); g.strokePath(curve, juce::PathStrokeType(1.6f));
    const auto hzAtHandle = juce::jlimit(20.0, top, cutoff);
    const juce::Point<float> handle{xAt(hzAtHandle), yAt(highPassTargetDb(hzAtHandle, cutoff, rate))};
    g.setColour(copper.withAlpha(.20f)); g.fillEllipse(juce::Rectangle<float>(20.0f, 20.0f).withCentre(handle));
    g.setColour(copper); g.fillEllipse(juce::Rectangle<float>(8.0f, 8.0f).withCentre(handle));
    g.restoreState();
    for (const double db : {-12.0, -24.0, -36.0, -48.0})
        hifi::screenLabel(g, juce::String(int(db)), {int(area.getRight()) - 28, int(yAt(db)) - 12, 26, 11}, 8, hifi::muted);
    hifi::screenLabel(g, u("目标响应 / TARGET"), {int(area.getX()) + 6, int(area.getY()) - 20, 140, 13}, 9, hifi::muted);
    hifi::screenLabel(g, "0 dB", {int(area.getRight()) - 38, int(area.getY()) + 3, 36, 11}, 8, hifi::muted);
    for (const double hz : {100.0, 1000.0, 10000.0})
        if (hz < top) hifi::screenLabel(g, hz < 1000 ? juce::String(int(hz)) : juce::String(int(hz / 1000)) + "k", {int(xAt(hz)) - 15, int(area.getBottom()) + 4, 34, 13}, 8, hifi::muted);
    const double fs = rate > 0 ? rate : 48000.0;
    const auto khz = juce::String(fs / 1000.0, 3).trimCharactersAtEnd("0").trimCharactersAtEnd(".");
    hifi::screenLabel(g, juce::String(int(std::lround(cutoff))) + u(" Hz · ") + juce::String(highPassTargetDb(cutoff, cutoff, rate), 1) + u(" dB · ")
            + khz + (rate > 0 ? u(" kHz") : u(" kHz 预览 · 未准备")),
        {int(area.getX()), int(area.getBottom()) + 22, int(area.getWidth()), 14}, 9, rate > 0 ? hifi::muted : copper);
}
void BuiltinEditor::endShelfDrag()
{
    if (!shelfDragging) return;
    for (auto* p : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged
            && (ranged->getParameterID()=="frequencyHz" || ranged->getParameterID()=="gainDb")) ranged->endChangeGesture();
    shelfDragging=false; setMouseCursor(juce::MouseCursor::NormalCursor);
}
void BuiltinEditor::endHighPassDrag()
{
    if (!highPassDragging) return;
    if (auto* basic = dynamic_cast<Builtin*>(&processor); basic && basic->amount) basic->amount->endChangeGesture();
    highPassDragging = false; setMouseCursor(juce::MouseCursor::NormalCursor);
}
void BuiltinEditor::mouseDown(const juce::MouseEvent& event)
{
    endShelfDrag();
    endHighPassDrag();
    if (event.mods.isLeftButtonDown() && !highPassPlot().isEmpty() && event.position.getDistanceFrom(highPassPoint()) <= 20)
    {
        dynamic_cast<Builtin*>(&processor)->amount->beginChangeGesture(); highPassDragging = true;
        setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
        return;
    }
    if (!dynamic_cast<QShelfProcessor*>(&processor) || !event.mods.isLeftButtonDown()
        || event.position.getDistanceFrom(shelfPoint())>20) return;
    shelfDragging=true;
    for (auto* p : processor.getParameters())
        if (auto* ranged=dynamic_cast<juce::RangedAudioParameter*>(p); ranged
            && (ranged->getParameterID()=="frequencyHz" || ranged->getParameterID()=="gainDb")) ranged->beginChangeGesture();
    setMouseCursor(juce::MouseCursor::DraggingHandCursor);
}
void BuiltinEditor::mouseDrag(const juce::MouseEvent& event)
{
    if (highPassDragging)
    {
        auto* basic = dynamic_cast<Builtin*>(&processor); const auto area = highPassPlot();
        if (!basic || area.isEmpty()) return;
        const double top = highPassTop(highPassRate()), t = juce::jlimit(0.0, 1.0, double((event.position.x - area.getX()) / area.getWidth()));
        const float hz = juce::jlimit(basic->amount->range.start, basic->amount->range.end, float(20.0 * std::pow(top / 20.0, t)));
        basic->amount->setValueNotifyingHost(basic->amount->convertTo0to1(hz)); // the attachment refreshes the dial and plot
        return;
    }
    if (!shelfDragging) return;
    const auto response = shelfResponse();
    const auto area = response.area;
    const auto top = std::min(20000., .45 * response.rate());
    const float hz=float(20*std::pow(top/20.,juce::jlimit(0.,1.,double((event.position.x-area.getX())/area.getWidth()))));
    const float gain=juce::jlimit(-12.f,12.f,(area.getCentreY()-event.position.y)/area.getHeight()*144.f);
    {
        const juce::ScopedValueSetter<bool> group(writingShelfGroup, true);
        for(auto* p:processor.getParameters()) if(auto* ranged=dynamic_cast<juce::RangedAudioParameter*>(p))
        {
            if(ranged->getParameterID()=="frequencyHz")ranged->setValueNotifyingHost(ranged->convertTo0to1(hz));
            if(ranged->getParameterID()=="gainDb")ranged->setValueNotifyingHost(ranged->convertTo0to1(gain));
        }
    }
    refreshShelfPresentation();
}
void BuiltinEditor::mouseUp(const juce::MouseEvent&) { endShelfDrag(); endHighPassDrag(); }
void BuiltinEditor::mouseDoubleClick(const juce::MouseEvent& event)
{
    if (event.mods.isLeftButtonDown() && !highPassPlot().isEmpty() && event.position.getDistanceFrom(highPassPoint()) <= 20)
    {
        endHighPassDrag();
        auto* amount = dynamic_cast<Builtin*>(&processor)->amount;
        auto& parameter = static_cast<juce::AudioProcessorParameter&>(*amount);
        amount->beginChangeGesture(); amount->setValueNotifyingHost(parameter.getDefaultValue()); amount->endChangeGesture();
        return;
    }
    if(dynamic_cast<QShelfProcessor*>(&processor) && event.position.getDistanceFrom(shelfPoint())<=20)
    { endShelfDrag(); writePlain(processor,"gainDb",0); }
}
void BuiltinEditor::paintShelfResponse(juce::Graphics& g, const ShelfResponse& response)
{
    const auto& settings = response.settings;
    const double preparedRate = response.preparedRate, rate = response.rate();
    const double top=std::min(20000.,.45*rate);
    const auto area = response.area;
    hifi::inset(g,{32,379,getWidth()-64,213});
    hifi::screenLabel(g,"TARGET FREQUENCY RESPONSE / dB",{50,389,390,18},10,hifi::accent);
    hifi::screenLabel(g,preparedRate>0?juce::String(rate/1000,1)+u(" kHz · 已准备参考率")
        :u("48 kHz 预览 · 尚未准备"),{getWidth()-300,389,250,18},10,hifi::muted);
    const auto x=[&](double hz){return area.getX()+float(std::log(hz/20)/std::log(top/20))*area.getWidth();};
    const auto y=[&](double db){return area.getCentreY()-float(db/36)*area.getHeight()*.5f;};
    for(int db:{-36,-24,-12,0,12,24,36})
    {
        hifi::screenLine(g, area.getX(), float(int(y(db))), area.getRight(), float(int(y(db))),
            db ? hifi::muted.withAlpha(.12f) : hifi::accent.withAlpha(.35f));
        hifi::screenLabel(g,(db>0?"+":"")+juce::String(db),{42,int(y(db))-7,31,14},9,hifi::muted);
    }
    for(double hz:{20.,50.,100.,200.,500.,1000.,2000.,5000.,10000.,20000.})
        if(hz<=top)
        {
            hifi::screenLine(g, float(int(x(hz))), area.getY(), float(int(x(hz))), area.getBottom(), hifi::muted.withAlpha(.12f));
            hifi::screenLabel(g,hz<1000?juce::String(int(hz)):juce::String(int(hz/1000))+"k",{int(x(hz))-12,554,35,14},9,hifi::muted);
        }
    if(top<20000)
        hifi::screenLabel(g,juce::String(top/1000,1)+"k",{getWidth()-83,554,45,14},9,hifi::muted);
    if (cachedShelfResponse != response)
    {
        const auto c = QShelfKernel::coefficients(settings, rate);
        shelfCurve.clear();
        shelfCurveValid = std::isfinite(c.b0);
        shelfCurveClipped = false;
        for (int point = 0; shelfCurveValid && point <= 512; ++point)
        {
            const double hz=20*std::pow(top/20,double(point)/512);
            const auto z=std::polar(1.,-2*juce::MathConstants<double>::pi*hz/rate);
            const auto magnitude=std::abs((c.b0+c.b1*z+c.b2*z*z)/(1.+c.a1*z+c.a2*z*z));
            const double db=20*std::log10(magnitude);
            if (!std::isfinite(db)) { shelfCurveValid = false; break; }
            shelfCurveClipped |= std::abs(db) > 36;
            const juce::Point<float> p(x(hz),y(juce::jlimit(-36.,36.,db)));
            if (point == 0) shelfCurve.startNewSubPath(p); else shelfCurve.lineTo(p);
        }
        cachedShelfResponse = response;
    }
    if (shelfCurveValid)
    {
        juce::Graphics::ScopedSaveState saved(g);g.reduceClipRegion(area.toNearestInt());
        auto fill=shelfCurve;fill.lineTo(area.getRight(),y(0));fill.lineTo(area.getX(),y(0));fill.closeSubPath();
        g.setColour(hifi::accent.withAlpha(.08f));g.fillPath(fill);
        hifi::screenPath(g, shelfCurve, hifi::accent, 1.8f);
        const float markerX = float(int(x(std::min(double(settings.frequencyHz),top))));
        hifi::screenLine(g, markerX, area.getY(), markerX, area.getBottom(), hifi::accent.withAlpha(.25f));
        const auto point = response.point();
        g.setColour(hifi::accent.withAlpha(.12f));g.fillEllipse(point.x-12,point.y-12,24,24);
        g.setColour(hifi::accent);g.fillEllipse(point.x-5,point.y-5,10,10);
        g.setColour(hifi::base);g.fillEllipse(point.x-2,point.y-2,4,4);
    }
    hifi::screenLabel(g,!shelfCurveValid?u("目标参数无效 · 无法绘制响应")
        :u("拖点：频率 / 增益 · 双击归零 · Q 由旋钮调整")+(shelfCurveClipped?u(" · 超出 ±36 dB 图幅"):juce::String()),
        {50,572,getWidth()-100,16},9,shelfCurveValid?hifi::muted:juce::Colour(0xffe59480));
}
void BuiltinEditor::paintColour(juce::Graphics& g)
{
    g.fillAll(hifi::base);
    if (getWidth() <= 0 || getHeight() <= 0) return;
    const auto layout = colourLayout();
    if (!fascia.isValid() || fascia.getWidth() != getWidth() * 2 || fascia.getHeight() != getHeight() * 2)
    {
        fascia = juce::Image(juce::Image::ARGB, getWidth() * 2, getHeight() * 2, true);
        juce::Graphics surface(fascia); surface.addTransform(juce::AffineTransform::scale(2.f));
        hifi::controlFascia(surface, getLocalBounds().reduced(10), true);
        std::vector<ColourColumn> columns;
        for (auto& knob : knobs)
        {
            const auto id = knob->getComponentID(); juce::Rectangle<int> dial, readout;
            knob->faceGeometry(dial, readout);
            columns.push_back({id == "knob:drive" || id == "knob:bias" ? 1 : 2, knob->getBounds(), dial, readout});
        }
        colourFascia(surface, getLocalBounds().reduced(10), columns, layout.rms, layout.dry.getY());
    }
    g.drawImage(fascia, getLocalBounds().toFloat());
    auto& colour = static_cast<ColorProcessor&>(processor);
    hifi::label(g, u("谐波染色"), layout.title, 24);
    hifi::label(g, u("过采样"), layout.qualityLabel, 12, hifi::muted);
    hifi::inset(g, layout.latency);
    const auto delay = colour.isPrepared() && colour.getSampleRate() > 0
        ? juce::String(colour.getLatencySamples()) + u(" 帧 / ") + juce::String(colour.getLatencySamples() * 1000. / colour.getSampleRate(), 2) + " ms"
        : u("准备后显示");
    hifi::screenLabel(g, u("本机报告延迟：") + delay, layout.latency.reduced(8, 0), 12, hifi::muted);
    hifi::inset(g, layout.rms);
    hifi::screenLabel(g, matchNote, layout.match, 11, hifi::muted);
    hifi::label(g, u("仅本机当前窗口 · RMS 电平对齐，非感知响度 · 应用后重新测量"), layout.matchScope, 10, hifi::muted);
    hifi::inset(g, layout.mix);
    const auto mix = plain(processor, "mix");
    hifi::screenLabel(g, mix != 0 ? u("当前染色比例 ") + juce::String(mix * 100.f, 1) + "%"
        : comparisonReturn ? u("染色已关 · 可恢复至 ") + juce::String(comparisonMix * 100.f, 1) + "%"
                           : u("染色已关 · 调高染色比例即可开启"),
        layout.mix.reduced(8, 0), 13, mix == 0 ? hifi::accent : hifi::muted);
    hifi::label(g, u("关闭染色后，输出微调仍生效，处理延迟保持不变。"), layout.note, 10, hifi::muted);
}
juce::String BuiltinEditor::compressorReductionText() const
{
    const auto& compressor = static_cast<const CompressorProcessor&>(processor);
    return compressor.processingFailed() ? u("处理异常") : !compressor.isPrepared() ? u("未运行")
        : !compressor.hasOutputObservation() ? u("等待音频") : juce::String(compressor.gainReductionDb(), 2) + " dB";
}
void BuiltinEditor::paintCompressor(juce::Graphics& g)
{
    g.fillAll(hifi::base);
    if (getWidth() <= 0 || getHeight() <= 0) return;
    if (!fascia.isValid() || fascia.getWidth() != getWidth() * 2 || fascia.getHeight() != getHeight() * 2)
    {
        fascia = juce::Image(juce::Image::ARGB, getWidth() * 2, getHeight() * 2, true);
        juce::Graphics surface(fascia); surface.addTransform(juce::AffineTransform::scale(2.f));
        hifi::controlFascia(surface, getLocalBounds().reduced(10), false);
    }
    g.drawImage(fascia, getLocalBounds().toFloat());
    const auto layout = compressorLayout();
    const auto& compressor = static_cast<const CompressorProcessor&>(processor);
    const auto settings = compressor.settings();
    hifi::label(g, u("立体声压缩 · COMPRESSOR"), layout.title, 22);
    hifi::inset(g, layout.reduction);
    hifi::screenLabel(g, u("增益削减 GR · 上块湿声最大值"), layout.reductionTitle, 11, hifi::muted);
    hifi::screenLabel(g, compressorReductionText(), layout.reductionValue, 22, hifi::accent);
    hifi::screenLabel(g, settings.detectorHighpassHz > 0
        ? u("检测高通 ") + juce::String(juce::roundToInt(settings.detectorHighpassHz)) + u(" Hz · 左右峰值联动")
        : u("全频检测 · 左右峰值联动"), layout.detector, 11, hifi::muted);
    hifi::inset(g, layout.plot);
    hifi::screenLabel(g, settings.detectorHighpassHz > 0 ? u("检测支路目标 / dBFS") : u("静态输入 → 输出 / dBFS"),
        layout.plotTitle, 11, hifi::accent);
    const auto area = layout.transfer;
    const auto x = [&](double db) { return area.getX() + float((db + 72) / 72) * area.getWidth(); };
    const auto y = [&](double db) { return area.getBottom() - float((db + 72) / 84) * area.getHeight(); };
    for (int db : {-72, -48, -24, 0})
    {
        hifi::screenLine(g, x(db), area.getY(), x(db), area.getBottom(), hifi::muted.withAlpha(.12f));
        hifi::screenLabel(g, juce::String(db), {int(x(db)) - 14, int(area.getBottom()) + 4, 28, 14}, 10, hifi::muted);
        hifi::screenLine(g, area.getX(), y(db), area.getRight(), y(db), hifi::muted.withAlpha(.12f));
        hifi::screenLabel(g, juce::String(db), {layout.plot.getX() + 4, int(y(db)) - 7, 34, 14}, 10, hifi::muted);
    }
    hifi::screenLine(g, x(-72), y(-72), x(0), y(0), hifi::muted.withAlpha(.3f));
    if (CompressorKernel::validSettings(settings))
    {
        juce::Path curve;
        for (int n = 0; n <= 240; ++n)
        {
            const double inputDb = -72. + 72. * n / 240.;
            const double reduction = CompressorKernel::gainReductionDb(inputDb, settings);
            const double gain = (1. - settings.mix) + settings.mix * std::pow(10., (settings.makeupDb - reduction) / 20.);
            const juce::Point<float> point(x(inputDb), y(inputDb + 20. * std::log10(gain)));
            if (!n) curve.startNewSubPath(point); else curve.lineTo(point);
        }
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(area.toNearestInt());
        hifi::screenPath(g, curve, hifi::accent, 1.8f);
    }
    hifi::screenLabel(g, settings.detectorHighpassHz > 0 ? u("含混合/补偿 · 非节目频响") : u("横轴输入 · 纵轴输出 · dBFS"),
        layout.plotScope, 11, hifi::muted);
    hifi::label(g, u("左右峰值联动 · 无前瞻 · 手动补偿仅作用于湿声"), layout.note, 11, hifi::muted);
}
void BuiltinEditor::paint(juce::Graphics& g)
{
    if (supportsResponsiveCompressorLayout()) { paintCompressor(g); return; }
    if (supportsResponsiveColourLayout()) { paintColour(g); return; }
    g.fillAll(hifi::base);
    if (getWidth() <= 0 || getHeight() <= 0) return;
    const auto basicKind = basicKindOf(processor);
    const auto* shelf = dynamic_cast<QShelfProcessor*>(&processor);
    if (shelf && observedShelfSkin != hifi::currentSkin()) observedShelfSkin.reset();
    if ((basicKind != BasicKind::none || shelf) && fasciaSkin != hifi::currentSkin())
    {
        fasciaSkin = hifi::currentSkin();
        fascia = {};
    }
    if (!fascia.isValid() || fascia.getWidth() != getWidth() * 2 || fascia.getHeight() != getHeight() * 2)
    {
        fascia = juce::Image(juce::Image::ARGB, getWidth() * 2, getHeight() * 2, true);
        juce::Graphics surface(fascia); surface.addTransform(juce::AffineTransform::scale(2));
        if (spectral)
        {
            std::vector<std::pair<juce::Rectangle<int>, juce::Rectangle<int>>> controls;
            for (auto& knob : knobs) if (knob->isVisible())
            {
                juce::Rectangle<int> dial, readout; knob->faceGeometry(dial, readout);
                controls.push_back({dial, readout});
            }
            spectralFascia(surface, getLocalBounds().withTrimmedTop(10).withTrimmedBottom(10), controls);
        }
        else if (auto* basic = dynamic_cast<Builtin*>(&processor))
        {
            juce::Rectangle<int> dial, readout;
            if (!knobs.empty()) knobs.front()->faceGeometry(dial, readout);
            basicFascia(surface, getLocalBounds().reduced(10), basicKind, basic->amount, dial, readout);
            if (basicKind == BasicKind::trim) paintTrimScale(surface, true);
            else if (basicKind == BasicKind::warmth) paintWarmthExample(surface, true);
        }
        else
            hifi::controlFascia(surface, getLocalBounds().reduced(10),
                dynamic_cast<ColorProcessor*>(&processor) != nullptr || processor.getName() == "Warmth");
    }
    g.drawImage(fascia, getLocalBounds().toFloat());
    if (basicKind != BasicKind::none)
    {
        if (basicKind == BasicKind::trim) paintTrimScale(g, false);
        else if (basicKind == BasicKind::warmth) paintWarmthExample(g, false);
        else if (basicKind == BasicKind::highPass && g.clipRegionIntersects(basicDisplayBounds())) paintHighPassResponse(g);
        return;
    }
    if (spectral) { paintSpectral(g); return; }
    hifi::label(g, "YourRack / BUILT-IN PROCESSING", {32, 24, 400, 20}, 10, hifi::accent);
    hifi::label(g, processor.getName(), {32, 52, getWidth() - 64, 34}, 27);
    hifi::inset(g, {32, 107, getWidth() - 64, 69});
    if (shelf)
    {
        hifi::label(g, u("相位"), {50,120,210,18},10,hifi::muted);
        hifi::label(g, "EFFECTIVE CORNER", {300,120,240,18},10,hifi::muted);
        hifi::label(g, shelf->isLinear() ? u("FIR 延迟 / 调节状态") : "CONTROL TRANSITION", {590,120,230,18},10,hifi::muted);
        // A sliver can see A -> B -> A between polls. Remember to repair that
        // region even if the next observation is back to A. A ring-only clip
        // needs neither the frequency response nor the FIR status locks.
        const bool plotVisible = g.clipRegionIntersects(shelfResponseBounds());
        const bool cornerVisible = g.clipRegionIntersects(shelfCornerBounds().expanded(1));
        if (plotVisible || cornerVisible)
        {
            const auto response = shelfResponse();
            if (cornerVisible)
            {
                if (observedShelfCorner != response.corner()) observedShelfCorner.reset();
                hifi::screenLabel(g, response.preparedRate > 0 ? juce::String(response.corner(), 0) + " Hz"
                    : u("准备后显示 / 上限 0.45Fs"), shelfCornerBounds(), 16);
            }
            if (plotVisible)
            {
                if (observedShelfResponse != response) observedShelfResponse.reset();
                paintShelfResponse(g, response);
            }
        }
        if (g.clipRegionIntersects(shelfTransitionBounds().expanded(1)))
        {
            auto text = juce::String("20 ms / ZERO PDC");
            if (shelf->isLinear())
            {
                const auto transition = shelfTransition();
                if (observedShelfTransition != transition) observedShelfTransition.reset();
                text = transition.delayMs < 0 ? u("尚未准备 FIR") : juce::String(transition.delayMs, 1) + " ms";
                if (transition.pending) text += u(" · 更新中");
                else if (transition.unapplied) text += u(" · 未应用");
            }
            hifi::screenLabel(g, text, shelfTransitionBounds(), 16, hifi::accent);
        }
    }
    else if (auto* field=dynamic_cast<StereoFieldProcessor*>(&processor))
    {
        const auto settings=field->settings();const double w=settings.widthPercent/100.;
        hifi::label(g,"MID / SIDE WIDTH",{50,120,320,18},10,hifi::muted);
        hifi::screenLabel(g,juce::String(settings.widthPercent,1)+" %",{50,144,320,24},18,hifi::accent);
        hifi::label(g,"AUTOMATIC HEADROOM / TARGET",{445,120,360,18},10,hifi::muted);
        hifi::screenLabel(g,juce::String(-20*std::log10(std::max(1.,w)),2)+" dB",{445,144,360,24},18,hifi::accent);
        hifi::inset(g,{32,374,getWidth()-64,80});
        hifi::label(g,u("声道"),{50,383,740,18},10,hifi::accent);
        paintStereoObservation(g);
    }
    else if (auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&processor))
    {
        hifi::label(g, "STEREO LINK", {50, 120, 210, 18}, 10, hifi::muted);
        hifi::label(g, "SAMPLE PEAK", {50, 144, 210, 24}, 16, hifi::accent);
        hifi::label(g, "LOOKAHEAD / PDC", {300, 120, 240, 18}, 10, hifi::muted);
        const auto rate = limiter->preparedSampleRate();
        hifi::screenLabel(g, rate > 0 ? juce::String(limiter->getLatencySamples()) + u(" 帧 / ")
            + juce::String(limiter->getLatencySamples() * 1000. / rate, 2) + " ms" : u("准备后显示 · 3 ms"), {300, 144, 240, 24}, 16);
        hifi::label(g, "GAIN REDUCTION / LAST BLOCK", {590, 120, 240, 18}, 9, hifi::muted);
        hifi::screenLabel(g, rate > 0 ? juce::String(limiter->gainReductionDb(), 2) + " dB" : u("尚未处理"), {590, 144, 240, 24}, 18, hifi::accent);
        hifi::inset(g, {32, 378, getWidth() - 64, 92});
        hifi::label(g, "OUTPUT PEAK HOLD / 8x64 FIR ESTIMATE", {50, 386, 720, 18}, 10, hifi::muted);
        const auto peak = limiter->estimatedOutputPeak();
        const auto reading = !limiter->hasOutputPeakObservation() ? u("等待处理") : !std::isfinite(peak) ? u("无有效读数")
            : peak > 0 ? juce::String(20 * std::log10(peak), 2) + " dBFS" : u("−∞ dBFS");
        hifi::screenLabel(g, reading, {50, 407, 230, 25}, 20, peak > 1 ? juce::Colour(0xffe59480) : hifi::accent);
        hifi::label(g, u("本实例输出 · 峰值保持 · 不增加音频延迟"), {280, 410, 370, 22}, 11, hifi::muted);
        hifi::label(g, u("8x64 FIR 估计，近 Nyquist 仍可能低估；未通过完整 EBU 测试；不约束采样间峰值或后级输出。"), {50, 444, 720, 18}, 11, hifi::muted);
    }
    else
    {
        hifi::label(g, "SIGNAL PROCESSOR", {50, 120, 220, 18}, 10, hifi::muted);
        hifi::label(g, "STEREO", {50, 144, 240, 24}, 16, hifi::accent);
        if (getWidth() > 600)
        {
            hifi::label(g, "PROCESSOR DELAY", {getWidth() / 2, 120, 290, 18}, 10, hifi::muted);
            const auto delay = processor.getSampleRate() > 0 ? juce::String(processor.getLatencySamples()) + u(" 帧 / ") + juce::String(processor.getLatencySamples() * 1000.0 / processor.getSampleRate(), 2) + " ms" : u("准备后显示");
            hifi::label(g, delay, {getWidth() / 2, 144, 290, 24}, 16);
        }
    }
    const juce::String note = dynamic_cast<StereoFieldProcessor*>(&processor) ? (fieldProfileNotice.isNotEmpty() ? fieldProfileNotice
            : u("加宽自动衰减 · 20 ms 系数平滑 · 0% 单声道会抵消反相内容 · 不增加延迟"))
        : dynamic_cast<PeakLimiterProcessor*>(&processor) ? (limiterProfileNotice.isNotEmpty() ? limiterProfileNotice : u("立体声联动采样峰值 · 非 true peak · 放在最终输出前；后级增益仍可能过载"))
        : dynamic_cast<CompressorProcessor*>(&processor) ? u("起音 / 释放为 63.2% 时间常数 · 无前瞻，峰值可能通过 · 手动补偿可能过载")
        : dynamic_cast<QShelfProcessor*>(&processor) ? u("Q 可产生共振与过冲 · 非自动校正 · 频率上限 0.45Fs · 提升前留出电平余量")
        : u("真实参数控制 · 双击恢复参数默认值");
    hifi::label(g, note, {32, getHeight() - 77, getWidth() - 64, 29}, 11, hifi::muted);
    hifi::label(g, "NATIVE AUDIO / AURA", {getWidth() - 198, getHeight() - 37, 165, 16}, 9, hifi::muted);
}
juce::String BuiltinEditor::saveStereoProfile(const juce::File& file)
{
    auto* field = dynamic_cast<StereoFieldProcessor*>(&processor);
    if (!field || file == juce::File() || file.isDirectory()) return u("请选择立体声参数文件路径。");
    StereoFieldProfileBytes bytes{};
    if (!encodeStereoFieldProfile(field->settings(), bytes)) return u("当前立体声参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(bytes.data(), bytes.size())) return u("无法写入立体声参数文件。");
        stream->flush(); if (stream->getStatus().failed()) return u("参数写入未完成。");
    }
    return temporary.overwriteTargetFileWithTemporary() ? juce::String() : u("无法替换参数文件，请检查路径权限。");
}
juce::String BuiltinEditor::loadStereoProfile(const juce::File& file)
{
    auto* field = dynamic_cast<StereoFieldProcessor*>(&processor);
    StereoFieldProfileBytes bytes{}; uint8_t extra = 0; StereoFieldSettings settings;
    auto stream = file.createInputStream();
    if (!field || !stream || stream->read(bytes.data(), int(bytes.size())) != int(bytes.size())
        || stream->read(&extra, 1) != 0 || !decodeStereoFieldProfile(bytes.data(), bytes.size(), settings))
        return u("参数文件无效或版本不支持，当前参数保持不变。");
    writePlain(processor, "widthPercent", settings.widthPercent); writePlain(processor, "gainDb", settings.gainDb);
    writePlain(processor, "swapChannels", settings.swapChannels ? 1.f : 0.f);
    repaint(); return {};
}
void BuiltinEditor::chooseStereoProfile(bool saving)
{
    if (fieldChooser) return;
    fieldLoad.setEnabled(false); fieldSave.setEnabled(false);
    fieldChooser = std::make_unique<juce::FileChooser>(saving ? u("保存立体声参数") : u("载入立体声参数"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("AURA-stereo-field.stf"), "*.stf", true, false, this);
    juce::Component::SafePointer<BuiltinEditor> safe(this);
    const int chooserFlags = juce::FileBrowserComponent::canSelectFiles | (saving
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting : juce::FileBrowserComponent::openMode);
    fieldChooser->launchAsync(chooserFlags, [safe, saving](const juce::FileChooser& chooser) {
        if (!safe) return;
        const auto file = chooser.getResult();
        if (file != juce::File()) {
            const auto error = saving ? safe->saveStereoProfile(file) : safe->loadStereoProfile(file);
            safe->fieldProfileNotice = error.isNotEmpty() ? error : saving ? u("已导出立体声参数") : u("已载入立体声参数");
        }
        safe->fieldLoad.setEnabled(true); safe->fieldSave.setEnabled(true); safe->repaint();
        juce::MessageManager::callAsync([safe] { if (safe) safe->fieldChooser.reset(); });
    });
}
juce::String BuiltinEditor::saveLimiterProfile(const juce::File& file)
{
    auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&processor);
    if (!limiter || file == juce::File() || file.isDirectory()) return u("请选择限幅参数文件路径。");
    std::array<uint8_t, PeakLimiterKernel::stateSize> bytes{};
    if (!PeakLimiterKernel::encodeState(limiter->settings(), bytes)) return u("当前限幅参数无效。");
    juce::TemporaryFile temporary(file);
    {
        auto stream = temporary.getFile().createOutputStream();
        if (!stream || !stream->setPosition(0) || !stream->truncate().wasOk()
            || !stream->write(bytes.data(), bytes.size())) return u("无法写入限幅参数文件。");
        stream->flush(); if (stream->getStatus().failed()) return u("参数写入未完成。");
    }
    return temporary.overwriteTargetFileWithTemporary() ? juce::String() : u("无法替换参数文件，请检查路径权限。");
}
juce::String BuiltinEditor::loadLimiterProfile(const juce::File& file)
{
    auto* limiter = dynamic_cast<PeakLimiterProcessor*>(&processor);
    std::array<uint8_t, PeakLimiterKernel::stateSize> bytes{}; uint8_t extra = 0; PeakLimiterSettings settings;
    auto stream = file.createInputStream();
    if (!limiter || !stream || stream->read(bytes.data(), int(bytes.size())) != int(bytes.size())
        || stream->read(&extra, 1) != 0 || !PeakLimiterKernel::decodeState(bytes.data(), bytes.size(), settings))
        return u("参数文件无效或版本不支持，当前参数保持不变。");
    writePlain(processor, "ceilingDb", settings.ceilingDb); writePlain(processor, "releaseMs", settings.releaseMs);
    repaint(); return {};
}
void BuiltinEditor::chooseLimiterProfile(bool saving)
{
    if (limiterChooser) return;
    limiterLoad.setEnabled(false); limiterSave.setEnabled(false);
    limiterChooser = std::make_unique<juce::FileChooser>(saving ? u("保存限幅参数") : u("载入限幅参数"),
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("AURA-peak-limiter.lmp"), "*.lmp", true, false, this);
    juce::Component::SafePointer<BuiltinEditor> safe(this);
    const int chooserFlags = juce::FileBrowserComponent::canSelectFiles | (saving
        ? juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting : juce::FileBrowserComponent::openMode);
    limiterChooser->launchAsync(chooserFlags, [safe, saving](const juce::FileChooser& chooser) {
        if (!safe) return;
        const auto file = chooser.getResult();
        if (file != juce::File()) {
            const auto error = saving ? safe->saveLimiterProfile(file) : safe->loadLimiterProfile(file);
            safe->limiterProfileNotice = error.isNotEmpty() ? error : saving ? u("限幅参数已保存") : u("已载入本实例限幅参数");
            safe->limiterLoad.setTooltip(safe->limiterProfileNotice); safe->limiterSave.setTooltip(safe->limiterProfileNotice);
        }
        safe->limiterLoad.setEnabled(true); safe->limiterSave.setEnabled(true); safe->repaint();
        juce::MessageManager::callAsync([safe] { if (safe) safe->limiterChooser.reset(); });
    });
}
juce::String BuiltinEditor::screenshot(const juce::File& file)
{
    refreshPeakHold();
    refreshLevelMatch(); refreshSpectralDisplay(); refreshComparison();
    refreshSpectralAdvanced();
    refreshSpectralStart();
    refreshStereoObservation();
    file.getParentDirectory().createDirectory(); auto stream = file.createOutputStream();
    if (!stream || !stream->setPosition(0)) return "Cannot create editor screenshot.";
    stream->truncate(); juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write editor screenshot.";
}
juce::AudioProcessorEditor* EffectBase::createEditor()
{
#if defined(AURA_DYNAMIC_EQ_EDITOR)
    if (auto* dynamicEq = dynamic_cast<DynamicEqProcessor*>(this)) return new DynamicEqEditor(*dynamicEq);
#endif

    if (auto* intuitive = dynamic_cast<IntuitiveProcessor*>(this)) return new IntuitiveEditor(*intuitive);
    if (auto* matrix = dynamic_cast<MidSideProcessor*>(this)) return new MidSideEditor(*matrix);
    if (auto* band = dynamic_cast<BandLimitProcessor*>(this)) return new BandLimitEditor(*band);
    if (auto* meter = dynamic_cast<LoudnessProcessor*>(this)) return new LoudnessEditor(*meter);
    if (auto* alignment = dynamic_cast<ChannelAlignmentProcessor*>(this)) return new ChannelAlignmentEditor(*alignment);
    if (auto* crossfeed = dynamic_cast<CrossfeedProcessor*>(this)) return new CrossfeedEditor(*crossfeed);
    if (auto* eq = dynamic_cast<ParametricEqProcessor*>(this)) return new ParametricEqEditor(*eq);
    if (dynamic_cast<Builtin*>(this) || dynamic_cast<ColorProcessor*>(this) || dynamic_cast<SpectralProcessor*>(this)
        || dynamic_cast<PeakLimiterProcessor*>(this) || dynamic_cast<CompressorProcessor*>(this) || dynamic_cast<QShelfProcessor*>(this) || dynamic_cast<StereoFieldProcessor*>(this))
        return new BuiltinEditor(*this);
    return new juce::GenericAudioProcessorEditor(*this);
}
}
