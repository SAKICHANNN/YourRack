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
        repaint();
    };
    setTooltip(u("拖动控制点调整频率与最大衰减。在控制点上滚轮调 Q，双击控制点复位。铜色为目标上限，绿色为近似动态响应。"));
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
juce::Rectangle<float> DynamicEqEditor::plot() const
{ return {62.f, 84.f, float(getWidth() - 100), 130.f}; }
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
    constexpr std::size_t primary[]{0,1,4,2,7};
    for (std::size_t column = 0; column < 5; ++column)
        knobs[primary[column]].setBounds(24 + int(column) * 186, 280, 168, 120);
    constexpr std::size_t secondary[]{3,5,6};
    for (std::size_t column = 0; column < 3; ++column)
        knobs[secondary[column]].setBounds(56 + int(column) * 304, 466, 240, 120);
    reset.setBounds(getWidth() - 132, 18, 108, 30);
    peak.setBounds(610,18,204,30);
    detector.setBounds(getWidth()-256,412,232,26);
}
void DynamicEqEditor::paint(juce::Graphics& g)
{
    hifi::chassis(g, getLocalBounds());
    hifi::screenText(g, "YourRack / DYNAMIC EQ", {28,18,410,30}, 22.f, hifi::ink);
    const bool prepared = effect.isPrepared();
    const bool morphing = prepared && effect.shapeTransitioning();
    const auto status = effect.processingFailed() ? u("处理未完成") : !prepared ? u("未运行 · 48 kHz 预览")
        : morphing ? u("频段切换中") : u("衰减 ") + juce::String(effect.sourceReductionDb(), 2) + " dB";
    hifi::screenText(g, status, {440,18,164,30}, 14.f, hifi::accent);
    hifi::inset(g, {24,64,getWidth()-48,174});
    const auto p = plot(); const double rate = displayRate(), maximumHz = std::min(20000., std::ceil(.45 * rate) - 1);
    const auto minimum = minimumDb();
    const auto x = [&](double hz) { return p.getX()+float(std::log(hz/20)/std::log(maximumHz/20))*p.getWidth(); };
    const auto y = [&](double db) { return p.getY()+float(db/minimum)*p.getHeight(); };
    for (int db : {0,-6,-12,-18,-24,-30,-36,-42,-48}) if (db >= minimum)
    {
        g.setColour(hifi::muted.withAlpha(.15f)); g.drawHorizontalLine(int(y(db)),p.getX(),p.getRight());
        hifi::screenText(g,juce::String(db),{26,int(y(db))-8,30,16},10.f,hifi::muted);
    }
    for (double hz : {20.,100.,1000.,10000.}) if (hz <= maximumHz)
    {
        g.setColour(hifi::muted.withAlpha(.12f));g.drawVerticalLine(int(x(hz)),p.getY(),p.getBottom());
        hifi::screenText(g,hz>=1000?juce::String(hz/1000,0)+"k":juce::String(int(hz)),{int(x(hz))-18,216,38,16},10.f,hifi::muted);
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
    if(valid && g.clipRegionIntersects(p.expanded(10.f).getSmallestIntegerContainer()))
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
        drawCurve(targetCurve,range,plain(7),hifi::accent);
        if(prepared&&!morphing)drawCurve(appliedCurve,effect.sourceReductionDb(),effect.appliedOutputTrimDb(),juce::Colour(0xff6cd2a0));
        if (const auto point = curveHandle())
        {
            g.setColour(hifi::accent.withAlpha(.15f));g.fillEllipse(point->x-9,point->y-9,18,18);
            g.setColour(hifi::accent);g.drawEllipse(point->x-5,point->y-5,10,10,2.f);
        }
    }
    hifi::screenText(g,valid?u("最大范围 / 近似动态响应"):u("当前频率不可用于该采样率"),{28,238,getWidth()-56,20},12.f,hifi::accent);
    for(std::size_t n=0;n<knobs.size();++n)
        hifi::screenText(g,u(labels[n]),knobs[n].getBounds().translated(0,-24).withHeight(22),14.f,hifi::ink);
    hifi::screenText(g,u("左右声道联动 · 不增加前瞻延迟"),{28,420,getWidth()-320,22},12.f,hifi::muted);
    hifi::screenText(g,u("范围为衰减目标；实际按启动与恢复跟随。静态曲线不表示瞬时峰值保护。"),{28,594,getWidth()-56,20},11.f,hifi::muted);
}
void DynamicEqEditor::dragTo(juce::Point<float> point)
{
    const auto p=plot();const double maximum=std::min(20000.,std::ceil(.45*displayRate())-1);
    const double hz=20*std::pow(maximum/20,juce::jlimit(0.,1.,double((point.x-p.getX())/p.getWidth())));
    knobs[0].setValue(hz,juce::sendNotificationSync);
    knobs[4].setValue(juce::jlimit(0.,24.,double((point.y-p.getY())/p.getHeight())*(-minimumDb())+plain(7)),juce::sendNotificationSync);
    repaint();
}
void DynamicEqEditor::mouseDown(const juce::MouseEvent& event)
{
    if (!event.mods.isLeftButtonDown()) return;
    endGesture();
    const auto handle = curveHandle();
    if (!handle || event.position.getDistanceFrom(*handle) > 14.f) return;
    dragging = true;
    grabOffset = *handle - event.position;
    for(auto n:{0,4})if(parameters[std::size_t(n)])parameters[std::size_t(n)]->beginChangeGesture();
}
void DynamicEqEditor::mouseDrag(const juce::MouseEvent& event){if(dragging)dragTo(event.position + grabOffset);}
void DynamicEqEditor::mouseUp(const juce::MouseEvent&){endGesture();}
void DynamicEqEditor::endGesture()
{
    if(!dragging)return;dragging=false;
    for(auto n:{0,4})if(parameters[std::size_t(n)])parameters[std::size_t(n)]->endChangeGesture();
}
void DynamicEqEditor::mouseDoubleClick(const juce::MouseEvent& event)
{
    const auto handle = curveHandle();
    if (!event.mods.isLeftButtonDown() || !handle || event.position.getDistanceFrom(*handle) > 14.f) return;
    endGesture();for(auto n:{0,1,4})if(auto* parameter=parameters[std::size_t(n)])
    {parameter->beginChangeGesture();parameter->setValueNotifyingHost(parameter->getDefaultValue());parameter->endChangeGesture();}
    repaint();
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
    if(auto* parameter=parameters[1])parameter->endChangeGesture();repaint();
}
void DynamicEqEditor::refreshPeak()
{
    const double value = effect.estimatedOutputPeak();
    const bool available = effect.isPrepared() && effect.hasOutputPeakObservation() && !effect.processingFailed()
        && std::isfinite(value) && value >= 0;
    peak.setEnabled(effect.isPrepared() && !effect.processingFailed());
    const auto text = !available ? u("OUT — dBTP") : effect.peakHoldClearPending() ? u("OUT …")
        : value > 0 ? "OUT " + juce::String(20*std::log10(value),2) + " dBTP" : u("OUT −∞ dBTP");
    peak.setButtonText(text);
    peak.setColour(juce::TextButton::textColourOffId,available&&value>1?juce::Colour(0xffed7066):hifi::accent);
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
    detector.setEnabled(detectorParameter != nullptr);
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
        repaint({24, 14, getWidth() - 48, 246});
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
