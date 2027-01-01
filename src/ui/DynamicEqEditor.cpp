#include "DynamicEqEditor.h"
#include "ParameterText.h"

namespace aura
{
namespace
{
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
constexpr const char* ids[]{"frequencyHz", "q", "thresholdDb", "ratio", "rangeDb", "attackMs", "releaseMs", "outputTrimDb"};
constexpr const char* labels[]{"频率", "宽度 Q", "阈值", "压缩比", "最大衰减", "启动", "恢复", "输出"};
double bandPower(double omega, double q) noexcept
{
    const double real = 1 - omega * omega;
    const double imaginary = omega / q;
    const double power = imaginary * imaginary;
    return power / (real * real + power);
}
double reductionPower(double cut) noexcept
{
    return std::expm1(-cut * std::numbers::ln10_v<double> / 10);
}
double curveDb(double power, double reduction, double trim) noexcept
{
    // For this bandpass Re(H) = |H|², hence |1 + (gain - 1) H|²
    // equals 1 + (gain² - 1) |H|². Retain precision close to unity.
    return trim + (10 / std::numbers::ln10_v<double>) * std::log1p(reduction * power);
}
}
DynamicEqEditor::DynamicEqEditor(DynamicEqProcessor& owner) : AudioProcessorEditor(owner), effect(owner)
{
    setLookAndFeel(&theme); setComponentID("dynamic-eq-editor");
    for (std::size_t n = 0; n < knobs.size(); ++n)
    {
        for (auto* parameter : owner.getParameters())
            if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == ids[n])
                parameters[n] = ranged;
        auto& knob = knobs[n]; knob.setComponentID(ids[n]); knob.setTitle(u(labels[n]));
        knob.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        knob.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        knob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 120, 24);
        addAndMakeVisible(knob);
        if (auto* parameter = parameters[n])
        {
            attachments.push_back(std::make_unique<juce::SliderParameterAttachment>(*parameter, knob));
            configureParameterText(knob, *parameter);
            if (n == 0 && owner.isPrepared())
            {
                const double maximum = std::min(20000., std::ceil(.45 * owner.preparedSampleRate()) - 1);
                if (knob.getValue() <= maximum)
                {
                    juce::NormalisableRange<double> range(knob.getMinimum(), maximum, knob.getInterval());
                    range.setSkewForCentre(1000); knob.setNormalisableRange(range);
                    knob.valueFromTextFunction = [&knob](const juce::String& text)
                    { return parseControlText(text, "Hz", knob.getMinimum(), knob.getMaximum()).value_or(knob.getValue()); };
                    knob.updateText();
                }
            }
        }
    }
    knobs[4].setTooltip(u("最大衰减目标；实际衰减按启动/恢复时间跟随。外圈显示本机器真实输出电平，不代表旋钮位置。"));
    knobs[7].setTooltip(u("检测之后的输出衰减，为峰值预留余量；不改变阈值、压缩比或动态衰减。"));
    hifi::installSignalMeter(knobs[7]);
    hifi::installSignalMeter(knobs[4]); // Owner's existing graph tap binds actual output.
    reset.setButtonText(u("复位处理"));
    reset.setComponentID("dynamicEqReset"); reset.setTitle(u("复位处理参数"));
    reset.setTooltip(u("复位频段、动态参数与检测模式，保留输出衰减；现有衰减按恢复时间退出。"));
    reset.setWantsKeyboardFocus(true); addAndMakeVisible(reset);
    reset.onClick = [this]
    {
        endGesture();
        for (std::size_t n = 0; n < 7; ++n) if (auto* parameter = parameters[n])
        { parameter->beginChangeGesture(); parameter->setValueNotifyingHost(parameter->getDefaultValue()); parameter->endChangeGesture(); }
        if (detectorParameter)
        { detectorParameter->beginChangeGesture(); detectorParameter->setValueNotifyingHost(detectorParameter->getDefaultValue()); detectorParameter->endChangeGesture(); }
        refreshDetectorMode();
        repaintCurve();
    };
    setTooltip(u("拖动控制点调整频率与最大衰减。在控制点上滚轮调 Q，双击控制点复位。铜色为目标上限，绿色为近似动态响应。左右联动，无前瞻。衰减按启动与恢复时间跟随，不能保证峰值保护。"));
    peak.setComponentID("dynamicEqOutputPeak"); peak.setTitle(u("输出峰值与余量"));
    peak.setWantsKeyboardFocus(true);
    peak.setTooltip(u("本处理器输出的估计真峰值。点击可清除保持，或为满幅输入设置固定采样余量。余量只用于当前频段与处理采样率，不含后续设备。"));
    peak.onClick = [this] { showOutputPeakMenu(); };
    addAndMakeVisible(peak);
    for (auto* parameter : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter); ranged && ranged->getParameterID() == "detectorMode")
            detectorParameter = ranged;
    detector.setComponentID("dynamicEqDetectorMode"); detector.setTitle(u("切换功率检测模式"));
    detector.setWantsKeyboardFocus(true);
    detector.setTooltip(u("单级沿用原10ms功率检测；双级平滑在已测80Hz／1kHz稳态下降低动态纹波，但起音轨迹不同，极低频可能增加纹波。切换保留滤波与衰减历史，按启动／恢复跟随；不保证无点击或峰值保护。"));
    detector.onClick = [this]
    {
        if (!detectorParameter) return;
        endGesture();
        const auto current = detectorParameter->convertFrom0to1(detectorParameter->getValue());
        detectorParameter->beginChangeGesture();
        detectorParameter->setValueNotifyingHost(detectorParameter->convertTo0to1(current == 0 ? 1.f : 0.f));
        detectorParameter->endChangeGesture(); refreshDetectorMode();
    };
    addAndMakeVisible(detector);
    setSize(960, 624); refreshPeak(); refreshDetectorMode(); startTimerHz(30);
}
DynamicEqEditor::~DynamicEqEditor()
{
    stopTimer(); endGesture(); attachments.clear(); setLookAndFeel(nullptr);
}
float DynamicEqEditor::plain(std::size_t n) const
{ return parameters[n] ? parameters[n]->convertFrom0to1(parameters[n]->getValue()) : 0.f; }
double DynamicEqEditor::displayRate() const
{ const auto rate = effect.preparedSampleRate(); return rate > 0 ? rate : 48000.; }
juce::Rectangle<int> DynamicEqEditor::display() const
{
    const int controls = juce::jlimit(134, 196, int(getHeight() * .355f));
    return {16, 54, getWidth() - 32, getHeight() - 54 - controls};
}
juce::Rectangle<int> DynamicEqEditor::statusArea() const
{
    return {136, 11, detector.getX() - 148, 32};
}
juce::Rectangle<float> DynamicEqEditor::plot() const
{
    return display().toFloat().withTrimmedLeft(44.f).withTrimmedRight(28.f)
        .withTrimmedTop(40.f).withTrimmedBottom(32.f);
}
double DynamicEqEditor::minimumDb() const
{ return std::min(-24., std::min(double(plain(7)), double(effect.appliedOutputTrimDb())) - 24); }
std::optional<juce::Point<float>> DynamicEqEditor::curveHandle() const
{
    const auto bounds = plot();
    const auto rate = displayRate();
    const double frequency = plain(0);
    if (bounds.isEmpty() || !DynamicEqMorph::validShape(rate, {frequency, plain(1)})) return {};
    const double maximum = std::min(20000., std::ceil(.45 * rate) - 1);
    return juce::Point<float>{
        bounds.getX() + float(std::log(frequency / 20.) / std::log(maximum / 20.)) * bounds.getWidth(),
        bounds.getY() + float((plain(7) - plain(4)) / minimumDb()) * bounds.getHeight()};
}
double DynamicEqEditor::responseDb(double rate, double centre, double q, double cut, double hz, double outputTrim) noexcept
{
    if (!DynamicEqMorph::validShape(rate, {centre, q}) || !std::isfinite(cut) || cut < 0 || cut > 24
        || !std::isfinite(hz) || hz < 0 || hz >= rate * .5
        || !std::isfinite(outputTrim) || outputTrim < -24 || outputTrim > 0) return std::numeric_limits<double>::quiet_NaN();
    if (cut == 0 || hz == 0) return outputTrim;
    const double omega = std::tan(std::numbers::pi_v<double> * hz / rate)
        / std::tan(std::numbers::pi_v<double> * centre / rate);
    return curveDb(bandPower(omega, q), reductionPower(cut), outputTrim);
}
void DynamicEqEditor::resized()
{
    constexpr std::size_t order[]{0, 1, 4, 2, 3, 5, 6, 7};
    const int gap = juce::jlimit(8, 24, getWidth() / 66);
    const int width = getWidth() - 32 - 2 * gap;
    const int top = display().getBottom() + 32;
    for (int i = 0; i < 8; ++i)
    {
        const int x = 16 + (i >= 3 ? gap : 0) + (i == 7 ? gap : 0);
        const auto left = i * width / 8, right = (i + 1) * width / 8;
        auto& knob = knobs[order[i]];
        knob.setBounds(x + left + 2, top, right - left - 4, getHeight() - top - 12);
        knob.setExplicitFocusOrder(i + 4);
    }
    auto head = getLocalBounds().reduced(16, 11).removeFromTop(32);
    reset.setBounds(head.removeFromRight(96));
    head.removeFromRight(10);
    peak.setBounds(head.removeFromRight(juce::jlimit(162, 206, getWidth() / 5)));
    head.removeFromRight(10);
    detector.setBounds(head.removeFromRight(juce::jlimit(146, 180, getWidth() / 6)));
    detector.setExplicitFocusOrder(1);
    peak.setExplicitFocusOrder(2);
    reset.setExplicitFocusOrder(3);
}
void DynamicEqEditor::paintPanel(juce::Graphics& g, double rate)
{
    hifi::chassis(g, getLocalBounds());
    hifi::screenText(g, u("动态均衡"), {22, 11, 108, 32}, 21.f, hifi::ink);
    hifi::inset(g, display());
    const auto p = plot();
    const auto top = display().getY() + 5;
    g.setColour(hifi::accent);
    g.fillRoundedRectangle(34.f, float(top + 10), 18.f, 2.f, 1.f);
    hifi::screenText(g, u("最大衰减"), {60, top, 84, 22}, 13.f, hifi::accent);
    hifi::screenText(g, u("拖动圆点调频率与衰减   ·   滚轮调宽度"),
        {getWidth() - 400, top, 366, 22}, 13.f, hifi::ink, juce::Justification::centredRight);

    const double maximum = std::min(20000., std::ceil(.45 * rate) - 1);
    for (double hz : {20., 50., 100., 200., 500., 1000., 2000., 5000., 10000., 20000.})
    {
        if (hz > maximum) continue;
        const auto x = p.getX() + float(std::log(hz / 20.) / std::log(maximum / 20.)) * p.getWidth();
        g.setColour(hifi::muted.withAlpha(.16f));
        g.drawVerticalLine(int(x), p.getY(), p.getBottom());
        const auto name = hz >= 1000 ? juce::String(hz / 1000, 0) + "k" : juce::String(int(hz));
        hifi::screenText(g, name, {int(x) - 20, int(p.getBottom()) + 11, 40, 18}, 12.f,
                         hifi::muted, juce::Justification::centred);
    }
    for (std::size_t i = 0; i < knobs.size(); ++i)
    {
        const auto box = knobs[i].getBounds();
        const auto colour = i == 4 ? hifi::accent : hifi::ink;
        hifi::screenText(g, u(labels[i]), box.translated(0, -23).withHeight(21),
                         14.f, colour, juce::Justification::centred);
    }
    for (const auto divider : {(knobs[4].getRight() + knobs[2].getX()) / 2,
                               (knobs[6].getRight() + knobs[7].getX()) / 2})
    {
        g.setColour(hifi::ink.withAlpha(.14f));
        g.drawVerticalLine(divider, float(display().getBottom() + 16), float(getHeight() - 16));
    }
}
void DynamicEqEditor::paint(juce::Graphics& g)
{
    const auto rate = displayRate();
    panel.paint(g, getLocalBounds(), rate, [this, rate](auto& dest) { paintPanel(dest, rate); });
    if (!g.clipRegionIntersects(display()) && !g.clipRegionIntersects(statusArea())) return;
    const bool prepared = effect.isPrepared();
    const bool morphing = prepared && effect.shapeTransitioning();
    const auto status = effect.processingFailed() ? u("处理未完成") : !prepared ? u("未运行 · 48 kHz 预览")
        : morphing ? u("频段切换中") : u("衰减 ") + juce::String(effect.sourceReductionDb(), 2) + " dB";
    hifi::screenText(g, status, statusArea(), 14.f, hifi::accent);
    if (!g.clipRegionIntersects(display())) return;
    const auto p = plot();
    const double maximumHz = std::min(20000., std::ceil(.45 * rate) - 1);
    const auto minimum = minimumDb();
    const auto y = [&](double db) { return p.getY() + float(db / minimum) * p.getHeight(); };
    const int step = p.getHeight() * 6.f < -minimum * 18. ? 12 : 6;
    for (int db = 0; db >= minimum; db -= step)
    {
        g.setColour(hifi::muted.withAlpha(.18f));
        g.drawHorizontalLine(int(y(db)), p.getX(), p.getRight());
        hifi::screenText(g, juce::String(db), {20, int(y(db)) - 9, 32, 18}, 12.f,
                         hifi::muted, juce::Justification::centredRight);
    }
    const double frequency = plain(0), q = plain(1), range = plain(4);
    const bool valid = DynamicEqMorph::validShape(rate,{frequency,q});
    const auto drawCurve = [&](CurveCache& cache, double cut, double outputTrim, juce::Colour colour)
    {
        const CurveKey key{p, rate, minimum, frequency, q, cut, outputTrim};
        if (cache.key != key)
        {
            cache.path.clear();
            const double reduction = reductionPower(cut);
            const auto segments = float(curveBandPower.size() - 1);
            for (size_t n = 0; n < curveBandPower.size(); ++n)
            {
                const auto point = juce::Point<float>(p.getX() + float(n) / segments * p.getWidth(),
                    y(curveDb(curveBandPower[n], reduction, outputTrim)));
                if(n==0)cache.path.startNewSubPath(point);else cache.path.lineTo(point);
            }
            cache.key = key;
        }
        g.setColour(colour.withAlpha(.12f));g.strokePath(cache.path,juce::PathStrokeType(5.f));
        g.setColour(colour);g.strokePath(cache.path,juce::PathStrokeType(1.5f));
    };
    const juce::Colour responseColour(0xff6cd2a0);
    const auto legendY = display().getY() + 5;
    if (!valid)
        hifi::screenText(g, u("当前频率超出采样率范围"), {145, legendY, 190, 22}, 13.f, hifi::accent);
    else if (prepared && !morphing && !effect.processingFailed())
    {
        g.setColour(responseColour);
        g.fillRoundedRectangle(145.f, float(legendY + 10), 18.f, 2.f, 1.f);
        hifi::screenText(g, u("当前响应"), {171, legendY, 104, 22}, 13.f, responseColour);
    }
    if (valid && g.clipRegionIntersects(p.expanded(16.f).getSmallestIntegerContainer()))
    {
        const CurveBasisKey basis{rate, frequency, q};
        if (curveBasisKey != basis)
        {
            const double normalizedCentre = std::tan(std::numbers::pi_v<double> * frequency / rate);
            const double logSpan = std::log(maximumHz / 20);
            const auto segments = double(curveBandPower.size() - 1);
            for (size_t n = 0; n < curveBandPower.size(); ++n)
            {
                const double hz = 20 * std::exp(logSpan * double(n) / segments);
                curveBandPower[n] = bandPower(std::tan(std::numbers::pi_v<double> * hz / rate) / normalizedCentre, q);
            }
            curveBasisKey = basis;
        }
        drawCurve(targetCurve, range, plain(7), hifi::accent);
        if (prepared && !morphing && !effect.processingFailed())
            drawCurve(appliedCurve, effect.sourceReductionDb(), effect.appliedOutputTrimDb(), responseColour);
        if (const auto point = curveHandle())
        {
            const auto damage = juce::Rectangle<float>(32.f, 32.f).withCentre(*point).getSmallestIntegerContainer();
            const auto pose = hifi::controlPose(*this, handleHover, dragging, -1.f, damage);
            const auto size = 13.f + 4.f * pose.light - 2.f * pose.press;
            const auto dot = juce::Rectangle<float>(size, size).withCentre(*point);
            g.setColour(hifi::accent.withAlpha(.15f + .15f * pose.light));
            g.fillEllipse(dot.expanded(4.f + pose.press));
            g.setColour(hifi::base);
            g.fillEllipse(dot);
            g.setColour(hifi::accent);
            g.drawEllipse(dot, 2.f);
            g.fillEllipse(dot.reduced(4.f));
        }
    }
}
void DynamicEqEditor::repaintCurve()
{
    repaint(display());
}
void DynamicEqEditor::trackHandle(bool hovering)
{
    if (handleHover == hovering) return;
    handleHover = hovering;
    setMouseCursor(hovering ? juce::MouseCursor::DraggingHandCursor : juce::MouseCursor::NormalCursor);
    if (const auto point = curveHandle())
        repaint(juce::Rectangle<float>(32.f, 32.f).withCentre(*point).getSmallestIntegerContainer());
}
void DynamicEqEditor::mouseMove(const juce::MouseEvent& event)
{
    const auto handle = curveHandle();
    trackHandle(handle && event.position.getDistanceFrom(*handle) <= 14.f);
}
void DynamicEqEditor::mouseExit(const juce::MouseEvent&)
{
    if (!dragging) trackHandle(false);
}
void DynamicEqEditor::dragTo(juce::Point<float> point)
{
    const auto p=plot();const double maximum=std::min(20000.,std::ceil(.45*displayRate())-1);
    const double hz=20*std::pow(maximum/20,juce::jlimit(0.,1.,double((point.x-p.getX())/p.getWidth())));
    knobs[0].setValue(hz,juce::sendNotificationSync);
    knobs[4].setValue(juce::jlimit(0.,24.,double((point.y-p.getY())/p.getHeight())*(-minimumDb())+plain(7)),juce::sendNotificationSync);
    repaintCurve();
}
void DynamicEqEditor::mouseDown(const juce::MouseEvent& event)
{
    if (!event.mods.isLeftButtonDown()) return;
    endGesture();
    const auto handle = curveHandle();
    if (!handle || event.position.getDistanceFrom(*handle) > 14.f) return;
    dragging = true;
    trackHandle(true);
    repaint(juce::Rectangle<float>(32.f, 32.f).withCentre(*handle).getSmallestIntegerContainer());
    grabOffset = *handle - event.position;
    for(auto n:{0,4})if(parameters[std::size_t(n)])parameters[std::size_t(n)]->beginChangeGesture();
}
void DynamicEqEditor::mouseDrag(const juce::MouseEvent& event){if(dragging)dragTo(event.position + grabOffset);}
void DynamicEqEditor::mouseUp(const juce::MouseEvent& event)
{
    if (!dragging) return;
    endGesture();
    mouseMove(event);
    repaintCurve();
}
void DynamicEqEditor::endGesture()
{
    if (!dragging) return;
    dragging = false;
    for(auto n:{0,4})if(parameters[std::size_t(n)])parameters[std::size_t(n)]->endChangeGesture();
}
void DynamicEqEditor::mouseDoubleClick(const juce::MouseEvent& event)
{
    const auto handle = curveHandle();
    if (!event.mods.isLeftButtonDown() || !handle || event.position.getDistanceFrom(*handle) > 14.f) return;
    endGesture();for(auto n:{0,1,4})if(auto* parameter=parameters[std::size_t(n)])
    {parameter->beginChangeGesture();parameter->setValueNotifyingHost(parameter->getDefaultValue());parameter->endChangeGesture();}
    repaintCurve();
}
void DynamicEqEditor::mouseWheelMove(const juce::MouseEvent& event,const juce::MouseWheelDetails& wheel)
{
    const auto handle = curveHandle();
    if (!handle || event.position.getDistanceFrom(*handle) > 14.f || event.mods.isAnyModifierKeyDown()
        || !std::isfinite(wheel.deltaY) || wheel.deltaY == 0.f)
    {
        juce::AudioProcessorEditor::mouseWheelMove(event, wheel);
        return;
    }
    if (dragging) return;
    if(auto* parameter=parameters[1])parameter->beginChangeGesture();
    knobs[1].setValue(juce::jlimit(.3,8.,double(plain(1))*std::exp(double(wheel.deltaY)*2)),juce::sendNotificationSync);
    if (auto* parameter = parameters[1]) parameter->endChangeGesture();
    repaintCurve();
}
void DynamicEqEditor::refreshPeak()
{
    const double value = effect.estimatedOutputPeak();
    const bool available = effect.isPrepared() && effect.hasOutputPeakObservation() && !effect.processingFailed()
        && std::isfinite(value) && value >= 0;
    peak.setEnabled(effect.isPrepared() && !effect.processingFailed());
    const auto text = !available ? u("OUT — dBTP") : effect.peakHoldClearPending() ? u("OUT …")
        : value > 0 ? "OUT " + juce::String(20*std::log10(value),2) + " dBTP" : u("OUT −∞ dBTP");
    if (peak.getButtonText() != text) peak.setButtonText(text);
    const auto ink = available && value > 1 ? juce::Colour(0xffed7066) : hifi::accent;
    if (peak.findColour(juce::TextButton::textColourOffId) != ink)
        peak.setColour(juce::TextButton::textColourOffId, ink);
}
void DynamicEqEditor::showOutputPeakMenu()
{
    const auto rate = effect.preparedSampleRate();
    const auto settings = effect.settings();
    const auto gain = DynamicEqKernel::samplePeakGainBound(rate, settings.frequencyHz, settings.q);
    // Round down to a tenth of a dB. The one dB target concerns samples
    // at this processor, independently of the estimated true-peak display.
    const double trim = std::floor((-1 - 20 * std::log10(gain)) * 10) / 10;
    const bool canApply = parameters[7] && !effect.shapeTransitioning() && !effect.processingFailed()
        && std::isfinite(trim) && trim >= -24 && trim < settings.outputTrimDb;
    juce::PopupMenu menu;
    menu.addItem(1, u("清除峰值保持"), effect.hasOutputPeakObservation());
    if (canApply)
        menu.addItem(2, u("输出设为 ") + juce::String(trim, 1) + u(" dB · 满幅输入预留 1 dB 采样余量"));
    else if (effect.shapeTransitioning())
        menu.addItem(2, u("频段切换后可计算输出余量"), false);
    const juce::Component::SafePointer<DynamicEqEditor> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&peak).withParentComponent(this),
        [safe, settings, rate, trim, canApply](int choice)
        {
            if (!safe || safe->effect.processingFailed()) return;
            if (choice == 1) { safe->effect.requestPeakHoldClear(); safe->refreshPeak(); return; }
            if (choice != 2 || !canApply || rate != safe->effect.preparedSampleRate() || safe->effect.shapeTransitioning()) return;
            const auto current = safe->effect.settings();
            if (current.frequencyHz != settings.frequencyHz || current.q != settings.q || trim >= current.outputTrimDb) return;
            auto& parameter = *safe->parameters[7];
            parameter.beginChangeGesture();
            parameter.setValueNotifyingHost(parameter.convertTo0to1(float(trim)));
            parameter.endChangeGesture();
        });
}
void DynamicEqEditor::refreshDetectorMode()
{
    const bool dual = effect.settings().detectorMode == 1;
    if (displayedDetector == dual) return;
    displayedDetector = dual;
    detector.setEnabled(detectorParameter != nullptr);
    detector.setToggleState(dual, juce::dontSendNotification);
    detector.setButtonText(u(dual ? "检测 · 双级平滑" : "检测 · 单级"));
    detector.setDescription(detector.getButtonText() + u(" · 已选择的检测设置"));
    detector.setColour(juce::TextButton::textColourOffId, dual ? hifi::accent : hifi::ink);
}
void DynamicEqEditor::timerCallback()
{
    if (!isShowing()) return;
    refreshPeak();
    refreshDetectorMode();
    const bool prepared = effect.isPrepared();
    const DisplayState next{displayRate(), plain(0), plain(1), plain(4), plain(7),
        effect.sourceReductionDb(), effect.appliedOutputTrimDb(), prepared,
        prepared && effect.shapeTransitioning(), effect.processingFailed()};
    if (displayed != next)
    {
        displayed = next;
        repaint(statusArea());
        repaintCurve();
    }
}
juce::String DynamicEqEditor::screenshot(const juce::File& file)
{
    refreshPeak(); refreshDetectorMode(); file.getParentDirectory().createDirectory();auto stream=file.createOutputStream();
    if(!stream||!stream->setPosition(0))return "Cannot create dynamic EQ image.";
    stream->truncate();juce::PNGImageFormat png;
    return png.writeImageToStream(createComponentSnapshot(getLocalBounds()),*stream)?juce::String():"Cannot encode dynamic EQ image.";
}
}
