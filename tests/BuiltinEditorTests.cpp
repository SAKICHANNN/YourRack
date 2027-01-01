#include "ui/BuiltinEditor.h"
#include "ui/SignalMeterStyle.h"
#include "IntuitiveChecks.h"
#include "TransparentToneChecks.h"
#include "ui/ParametricEqEditor.h"
#include "audio/LinearParametricEq.h"
#include "ui/BandLimitEditor.h"
#include "ui/CrossfeedEditor.h"
#include "ui/GraphicEqEditor.h"
#include "ui/EqTextFilePreview.h"
#include "ui/EqTextPastePanel.h"
#include "ui/NativeEditorViewport.h"
#include "ui/ChannelAlignmentEditor.h"
#include "audio/ColorProcessor.h"
#include "audio/SpectralProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/ClapPlugin.h"
#include "audio/FactoryPresets.h"
#include "audio/GraphicEqText.h"
#include "audio/EqTextImport.h"
#include "audio/MatrixIrProcessor.h"
#include "audio/PeakLimiterProcessor.h"
#include "audio/CompressorProcessor.h"
#include "audio/DynamicEqProcessor.h"
#include "ui/DynamicEqEditor.h"
#include "DynamicEqDetectorChecks.h"
#include "audio/QShelfProcessor.h"
#include "audio/StereoFieldProcessor.h"
#include "audio/SpatialIr.h"
#include "ui/MatrixIrEditor.h"
#include "ui/LoudnessEditor.h"
#include "ui/MidSideEditor.h"
#include "ui/Lv2ParameterEditor.h"
#include <cmath>
#include <limits>
#include <tuple>
#include <complex>
#include <memory>
#include <chrono>
#include <thread>
#include <cstring>
#include <windows.h>

namespace aura
{
namespace
{
class BadCopyState final : public EffectBase
{
public:
    const juce::String getName() const override { return "Bad copy state fixture"; }
    void prepareToPlay(double, int) override {}
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}
    void getStateInformation(juce::MemoryBlock& state) override
    { const uint32_t invalid = 0; state.replaceAll(&invalid, sizeof(invalid)); }
    void setStateInformation(const void*, int) override {}
};
juce::Component* findControl(juce::Component& root, const juce::String& id)
{
    if (root.getComponentID() == id) return &root;
    for (auto* child : root.getChildren()) if (auto* found = findControl(*child, id)) return found;
    return nullptr;
}
float value(juce::AudioProcessor& owner, const juce::String& id)
{
    for (auto* p : owner.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p); ranged && ranged->getParameterID() == id)
            return ranged->convertFrom0to1(ranged->getValue());
    return -999;
}
}
juce::var runChannelAlignmentProfileChecks(const juce::File& directory)
{
    directory.createDirectory();
    juce::Array<juce::var> checks;
    int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("name", name); item->setProperty("passed", passed);
        checks.add(juce::var(item)); failed += !passed;
    };
    auto effect = std::make_unique<ChannelAlignmentProcessor>();
    std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditorAndMakeActive());
    auto* native = dynamic_cast<ChannelAlignmentEditor*>(editor.get());
    check("integer calibration exposes a native profile control", native && findControl(*native, "alignmentProfile"));
    if (native)
    {
        effect->setParameterPlain("leftGainDb", -6.f);
        effect->setParameterPlain("leftDelayMs", 1.f);
        effect->setParameterPlain("rightInvert", 1.f);
        effect->prepareToPlay(48000, 256);
        const auto file = directory.getChildFile("yourrack-speaker-alignment.chn");
        juce::MemoryBlock before, exported, loaded;
        effect->getStateInformation(before);
        check("native calibration writes the exact integer-delay APO profile",
            native->saveProfile(file).isEmpty() && file.loadFileAsData(exported)
            && exported == before && exported.getSize() == ChannelAlignmentKernel::stateSize);
        effect->setParameterPlain("leftGainDb", 0.f);
        effect->setParameterPlain("leftDelayMs", 0.f);
        effect->setParameterPlain("rightInvert", 0.f);
        const bool imported = native->loadProfile(file).isEmpty();
        effect->getStateInformation(loaded);
        check("native calibration reloads both channels without rebuilding the prepared processor",
            imported && loaded == before && effect->preparedSampleRate() == 48000);
        auto bad = exported;
        const std::uint8_t extra = 0;
        bad.append(&extra, 1);
        const auto corrupt = directory.getChildFile("invalid-speaker-alignment.chn");
        const bool rejectedFile = corrupt.replaceWithData(bad.getData(), bad.getSize()) && native->loadProfile(corrupt).isNotEmpty();
        effect->getStateInformation(loaded);
        check("invalid calibration file leaves all current parameters untouched", rejectedFile && loaded == before);
        auto precision = std::make_unique<ChannelAlignmentProcessor>(true);
        std::unique_ptr<juce::AudioProcessorEditor> precisionEditor(precision->createEditorAndMakeActive());
        auto* precise = dynamic_cast<ChannelAlignmentEditor*>(precisionEditor.get());
        check("fractional calibration cannot masquerade as an integer APO profile",
            precise && !findControl(*precise, "alignmentProfile") && precise->loadProfile(file).isNotEmpty()
            && precise->saveProfile(corrupt).isNotEmpty());
        check("calibration panel with a profile control renders", native->screenshot(directory.getChildFile("channel-profile.png")).isEmpty());
        effect->releaseResources();
    }
    auto* result = new juce::DynamicObject();
    result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    return juce::var(result);
}
juce::var runBuiltinEditorTests(const juce::File& directory)
{
    juce::var focusInteractionEvidence;
    juce::Array<juce::var> transientHeadroomEvidence;
    juce::Array<juce::var> eqRenderingEvidence;
    juce::var curveGestureEvidence;
    juce::Array<juce::var> curveDragPaintEvidence;
    directory.createDirectory(); juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        cases.add(juce::var(row)); failed += !passed;
    };
    {
        auto processor = std::make_unique<GraphicEqProcessor>();
        GraphicEqCurve target;
        for (size_t i = 0; i < GraphicEqDesign::maxPoints; ++i) target.points.push_back({20.0 + 19.0 * i, 0});
        std::string error;
        const bool initialised = processor->setCurve(target, error);
        auto panel = std::make_unique<GraphicEqEditor>(*processor);
        panel->stopTimer(); panel->setCurveCommitAction([](auto, auto) {});
        panel->selectedPoint = int(target.points.size() / 2);
        const auto hz = target.points[size_t(panel->selectedPoint)].frequencyHz;
        struct EnablementObserver : juce::ComponentListener
        {
            void componentEnablementChanged(juce::Component&) override { ++changes; }
            int changes = 0;
        } observer;
        const std::array<juce::TextButton*, 4> locked{&panel->applyCurve, &panel->undoCurve, &panel->redoCurve, &panel->headroom};
        constexpr int passes = 5, moves = 240;
        bool stableKnobs = initialised, undoOnce = initialised;
        int totalChanges = 0;
        juce::Array<juce::var> elapsed;
        for (int run = 0; run < passes; ++run)
        {
            panel->beginDraftGesture();
            for (auto* button : locked) button->addComponentListener(&observer);
            const auto began = juce::Time::getHighResolutionTicks();
            for (int n = 0; n < moves; ++n) panel->setSelectedPoint(hz, n % 2 == 0 ? 4.0 : -4.0);
            elapsed.add(juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - began) * 1000.);
            for (auto* button : locked) button->removeComponentListener(&observer);
            totalChanges += observer.changes;
            observer.changes = 0;
            stableKnobs &= panel->gain.getValue() == -4 && panel->frequency.getValue() == hz
                && std::none_of(locked.begin(), locked.end(), [](const auto* button) { return button->isEnabled(); });
            panel->endDraftGesture();
            undoOnce &= panel->undoStates.size() == 1;
            panel->stepHistory(false);
            undoOnce &= panel->draftCurve() == target;
        }
        auto* evidence = new juce::DynamicObject();
        evidence->setProperty("points", int(target.points.size()));
        evidence->setProperty("movesPerPass", moves);
        evidence->setProperty("callbackMs", juce::var(elapsed));
        evidence->setProperty("lockedButtonEnablementChanges", totalChanges);
        curveGestureEvidence = juce::var(evidence);
        check("dense curve gesture keeps drag-locked controls stable and updates the selected knobs", stableKnobs && totalChanges == 0);
        check("dense curve gesture still produces exactly one undo step per gesture", undoOnce && processor->curve() == target);
    }
    for (const auto size : {juce::Point<int>{780, 380}, juce::Point<int>{1020, 508}})
    for (const bool byDial : {false, true})
    {
        auto processor = std::make_unique<GraphicEqProcessor>();
        std::string error;
        const bool configured = processor->setCurve({{{20, 0}, {1000, 0}, {20000, 0}}, 0}, error);
        auto panel = std::make_unique<GraphicEqEditor>(*processor);
        panel->stopTimer(); panel->setCurveCommitAction([](auto, auto) {});
        panel->setSize(size.x, size.y);
        juce::RectangleList<int> damage;
        const auto previousHandle = panel->capturePointMove();
        const auto draw = [&](const juce::RectangleList<int>* clip)
        {
            juce::Image image(juce::Image::ARGB, size.x, size.y, true, juce::SoftwareImageType{});
            juce::Graphics graphics(image);
            if (clip) graphics.reduceClipRegion(*clip);
            panel->paint(graphics);
            return image;
        };
        panel->graphDragging = !byDial;
        if (byDial) panel->gain.onDragStart(); else panel->beginDraftGesture();
        const auto previous = draw(nullptr);
        if (byDial) panel->gain.setValue(-5, juce::sendNotificationSync);
        else panel->setSelectedPoint(1600, -5);
        for (const auto& area : panel->dragPaintBounds(previousHandle)) damage.add(area.getIntersection(panel->getLocalBounds()));
        const auto full = draw(nullptr);
        const auto partial = draw(&damage);
        juce::Image::BitmapData before(previous, juce::Image::BitmapData::readOnly);
        juce::Image::BitmapData expected(full, juce::Image::BitmapData::readOnly);
        juce::Image::BitmapData drawn(partial, juce::Image::BitmapData::readOnly);
        int changedPixels = 0, stalePixels = 0, differentDamagePixels = 0, differentChangedPixels = 0, damagedPixels = 0;
        int maximumRasterDelta = 0;
        for (int y = 0; y < size.y; ++y)
            for (int x = 0; x < size.x; ++x)
            {
                const bool changed = std::memcmp(before.getPixelPointer(x, y), expected.getPixelPointer(x, y), 4) != 0;
                const bool inDamage = damage.containsPoint(x, y);
                changedPixels += changed; damagedPixels += inDamage;
                if (inDamage)
                {
                    const auto* actualPixel = drawn.getPixelPointer(x, y);
                    const auto* expectedPixel = expected.getPixelPointer(x, y);
                    const bool different = std::memcmp(actualPixel, expectedPixel, 4) != 0;
                    differentDamagePixels += different;
                    differentChangedPixels += different && changed;
                    for (int channel = 0; channel < 4; ++channel)
                        maximumRasterDelta = std::max(maximumRasterDelta, std::abs(int(actualPixel[channel]) - int(expectedPixel[channel])));
                }
                else stalePixels += changed;
            }
        const juce::String suffix = juce::String(byDial ? " by dial at width " : " at width ") + juce::String(size.x);
        check("Curve drag invalidation covers every changed faceplate pixel" + suffix,
            configured && changedPixels > 0 && stalePixels == 0 && damagedPixels < size.x * size.y / 2);
        check("Curve drag repaint reproduces each changed faceplate pixel" + suffix, differentChangedPixels == 0);
        auto* row = new juce::DynamicObject();
        row->setProperty("width", size.x); row->setProperty("height", size.y);
        row->setProperty("changedPixels", changedPixels); row->setProperty("damagedPixels", damagedPixels);
        row->setProperty("dial", byDial);
        row->setProperty("stalePixels", stalePixels); row->setProperty("differentDamagePixels", differentDamagePixels);
        row->setProperty("differentChangedPixels", differentChangedPixels); row->setProperty("maximumRasterDelta", maximumRasterDelta);
        curveDragPaintEvidence.add(juce::var(row));

        // Both the readout and the curve can cross the clipping boundary.
        // Reverse direction mid-drag, then return to the saved target.
        auto last = full;
        bool complete = true, unchangedStatusSkipped = true;
        for (const auto next : {GraphicEqPoint{17200, 11}, GraphicEqPoint{22, -10}, GraphicEqPoint{1000, 0}})
        {
            const auto prior = panel->capturePointMove();
            if (byDial)
            {
                panel->frequency.setValue(next.frequencyHz, juce::sendNotificationSync);
                panel->gain.setValue(next.gainDb, juce::sendNotificationSync);
            }
            else panel->setSelectedPoint(next.frequencyHz, next.gainDb);
            juce::RectangleList<int> moved;
            for (const auto& area : panel->dragPaintBounds(prior))
                if (!area.isEmpty()) moved.add(area.getIntersection(panel->getLocalBounds()));
            unchangedStatusSkipped &= moved.intersectsRectangle(panel->panelLayout().status) == !panel->draftChanged();
            const auto reference = draw(nullptr), clipped = draw(&moved);
            juce::Image::BitmapData old(last, juce::Image::BitmapData::readOnly);
            juce::Image::BitmapData now(reference, juce::Image::BitmapData::readOnly);
            juce::Image::BitmapData update(clipped, juce::Image::BitmapData::readOnly);
            for (int y = 0; y < size.y && complete; ++y)
                for (int x = 0; x < size.x; ++x)
                    if (std::memcmp(old.getPixelPointer(x,y),now.getPixelPointer(x,y),4) != 0
                        && (!moved.containsPoint(x,y) || std::memcmp(update.getPixelPointer(x,y),now.getPixelPointer(x,y),4) != 0))
                    { complete = false; break; }
            last = reference;
        }
        check("Curve drag reproduces both readout flips and restores the saved status without stale pixels" + suffix,
            complete && unchangedStatusSkipped && !panel->draftChanged());
    }
    for (const auto mode : {ParametricEqProcessor::PhaseMode::minimumPhase, ParametricEqProcessor::PhaseMode::linearPhase})
    {
        const juce::String tag = mode == ParametricEqProcessor::PhaseMode::linearPhase ? "linear PEQ rendering " : "minimum PEQ rendering ";
        ParametricEqProcessor eq(mode); ParametricEqEditor panel(eq); panel.stopTimer();
        check(tag + "first response builds and unchanged requests reuse it", panel.refreshResponseCurve() && !panel.refreshResponseCurve());
        panel.refreshResponsePresentation(); int idleBuilds = 0, idleInvalidations = 0;
        const auto began = juce::Time::getHighResolutionTicks();
        for (int n = 0; n < 64; ++n)
        { idleBuilds += panel.refreshResponseCurve(); idleInvalidations += panel.refreshResponsePresentation(); }
        const auto idleMicros = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - began) * 1.e6;
        check(tag + "64 idle observations request no response rebuild or damage", idleBuilds == 0 && idleInvalidations == 0);
        panel.probePosition = .52f; panel.refreshProbe();
        const auto paintRegion = [](ParametricEqEditor& editor, juce::Rectangle<int> clip)
        {
            juce::Image image(juce::Image::ARGB, editor.getWidth(), editor.getHeight(), true);
            juce::Graphics g(image); g.reduceClipRegion(clip); editor.paint(g); return image;
        };
        for (const auto& edit : {std::pair{"band3Gain", 6.f}, {"band3Hz", 1400.f}, {"band3Q", 2.f}, {"preamp", -4.f}})
        {
            const auto beforeCurve = panel.responseCurve;
            const auto beforeProbe = panel.probeReadout.getText();
            eq.setParameterPlain(edit.first, edit.second);
            // A transparent meter's parent can paint this clip before the next
            // timer. It may prepare the cache but cannot consume screen damage.
            paintRegion(panel, panel.bandBounds().withWidth(10).withHeight(40));
            const bool invalidated = panel.refreshResponsePresentation();
            // A clip outside the response screen need not build its cache.
            // Once the pending screen damage is painted it must be current.
            paintRegion(panel, panel.responseScreenBounds());
            check(tag + edit.first + " survives a preceding meter-only paint", invalidated && !panel.refreshResponsePresentation()
                && panel.responseCurve != beforeCurve && panel.probeReadout.getText() != beforeProbe && !panel.refreshResponseCurve());
        }
        eq.prepareToPlay(48000, 256); if (panel.linear) panel.updateLinearInformation();
        check(tag + "preview48 to prepared48 refreshes caption without rebuilding equal curve", eq.isPrepared()
            && panel.refreshResponsePresentation() && !panel.refreshResponseCurve());
        eq.releaseResources(); if (panel.linear) panel.updateLinearInformation();
        check(tag + "release at preview rate refreshes preparation status", panel.refreshResponsePresentation() && !panel.refreshResponseCurve());
        eq.prepareToPlay(8000, 256); if (panel.linear) panel.updateLinearInformation();
        check(tag + "low sample rate invalidates logarithmic frequency geometry", panel.refreshResponseCurve() && panel.refreshResponsePresentation()
            && panel.cachedResponseKey->rate == 8000 && !panel.refreshResponseCurve());
        eq.releaseResources(); eq.prepareToPlay(48000, 256); if (panel.linear) panel.updateLinearInformation();
        check(tag + "return to48k updates curve and preparation caption", panel.refreshResponseCurve() && panel.refreshResponsePresentation());
        panel.setSize(1080, 884);
        check(tag + "resize invalidates curve coordinates", panel.refreshResponseCurve() && panel.refreshResponsePresentation()
            && panel.cachedResponseKey->area == panel.plot());
        const auto cached = paintRegion(panel, panel.responseScreenBounds());
        ParametricEqEditor fresh(eq); fresh.stopTimer(); fresh.setSize(panel.getWidth(), panel.getHeight());
        fresh.probePosition = panel.probePosition; fresh.refreshProbe();
        const auto reference = paintRegion(fresh, fresh.responseScreenBounds());
        const juce::Image::BitmapData left(cached, juce::Image::BitmapData::readOnly), right(reference, juce::Image::BitmapData::readOnly);
        bool identical = left.pixelStride == right.pixelStride;
        for (int y = 0; identical && y < cached.getHeight(); ++y)
            identical = std::memcmp(left.getLinePointer(y), right.getLinePointer(y), size_t(cached.getWidth() * left.pixelStride)) == 0;
        check(tag + "reused response screen pixels equal a fresh editor", identical && panel.responseClipped == fresh.responseClipped);
        check(tag + "screen damage includes probe and status rows", panel.responseScreenBounds().contains(panel.probeReadout.getBounds())
            && panel.responseScreenBounds().contains({38, 324, 570, 16}));
        panel.timerCallback(); check(tag + "ordinary timer is idle after presentation caught up", !panel.refreshResponsePresentation());
        auto* evidence = new juce::DynamicObject(); evidence->setProperty("mode", mode == ParametricEqProcessor::PhaseMode::linearPhase ? "linear" : "minimum");
        evidence->setProperty("idleObservations", 64); evidence->setProperty("idleCurveRebuilds", idleBuilds);
        evidence->setProperty("idleResponseInvalidations", idleInvalidations); evidence->setProperty("idleObservationMicroseconds", idleMicros);
        evidence->setProperty("scope", "Local cache and presentation work only; not whole-window FPS, OS mouse gestures or audio CPU.");
        std::array<double, 513> frequencies{}, scalar{};
        for (size_t i = 0; i < frequencies.size(); ++i)
            frequencies[i] = 20.0 * std::pow(1000.0, double(i) / 512.0);
        auto settings = eq.settings();
        double scalarMs = 0, preparedMs = 0, maxError = 0;
        for (int sweep = 0; sweep < 32; ++sweep)
        {
            settings.bands[2].gainDb = float(sweep - 16) * 0.5f;
            const double start = juce::Time::getMillisecondCounterHiRes();
            for (size_t i = 0; i < frequencies.size(); ++i)
                scalar[i] = ParametricEqProcessor::responseDb(settings, 48000, frequencies[i]);
            const double split = juce::Time::getMillisecondCounterHiRes();
            const ParametricEqProcessor::TargetResponse prepared(settings, 48000);
            for (size_t i = 0; i < frequencies.size(); ++i)
                maxError = std::max(maxError, std::abs(scalar[i] - prepared.atHz(frequencies[i])));
            scalarMs += split - start;
            preparedMs += juce::Time::getMillisecondCounterHiRes() - split;
        }
        check(tag + "prepared five-band curve agrees with every single-frequency readout", maxError == 0);
        evidence->setProperty("scalarSweepMs", scalarMs / 32);
        evidence->setProperty("preparedSweepMs", preparedMs / 32);
        evidence->setProperty("maxResponseDifferenceDb", maxError);
        eqRenderingEvidence.add(juce::var(evidence));
        eq.releaseResources();
    }
    {
        ControlLevelEnvelope response;
        response.accept(.5f,1000); const auto unitySettingPeak=response.levelDb;
        check("meter reports actual PCM peak in dBFS independently of any gain setting",std::abs(unitySettingPeak+6.0206f)<.001f);
        response.accept(0,1010); response.advance(1260);
        check("meter release uses elapsed time and preserves its held peak",std::abs(response.levelDb-(unitySettingPeak-6.f))<.01f && std::abs(response.holdDb-unitySettingPeak)<.001f);
        response.accept(std::numeric_limits<float>::quiet_NaN(),1300);
        check("invalid signal immediately clears meter rather than holding fabricated data",!response.available && response.levelDb==-60);
        struct CountedTheme : hifi::LookAndFeel
        {
            int bodies=0;
            void drawRotarySlider(juce::Graphics& g,int x,int y,int w,int h,float p,float a,float b,juce::Slider& control) override
            { ++bodies; hifi::LookAndFeel::drawRotarySlider(g,x,y,w,h,p,a,b,control); }
        } meterTheme;
        juce::Component host; host.setBounds(0,0,360,260); host.addToDesktop(0); host.setVisible(true);
        struct MeterProbe final : MeteredSlider
        {
            int changes = 0;
            void repaintSignalLights(juce::Rectangle<int> area) override
            {
                ++changes;
                MeteredSlider::repaintSignalLights(area);
            }
        } dial;
        dial.setLookAndFeel(&meterTheme); dial.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        dial.setRange(-60,18,.1);dial.setValue(-9,juce::dontSendNotification);dial.setBounds(12,12,216,210);
        hifi::installSignalMeter(dial); host.addAndMakeVisible(dial);
        int parameterWrites=0;dial.onValueChange=[&] { ++parameterWrites; };
        dial.setSignalPeak(.25f,true);
        juce::Image frame(juce::Image::ARGB,216,210,true);auto screen=std::make_unique<juce::Graphics>(frame);
        const auto started=juce::Time::getMillisecondCounterHiRes();
        for(int n=0;n<120;++n) dial.paint(*screen);
        const auto cachedTime=juce::Time::getMillisecondCounterHiRes()-started;
        check("120 dynamic meter frames reuse one high detail dial face",meterTheme.bodies==1 && dial.signalAvailable());
        check("meter animation never changes the attached gain parameter",parameterWrites==0 && dial.getValue()==-9);
        dial.setValue(-12,juce::dontSendNotification);dial.paint(*screen);
        check("moving a gain control invalidates its cached physical face",meterTheme.bodies==2);
        dial.setSignalPeak(1.25f,true);dial.paint(*screen);
        check("overload remains observable above zero dBFS",dial.signalDb()>0 && meterTheme.bodies==2);
        screen.reset(); // Flush the native image renderer before PNG readback.
        check("cached face and multicolour meter produce visible pixels",frame.getPixelAt(108,100).getAlpha()>0);
        if(auto stream=directory.getChildFile("signal-meter-dial.png").createOutputStream()) juce::PNGImageFormat().writeImageToStream(frame,*stream);
        dial.setSignalPeak(0,false);
        check("disconnected meter clears immediately while keeping the gain",!dial.signalAvailable() && dial.getValue()==-12);
        constexpr float weakPeak = .00015848932f; // -76 dBFS
        const auto verifyPresence = [&](MeteredSlider& control, const juce::String& label)
        {
            const auto render = [&]
            {
                juce::Image image(juce::Image::ARGB, control.getWidth(), control.getHeight(), true, juce::SoftwareImageType());
                juce::Graphics g(image);
                control.paintSignalLights(g);
                return image;
            };
            control.setSignalPeak(0, false);
            control.setSignalPeak(weakPeak, true, hifi::subscaleSignal(weakPeak));
            const auto weak = control.segmentLights();
            const auto on = render();
            // The raw block is now silent. Keep the display peak identical.
            control.setSignalPeak(weakPeak, true, hifi::subscaleSignal(0.f));
            const auto silent = control.segmentLights();
            const auto off = render();
            bool changed = false;
            for (int y=0; y<on.getHeight(); ++y)
                for (int x=0; x<on.getWidth(); ++x)
                    changed |= on.getPixelAt(x,y) != off.getPixelAt(x,y);
            check(label + " subscale light clears independently of the held display peak",
                changed && weak.subscale && weak.available && !weak.over && weak.lit == 0 && weak.held == -1
                && !silent.subscale && silent.available && silent.lit == 0 && silent.held == -1);
        };
        verifyPresence(dial, "rotary");
        const int changes = dial.changes;
        dial.setSignalPeak(weakPeak, true, true);
        dial.setSignalPeak(weakPeak * .75f, true, true);
        dial.setSignalPeak(weakPeak, true, true);
        const bool oneChange = dial.changes == changes + 1 && dial.segmentLights().subscale;
        dial.setSignalPeak(weakPeak, true);
        check("only entry and exit repaint the subscale light, legacy calls default off",
            oneChange && dial.changes == changes + 2 && !dial.segmentLights().subscale && !parameterWrites);
        dial.setSignalPeak(.001f, true, hifi::subscaleSignal(.001f));
        check("the -60 dBFS boundary is not below scale", !dial.segmentLights().subscale && !dial.segmentLights().lit);
        dial.setSignalPeak(weakPeak, true, true);
        dial.setSignalSource([=] { return weakPeak; });
        check("switching to a display-only provider clears raw presence", dial.signalAvailable() && !dial.segmentLights().subscale);
        dial.setSignalSource([=] { return MeteredSlider::SignalReading(.25f, weakPeak); });
        const bool subscaleWithTail = dial.segmentLights().subscale && dial.signalDb() > -13.f;
        dial.setSignalSource([] { return MeteredSlider::SignalReading(.25f, 0.f); });
        check("a provider can distinguish a weak block from a tail at the same display level",
            subscaleWithTail && !dial.segmentLights().subscale && dial.signalDb() > -13.f && !parameterWrites);
        dial.clearSignalSource();
        dial.setSignalPeak(weakPeak, true, true);
        dial.setSignalPeak(weakPeak, false, true);
        check("unavailable input clears even a supplied presence flag", !dial.signalAvailable() && !dial.segmentLights().subscale);
        dial.setSignalPeak(.5f, true, true); // A previous peak can still be decaying.
        const auto expiryDeadline=GetTickCount64()+400;
        while(GetTickCount64()<expiryDeadline)
        {
            MSG message{};
            while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
            {
                if(message.message==WM_QUIT) { PostQuitMessage(int(message.wParam));break; }
                TranslateMessage(&message);DispatchMessageW(&message);
            }
            Sleep(2);
        }
        check("a stale snapshot expires even while the control stays visible",!dial.signalAvailable() && !dial.segmentLights().subscale);
        // Compare the bounded damage repaint with the unconstrained renderer,
        // including removal of previously illuminated pixels and the fader cap.
        for(const auto style : {juce::Slider::LinearVertical,juce::Slider::LinearHorizontal})
        {
            MeteredSlider fader;fader.setLookAndFeel(&meterTheme);fader.setSliderStyle(style);
            fader.setRange(-60,18,.1);fader.setValue(-9,juce::dontSendNotification);
            fader.setBounds(0,0,style==juce::Slider::LinearVertical?127:300,style==juce::Slider::LinearVertical?240:96);
            host.addAndMakeVisible(fader);hifi::installSignalMeter(fader);
            verifyPresence(fader, style == juce::Slider::LinearVertical ? "vertical" : "horizontal");
            juce::Rectangle<int> damage;fader.setMeterPainter([&](juce::Graphics& g,MeteredSlider& control)
            {damage=g.getClipBounds();hifi::paintSignalMeter(g,control);});
            fader.setSignalPeak(.5f,true);juce::Image old(juce::Image::ARGB,fader.getWidth(),fader.getHeight(),true);
            {juce::Graphics g(old);fader.paint(g);}
            fader.setSignalPeak(.9f,true);juce::Image expected(juce::Image::ARGB,fader.getWidth(),fader.getHeight(),true);
            fader.setMeterRepaintBounds(fader.getLocalBounds());{juce::Graphics g(expected);fader.paint(g);}
            fader.setMeterRepaintBounds({});juce::Image probe(juce::Image::ARGB,fader.getWidth(),fader.getHeight(),true);
            {juce::Graphics g(probe);fader.paint(g);}const auto repaintRegion=damage;
            // JUCE restores the parent under a translucent child before repainting.
            // Our parent here is transparent; do not alpha-composite the cached
            // fader face twice over its previous face.
            auto partial=old.createCopy();partial.clear(repaintRegion);
            {juce::Graphics g(partial);g.reduceClipRegion(repaintRegion);fader.paint(g);}
            bool equal=true,changed=false;for(int y=0;y<expected.getHeight();++y)for(int x=0;x<expected.getWidth();++x)
            {
                equal &= expected.getPixelAt(x,y)==partial.getPixelAt(x,y);
                changed |= expected.getPixelAt(x,y)!=old.getPixelAt(x,y);
            }
            check(juce::String(style==juce::Slider::LinearVertical?"vertical":"horizontal")
                +" LED damage preserves unconstrained full-frame pixels and reduces repaint area",equal && changed && fader.signalAvailable()
                && repaintRegion.getWidth()*repaintRegion.getHeight()<fader.getWidth()*fader.getHeight()/4);
            fader.setLookAndFeel(nullptr);
        }
        int sourceReads=0;float availablePeak=-1;
        dial.setSignalSource([&]{++sourceReads;return availablePeak;});
        const auto pump=[&](DWORD ms)
        {
            const auto until=GetTickCount64()+ms;
            while(GetTickCount64()<until)
            {
                MSG message{};while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
                {if(message.message==WM_QUIT){PostQuitMessage(int(message.wParam));break;}TranslateMessage(&message);DispatchMessageW(&message);}
                Sleep(2);
            }
        };
        pump(130);check("unavailable visible provider retries at reduced cadence",!dial.signalAvailable() && sourceReads>=2 && sourceReads<=5);
        availablePeak=.5f;pump(160);check("provider recovers without reopening or rebinding the editor",dial.signalAvailable() && std::abs(dial.signalDb()+6.0206f)<.001f);
        availablePeak=-1;pump(40);check("provider loss clears stale native level",!dial.signalAvailable());
        dial.setVisible(false);const auto readsBeforeHide=sourceReads;pump(140);
        check("hidden unavailable control stops polling its source",sourceReads==readsBeforeHide);
        dial.setVisible(true);availablePeak=.25f;pump(160);
        check("visible control resumes reading after hidden unavailable interval",dial.signalAvailable() && std::abs(dial.signalDb()+12.0412f)<.001f);
        dial.clearSignalSource();
        dial.setLookAndFeel(nullptr); host.setVisible(false);host.removeFromDesktop();
        auto* timing=new juce::DynamicObject();timing->setProperty("frames",120);timing->setProperty("cachedPaintSubmissionMs",cachedTime);
        timing->setProperty("scope","Single offscreen control software painting, not whole app FPS or audio performance");
        directory.getChildFile("signal-meter-render-timing.json").replaceWithText(juce::JSON::toString(juce::var(timing),true));
    }
    for(bool precise : {false,true})
    {
        ChannelAlignmentProcessor alignment(precise);std::unique_ptr<juce::AudioProcessorEditor> editor(alignment.createEditor());
        auto* left=dynamic_cast<MeteredSlider*>(findControl(*editor,"leftGainDb"));
        auto* right=dynamic_cast<MeteredSlider*>(findControl(*editor,"rightGainDb"));
        auto* delay=dynamic_cast<juce::Slider*>(findControl(*editor,"leftDelayMs"));
        editor->addToDesktop(0);editor->setVisible(true);hifi::bindSignalMeters(*editor,[]{return .9f;});
        alignment.prepareToPlay(48000,256);juce::AudioBuffer<float> samples(2,256);juce::MidiBuffer midi;
        for(int n=0;n<256;++n){samples.setSample(0,n,.4f);samples.setSample(1,n,-.1f);}alignment.processBlock(samples,midi);
        const auto until=GetTickCount64()+180;
        while(GetTickCount64()<until)
        {
            MSG message{};while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
            {if(message.message==WM_QUIT){PostQuitMessage(int(message.wParam));break;}TranslateMessage(&message);DispatchMessageW(&message);}
            Sleep(2);
        }
        check(juce::String(precise?"precision":"integer")+" alignment gain rings follow their own PCM, not generic combined node reader",
            left && right && delay && !bool(delay->getProperties()["auraSignalMeter"]) && left->signalAvailable() && right->signalAvailable()
            && std::abs(left->signalDb()-20.f*std::log10(samples.getMagnitude(0,0,256)))<.001f
            && std::abs(right->signalDb()-20.f*std::log10(samples.getMagnitude(1,0,256)))<.001f);
        auto* track = dynamic_cast<juce::Slider*>(findControl(*editor, "leftDelayMsTrack"));
        bool linked = false;
        if (track && delay)
        {
            const auto now = juce::Time::getCurrentTime();
            const auto x = track->getPositionOfValue(0.);
            const juce::Point<float> down(x, track->getHeight() * .5f);
            const auto event = [&](float to, int clicks, bool dragging)
            {
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {to, down.y},
                    juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                    track, track, now, down, now, clicks, dragging);
            };
            const auto to = track->getPositionOfValue(7.5);
            track->mouseDown(event(x, 1, false));
            track->mouseDrag(event(to, 1, true));
            const auto during = alignment.settings();
            linked = std::abs(during.leftDelayMs - 7.5f) < .025f && during.rightDelayMs == 0
                && std::abs(delay->getValue() - during.leftDelayMs) < .0001;
            track->mouseUp(event(to, 1, true));
            track->mouseDoubleClick(event(to, 2, false));
            linked &= alignment.settings().leftDelayMs == 0 && delay->getValue() == 0;
            delay->setValue(.011, juce::sendNotificationSync);
            linked &= std::abs(track->getValue() - .011) < .0001;
        }
        check(juce::String(precise ? "precision" : "integer") + " delay handle follows the pointer and knob and resets just its channel", linked);
        editor->setVisible(false);editor->removeFromDesktop();
    }
    for(const auto mode:{ParametricEqProcessor::PhaseMode::minimumPhase,ParametricEqProcessor::PhaseMode::linearPhase})
    {
        auto ownedEq=std::make_unique<ParametricEqProcessor>(mode);auto& eq=*ownedEq;
        auto ownedEditor=std::make_unique<ParametricEqEditor>(eq);auto& editor=*ownedEditor;
        const auto before=eq.settings();const auto latency=eq.getLatencySamples();
        editor.addToDesktop(0);editor.setVisible(true);bool tags=true,dark=true,actual=true;std::vector<MeteredSlider*> meters;
        for(const auto& id:{"preamp","band1Gain","band2Gain","band3Gain","band4Gain","band5Gain"})
        {
            auto* meter=dynamic_cast<MeteredSlider*>(findControl(editor,id));tags &= meter && bool(meter->getProperties()["auraSignalMeter"]);
            dark &= meter && !meter->signalAvailable();if(meter)meters.push_back(meter);
        }
        auto* hz=findControl(editor,"band3Hz");auto* q=findControl(editor,"band3Q");
        const auto prefix=mode==ParametricEqProcessor::PhaseMode::linearPhase?"linear PEQ meters ":"minimum PEQ meters ";
        check(juce::String(prefix)+"all six gains tagged, frequency/Q excluded and stopped readers dark",tags && dark && hz && q
            && !bool(hz->getProperties()["auraSignalMeter"]) && !bool(q->getProperties()["auraSignalMeter"]));
        hifi::bindSignalMeters(editor,[]{return .25f;});
        actual = meters.size() == 6;
        for (int band = 0; band < 5 && meters.size() == 6; ++band)
        {
            editor.selectBand(band);
            const auto* meter = meters[size_t(band + 1)];
            actual &= meter->isShowing() && meter->signalAvailable() && std::abs(meter->signalDb()+12.0412f)<.001f;
        }
        actual &= !meters.empty() && meters.front()->signalAvailable() && std::abs(meters.front()->signalDb()+12.0412f)<.001f;
        check(juce::String(prefix)+"common actual output binding leaves parameters and PDC unchanged",actual && eq.settings()==before && eq.getLatencySamples()==latency);
        editor.selectBand(2);
        auto* gain=dynamic_cast<MeteredSlider*>(findControl(editor,"band3Gain"));if(gain)gain->setValue(6,juce::sendNotificationSync);
        const bool independent = eq.settings().bands[2].gainDb == 6 && gain && gain->signalAvailable()
            && std::abs(gain->signalDb()+12.0412f)<.001f;
        check(juce::String(prefix)+"gain target never fabricates a meter level",independent);
        for(auto* meter:meters)meter->clearSignalSource();bool cleared=true;for(auto* meter:meters)cleared &= !meter->signalAvailable();
        check(juce::String(prefix)+"reader removal clears all six displays",cleared && eq.settings().bands[2].gainDb==6);
        editor.setVisible(false);editor.removeFromDesktop();
        const auto beforeReflow=eq.settings();
        NativeEditorViewport firstView(ownedEditor.release(),{1004,420});editor.setVisible(true);
        auto* viewport=dynamic_cast<juce::Viewport*>(firstView.getChildComponent(0));
        auto* frontPreamp=findControl(editor,"preamp");auto* frontHeadroom=findControl(editor,"eqHeadroom");
        auto* presets=findControl(editor,"eqActions");
        bool visible=viewport && editor.getWidth()<=viewport->getViewWidth();
        bool everyday = visible && editor.detailView.isVisible() && !editor.detailed && !editor.compareA.isVisible()
            && !editor.compareB.isVisible() && !editor.copyTuningButton.isVisible() && editor.preamp.isRotary();
        for (int i = 1; i <= 5; ++i)
        {
            const auto id = "band"+juce::String(i);
            auto* dial=dynamic_cast<juce::Slider*>(findControl(editor,id+"Gain"));
            auto* frequency=findControl(editor,id+"Hz");
            everyday &= dial && dial->isVisible() && dial->getParentComponent()->isVisible()
                && dial->isRotary() && dial->getTextBoxHeight()>=24 && dial->isDoubleClickReturnEnabled()
                && frequency && !frequency->isVisible() && viewport
                && viewport->getViewArea().contains(editor.getLocalArea(dial,dial->getLocalBounds()));
        }
        check(juce::String(prefix)+"all five original gain controls are visible on the first page",everyday);
        editor.detailView.onClick();
        for(auto* item:{frontPreamp,frontHeadroom,presets,static_cast<juce::Component*>(gain),hz,q})
            visible &= item && item->isVisible() && viewport && viewport->getViewArea().contains(editor.getLocalArea(item,item->getLocalBounds()));
        check(juce::String(prefix)+"curve deck and preamp actions fit minimum embedded first view",visible
            && !viewport->getVerticalScrollBar().isVisible()
            && !frontPreamp->getBounds().intersects(frontHeadroom->getBounds())
            && !frontHeadroom->getBounds().intersects(presets->getBounds()));
        editor.detailView.onClick();
        check(juce::String(prefix)+"first-view reflow retains exact parameters and latency",!editor.detailed && editor.selectedBand==2
            && eq.settings()==beforeReflow && eq.getLatencySamples()==latency);
        const auto image=firstView.createComponentSnapshot(firstView.getLocalBounds(),true,1.5f);
        auto stream=directory.getChildFile(mode==ParametricEqProcessor::PhaseMode::linearPhase?"linear-peq-first-view.png":"peq-first-view.png").createOutputStream();
        check(juce::String(prefix)+"minimum first-view faceplate renders",stream && juce::PNGImageFormat().writeImageToStream(image,*stream));
    }
    for(const auto phase:{GraphicEqProcessor::PhaseMode::minimumPhase,GraphicEqProcessor::PhaseMode::linearPhase})
    {
        auto ownedEffect=std::make_unique<GraphicEqProcessor>(phase);auto& effect=*ownedEffect;
        std::string error;const GraphicEqCurve curve{{{20,0},{1000,0},{20000,0}},0};effect.setCurve(curve,error);
        auto ownedEditor=std::make_unique<GraphicEqEditor>(effect);auto& editor=*ownedEditor;
        editor.setCurveCommitAction([](auto,auto){});editor.addToDesktop(0);editor.setVisible(true);
        auto* gain=dynamic_cast<MeteredSlider*>(findControl(editor,"curveGain"));auto* preamp=dynamic_cast<MeteredSlider*>(findControl(editor,"curvePreamp"));
        auto* frequency=findControl(editor,"curveFrequency");const auto before=effect.curve();
        const auto prefix=phase==GraphicEqProcessor::PhaseMode::linearPhase?"linear curve meters ":"minimum curve meters ";
        check(juce::String(prefix)+"both target gain rings start dark without falsely tagging frequency",gain && preamp && frequency
            && bool(gain->getProperties()["auraSignalMeter"]) && bool(preamp->getProperties()["auraSignalMeter"])
            && !bool(frequency->getProperties()["auraSignalMeter"]) && !gain->signalAvailable() && !preamp->signalAvailable());
        hifi::bindSignalMeters(editor,[]{return .5f;});
        check(juce::String(prefix)+"rings use common output reader with draft clarification",gain && preamp && gain->signalAvailable() && preamp->signalAvailable()
            && std::abs(gain->signalDb()+6.0206f)<.001f && std::abs(preamp->signalDb()+6.0206f)<.001f
            && gain->getDescription().contains(juce::String::fromUTF8("未应用草稿")));
        if(gain)gain->setValue(6,juce::sendNotificationSync);if(preamp)preamp->setValue(-3,juce::sendNotificationSync);
        check(juce::String(prefix)+"unapplied curve does not change observed output or applied processor curve",gain && preamp
            && effect.curve()==before && editor.hasUnappliedDraft() && std::abs(gain->signalDb()+6.0206f)<.001f && std::abs(preamp->signalDb()+6.0206f)<.001f);
        if(gain)gain->clearSignalSource();if(preamp)preamp->clearSignalSource();editor.setVisible(false);editor.removeFromDesktop();
    }
    {
        const juce::String text("Preamp: -3 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        const juce::String parametric("Preamp: -6 dB\nFilter 1: ON PK Fc 1000 Hz Gain 3 dB Q 1\n");
        auto panel = std::make_unique<EqTextPastePanel>(text);
        int accepted = 0, cancelled = 0; juce::String adopted; auto adoptedPhase = GraphicEqDesign::PhaseMode::minimumPhase;
        panel->onAccept = [&](juce::String value, GraphicEqDesign::PhaseMode phase) { ++accepted; adopted = value; adoptedPhase = phase; };
        panel->onCancel = [&] { ++cancelled; };
        check("Paste EQ valid current target enables apply without a clipboard read", panel->applyButton.isEnabled()
            && panel->preview.validText() && panel->preview.curve && panel->getText() == text && !panel->isLinearPhase());
        check("Paste EQ target includes preamp once", std::abs(GraphicEqDesign::targetDb(*panel->preview.curve, 1000) + 3) < 1e-9);
        panel->linearButton.setToggleState(true, juce::sendNotificationSync);
        check("Paste EQ phase control uses same strict linear consumer", panel->isLinearPhase() && panel->preview.validText()
            && panel->preview.document["eqTextImport"]["phaseMode"].toString() == "linear");
        panel->editor.setText(parametric, false); panel->editor.onTextChange();
        check("Paste EQ switches from curve to linear parametric without retaining the old target", panel->applyButton.isEnabled()
            && !panel->preview.curve && panel->preview.document["lanes"][0]["slots"][0]["builtin"].toString() == "parametric-eq-linear");
        panel->minimum.setToggleState(true, juce::sendNotificationSync);
        check("Paste EQ parameter text can return to minimum mode", !panel->isLinearPhase() && panel->applyButton.isEnabled() && !panel->preview.curve);
        const juce::String oversized(std::string(65537, 'x'));
        panel->editor.setText(oversized, false); panel->editor.onTextChange();
        check("Paste EQ oversize is rejected without truncating raw input", panel->getText() == oversized
            && panel->bytes == 65537 && !panel->applyButton.isEnabled() && !panel->preview.validText());
        panel->editor.setText({}, false); panel->editor.onTextChange();
        check("Paste EQ empty input clears prior document", !panel->applyButton.isEnabled() && !panel->preview.document.isObject());
        const unsigned char malformed[]{0xc3, 0x28};
        panel->preview.previewText({reinterpret_cast<const char*>(malformed), 2}, "synthetic");
        check("Paste EQ memory preview rejects malformed UTF8", !panel->preview.validText() && !panel->preview.curve);
        panel->editor.setText(text, false); panel->editor.onTextChange();
        panel->editor.setText("invalid", false); panel->applyButton.onClick();
        check("Paste EQ apply reparses even when text notification was delayed", accepted == 0 && !panel->applyButton.isEnabled() && !panel->preview.validText());
        panel->editor.setText(text, false); panel->editor.onTextChange();
        panel->editor.keyPressed(juce::KeyPress(juce::KeyPress::returnKey));
        check("Paste EQ Return edits multiline text without adopting", accepted == 0 && cancelled == 0);
        for (const auto size : {juce::Point<int>(780, 500), juce::Point<int>(1040, 720)})
        {
            panel->setSize(size.x, size.y);
            check("Paste EQ essential controls fit " + juce::String(size.x), panel->getLocalBounds().contains(panel->applyButton.getBounds())
                && panel->getLocalBounds().contains(panel->cancelButton.getBounds()) && !panel->editor.getBounds().intersects(panel->preview.getBounds()));
            auto output = directory.getChildFile("paste-eq-" + juce::String(size.x) + "x" + juce::String(size.y) + ".png").createOutputStream();
            check("Paste EQ actual analog service panel renders " + juce::String(size.x), output
                && juce::PNGImageFormat().writeImageToStream(panel->createComponentSnapshot(panel->getLocalBounds(), true, 1.5f), *output));
        }
        constexpr auto shortPhase = GraphicEqDesign::PhaseMode::shortLinearPhase;
        const auto actualText = panel->getText();
        panel->shortLinearButton.setToggleState(true, juce::sendNotificationSync);
        check("Paste EQ short phase previews actual import mode without changing the source text",
            panel->phaseMode() == shortPhase && panel->preview.document["eqTextImport"]["phaseMode"].toString() == "linear-short"
                && panel->getText() == actualText);
        panel->applyButton.onClick(); panel->applyButton.onClick(); panel->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey));
        check("Paste EQ accepts short phase and exact text once", accepted == 1 && adopted == actualText && adoptedPhase == shortPhase && cancelled == 0);
        EqTextPastePanel cancel(text); cancel.onCancel = [&] { ++cancelled; };
        cancel.editor.onEscapeKey(); cancel.keyPressed(juce::KeyPress(juce::KeyPress::escapeKey));
        check("Paste EQ Escape in text and panel cancels only once", cancelled == 1);
    }
    {
        const auto fixtures = directory.getChildFile("eq-file-preview");
        fixtures.createDirectory();
        const auto graphic = fixtures.getChildFile("synthetic-graphic.txt");
        const auto parametric = fixtures.getChildFile("synthetic-parametric.txt");
        const juce::String graphicText("Preamp: -3 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        const juce::String parametricText("Preamp: -6 dB\nFilter 1: ON PK Fc 1000 Hz Gain 3 dB Q 1\n");
        check("EQ preview own synthetic fixtures written", graphic.replaceWithText(graphicText, false, false, "\n")
            && parametric.replaceWithText(parametricText, false, false, "\n"));
        auto preview = std::make_unique<EqTextFilePreview>(GraphicEqDesign::PhaseMode::minimumPhase, 44100);
        auto linear = std::make_unique<EqTextFilePreview>(GraphicEqDesign::PhaseMode::linearPhase);
        const auto empty = [](const EqTextFilePreview& p)
        { return !p.valid && !p.document.isObject() && !p.curve; };
        const auto render = [&](EqTextFilePreview& p, const char* filename)
        {
            auto stream = directory.getChildFile(filename).createOutputStream();
            return stream && juce::PNGImageFormat().writeImageToStream(
                p.createComponentSnapshot(p.getLocalBounds(), true, 1.5f), *stream);
        };
        check("EQ preview initial selection is empty", empty(*preview));
        preview->selectedFileChanged(graphic);
        check("EQ preview strict GraphicEQ document and target", preview->valid && preview->document.isObject()
            && preview->curve && preview->document["eqTextImport"]["kind"].toString() == "graphic-eq");
        check("EQ preview target includes preamp exactly once", preview->curve
            && std::abs(GraphicEqDesign::targetDb(*preview->curve, 20) + 9) < 1e-9
            && std::abs(GraphicEqDesign::targetDb(*preview->curve, 1000) + 3) < 1e-9
            && std::abs(GraphicEqDesign::targetDb(*preview->curve, 20000) + 6) < 1e-9);
        constexpr auto shortPhase = GraphicEqDesign::PhaseMode::shortLinearPhase;
        preview->phaseSelector.setSelectedId(int(shortPhase) + 1, juce::sendNotificationSync);
        check("EQ file preview selects short phase and shows its 44.1 kHz delay floor",
            preview->phaseSelector.isVisible() && preview->valid && preview->phaseMode() == shortPhase
                && preview->document["eqTextImport"]["phaseMode"].toString() == "linear-short"
                && preview->status.contains("52.2 ms"));
        check("EQ preview analog target faceplate renders", render(*preview, "eq-file-preview.png"));
        preview->setSize(300, 400);
        check("EQ preview compact faceplate renders", render(*preview, "eq-file-preview-compact.png"));
        linear->selectedFileChanged(graphic);
        check("EQ preview linear GraphicEQ uses strict linear importer", linear->valid && linear->curve
            && linear->document["eqTextImport"]["phaseMode"].toString() == "linear");
        preview->phaseSelector.setSelectedId(int(GraphicEqDesign::PhaseMode::minimumPhase) + 1, juce::sendNotificationSync);
        preview->selectedFileChanged(parametric);
        check("EQ preview parametric file clears old shared target without inventing response", preview->valid
            && preview->document.isObject() && !preview->curve);
        check("EQ preview parametric faceplate renders", render(*preview, "eq-file-preview-parametric.png"));
        linear->selectedFileChanged(parametric);
        check("EQ file preview supports choosing a phase for parametric text", linear->valid && !linear->curve
            && linear->phaseSelector.isVisible() && linear->document["eqTextImport"]["phaseMode"].toString() == "linear");
        {
            auto processor = std::make_unique<GraphicEqProcessor>(shortPhase);
            GraphicEqCurve target{{{20, -4}, {1000, 1}, {20000, -2}}, -2};
            std::string problem;
            const bool initialized = processor->setCurve(target, problem);
            auto native = std::make_unique<GraphicEqEditor>(*processor);
            native->stopTimer();
            const auto exported = native->curveTargetText();
            const auto path = fixtures.getChildFile("yourrack-short-phase.txt");
            const bool written = initialized && exported.isNotEmpty() && path.replaceWithText(exported, false, false, "\n");
            EqTextFilePreview own;
            own.selectedFileChanged(path);
            const auto bytes = exported.toStdString();
            const auto plain = graphicText.toStdString();
            check("actual Curve EQ export restores short phase and exact points in file import",
                written && own.curve && *own.curve == target && own.phaseMode() == shortPhase
                && own.phaseForRead(path, bytes) == shortPhase
                && own.document["eqTextImport"]["phaseMode"].toString() == "linear-short");
            check("phase metadata changed between preview and read blocks implicit selection", !own.phaseForRead(path, plain));
            own.phaseSelector.setSelectedId(1, juce::sendNotificationSync);
            check("file phase selector takes precedence over exported mode",
                own.phaseMode() == GraphicEqDesign::PhaseMode::minimumPhase
                && own.phaseForRead(path, bytes) == GraphicEqDesign::PhaseMode::minimumPhase);
            own.selectedFileChanged(graphic);
            check("unmarked GraphicEQ still uses the default phase", own.phaseMode() == GraphicEqDesign::PhaseMode::minimumPhase);
            EqTextPastePanel pasteOwn(exported);
            check("pasted Curve EQ export synchronizes the displayed and selected short phase",
                pasteOwn.applyButton.isEnabled() && pasteOwn.shortLinearButton.getToggleState()
                && pasteOwn.phaseMode() == shortPhase);
            pasteOwn.minimum.setToggleState(true, juce::sendNotificationSync);
            auto accepted = shortPhase;
            pasteOwn.onAccept = [&](juce::String, GraphicEqDesign::PhaseMode selected) { accepted = selected; };
            pasteOwn.applyButton.onClick();
            check("paste respects an explicit phase override when applied",
                accepted == GraphicEqDesign::PhaseMode::minimumPhase);
        }
        const auto rejected = fixtures.getChildFile("rejected.txt");
        const std::array<juce::String, 3> badText{{"", "GraphicEQ: 20 0; 20000 0\nFilter 1: ON PK Fc 1000 Hz Gain 3 dB Q 1\n",
            "GraphicEQ: 20 invalid; 20000 0\n"}};
        for (size_t i = 0; i < badText.size(); ++i)
        {
            preview->selectedFileChanged(graphic);
            const bool wrote = rejected.replaceWithText(badText[i]);
            preview->selectedFileChanged(rejected);
            check("EQ preview invalid selection clears prior state " + juce::String(int(i)), wrote && empty(*preview));
        }
        preview->selectedFileChanged(graphic);
        const std::string oversized(65537, 'x');
        const bool wroteOversized = rejected.replaceWithData(oversized.data(), oversized.size());
        preview->selectedFileChanged(rejected);
        check("EQ preview rejects over 64 KiB and clears old target", wroteOversized && empty(*preview));
        preview->selectedFileChanged(graphic);
        const unsigned char invalidUtf8[]{0xc3, 0x28};
        const bool wroteInvalid = rejected.replaceWithData(invalidUtf8, sizeof(invalidUtf8));
        preview->selectedFileChanged(rejected);
        check("EQ preview rejects invalid UTF8 and clears old target", wroteInvalid && empty(*preview));
        check("EQ preview rejection faceplate renders", render(*preview, "eq-file-preview-rejected.png"));
        preview->selectedFileChanged(graphic); preview->selectedFileChanged(fixtures);
        check("EQ preview selecting directory clears prior target", empty(*preview));
        preview->selectedFileChanged(graphic); preview->selectedFileChanged({});
        check("EQ preview clearing selection clears prior target", empty(*preview));
        check("EQ preview never rewrites selected files", graphic.loadFileAsString() == graphicText
            && parametric.loadFileAsString() == parametricText);
        {
            juce::Component host;
            host.setLookAndFeel(&preview->theme); host.setSize(1100, 700);
            juce::WildcardFileFilter filter("*.txt", "", "EQ text");
            juce::FileBrowserComponent browser(juce::FileBrowserComponent::openMode
                | juce::FileBrowserComponent::canSelectFiles, fixtures, &filter, preview.get());
            juce::FileChooserDialogBox dialog("EQ import preview", {}, browser, false, hifi::base, &host);
            dialog.centreWithDefaultSize(nullptr);
            preview->sizeChooser();
            preview->selectedFileChanged(graphic);
            auto stream = directory.getChildFile("eq-file-preview-chooser.png").createOutputStream();
            check("EQ preview actual JUCE chooser composition renders", stream
                && juce::PNGImageFormat().writeImageToStream(dialog.createComponentSnapshot(dialog.getLocalBounds(), true, 1.5f), *stream));
            check("EQ preview actual chooser keeps a readable plot width", preview->getWidth() >= 230
                && preview->plotArea().getWidth() >= 170 && preview->getHeight() >= 350);
            dialog.setSize(780, 500);
            preview->selectedFileChanged(graphic);
            auto compact = directory.getChildFile("eq-file-preview-chooser-compact.png").createOutputStream();
            check("EQ preview minimum chooser preserves readable target and status", preview->getWidth() >= 230
                && preview->getHeight() >= 350 && compact
                && juce::PNGImageFormat().writeImageToStream(dialog.createComponentSnapshot(dialog.getLocalBounds(), true, 1.5f), *compact));
            host.setLookAndFeel(nullptr);
        }
    }
    for (const auto mode : {MidSideMode::encode, MidSideMode::decode})
    {
        MidSideProcessor matrix(mode); juce::MemoryBlock before, after; matrix.getStateInformation(before);
        std::unique_ptr<juce::AudioProcessorEditor> editor(matrix.createEditor());
        auto* native = dynamic_cast<MidSideEditor*>(editor.get());
        const auto stem = mode == MidSideMode::encode ? "ms-encoder" : "ms-decoder";
        check(juce::String(stem) + " fixed hardware editor and operation tooltip", native && native->getWidth() == 860
            && native->getHeight() == 370 && native->getTooltip().contains("M=(L+R)/2") && matrix.getParameters().isEmpty());
        check(juce::String(stem) + " stopped faceplate renders", native && native->screenshot(directory.getChildFile(juce::String(stem)+"-stopped.png")).isEmpty());
        matrix.prepareToPlay(48000,256);
        check(juce::String(stem) + " prepared fixed matrix renders", native && native->screenshot(directory.getChildFile(juce::String(stem)+"-ready.png")).isEmpty());
        juce::AudioBuffer<float> signal(2, 256); juce::MidiBuffer midi;
        MidSideProcessor::MatrixPeaks peaks{};
        const auto record = [&](float first, float second, const juce::String& suffix) {
            signal.clear();
            signal.setSample(0, 255, first); signal.setSample(1, 255, second);
            matrix.processBlock(signal, midi);
            peaks = matrix.matrixDisplayPeaks();
            const auto target = directory.getChildFile(juce::String(stem) + suffix + ".png");
            return native && native->screenshot(target).isEmpty() ? juce::ImageFileFormat::loadFrom(target) : juce::Image();
        };
        const auto lit = [](const juce::Image& image, int y, bool overload) {
            if (!image.isValid()) return 0;
            int count = 0;
            for (int py = y * 2; py < (y + 10) * 2; ++py)
                for (int px = 610 * 2; px < 790 * 2; ++px) {
                    const auto pixel = image.getPixelAt(px, py);
                    if (overload ? px >= 1570 && pixel.getRed() > 210 && pixel.getGreen() < 130
                        : pixel.getGreen() > 120 && pixel.getGreen() > pixel.getRed() + 30) ++count;
                }
            return count;
        };
        if (mode == MidSideMode::encode) {
            const auto mid = record(-.5f, -.5f, "-mid");
            check("LR to MS pure Mid lights only M on the actual faceplate",
                peaks == MidSideProcessor::MatrixPeaks{.5f,.5f,.5f,0.f}
                && lit(mid, 170, false) > 100 && lit(mid, 216, false) == 0);
            matrix.reset();
            const auto side = record(-.25f, .25f, "-side");
            check("LR to MS pure Side lights only S on the actual faceplate",
                peaks == MidSideProcessor::MatrixPeaks{.25f,.25f,0.f,.25f}
                && lit(side, 170, false) == 0 && lit(side, 216, false) > 100);
        } else {
            const auto overload = record(.75f, .75f, "-over");
            check("MS to LR displays float over-range only on the left without clipping PCM",
                peaks == MidSideProcessor::MatrixPeaks{.75f,.75f,1.5f,0.f}
                && signal.getSample(0, 255) == 1.5f && signal.getSample(1, 255) == 0.f
                && lit(overload, 170, true) > 10 && lit(overload, 216, true) == 0);
        }
        matrix.getStateInformation(after);
        check(juce::String(stem) + " opening and rendering preserves mode state", before == after && matrix.mode() == mode);
        if (mode == MidSideMode::decode) {
            juce::AudioBuffer<float> bad(2,1); bad.setSample(0,0,std::numeric_limits<float>::max()); bad.setSample(1,0,std::numeric_limits<float>::max());
            matrix.processBlock(bad,midi);
            check("ms-decoder actual processing fault faceplate renders", matrix.processingFailed() && native
                && native->screenshot(directory.getChildFile("ms-decoder-fault.png")).isEmpty());
        }
        matrix.releaseResources();
        check(juce::String(stem) + " stopped matrix clears all display peaks",
            matrix.matrixDisplayPeaks() == MidSideProcessor::MatrixPeaks{-1.f,-1.f,-1.f,-1.f});
        editor.reset();
        matrix.prepareToPlay(48000, 256);
        signal.clear(); signal.setSample(0, 255, .5f); signal.setSample(1, 255, .25f);
        matrix.processBlock(signal, midi);
        check(juce::String(stem) + " closed editor leaves audio running without collecting meter peaks",
            matrix.matrixDisplayPeaks() == MidSideProcessor::MatrixPeaks{-1.f,-1.f,-1.f,-1.f}
            && signal.getSample(0, 255) == (mode == MidSideMode::encode ? .375f : .75f)
            && signal.getSample(1, 255) == (mode == MidSideMode::encode ? .125f : .25f));
        matrix.releaseResources();
    }
    {
        const std::array<float, 1> inverted{-1};
        GraphicEqResponsePreview opposite(inverted, 48000), unprepared({}, 0), lowRate(inverted, 32000);
        check("curve preview combines complex phase before magnitude", opposite.db(128, 50, 0) < -120);
        check("curve dry preview retains post-mix trim", opposite.db(128, 0, -3) == -3);
        check("curve preview never invents unprepared or above-Nyquist response", !unprepared.isAvailable()
            && std::isnan(unprepared.db(0, 100, 0)) && std::isnan(lowRate.db(256, 100, 0)));
        std::array<float,33> delayed{}; delayed[16]=1;
        GraphicEqResponsePreview aligned(delayed,48000,16);
        bool flatMix=true;
        for(std::size_t i=0;i<GraphicEqResponsePreview::points;++i)flatMix &= std::abs(aligned.db(i,50,0))<1e-9;
        check("linear phase curve preview aligns dry group delay before MIX",flatMix);
        const std::array<float, 3> ringing{.75f, -.5f, .25f};
        const std::array<float, 1> invalid{std::numeric_limits<float>::infinity()};
        check("transient headroom uses absolute FIR sum rather than DC or frequency-grid maximum",
            std::abs(GraphicEqResponsePreview(ringing, 48000).transientTrimDb() - (-1 - 20 * std::log10(1.5))) < 1e-12);
        check("transient headroom includes dry MIX and refuses missing or nonfinite FIR",
            aligned.transientTrimDb() == -1 && std::isnan(unprepared.transientTrimDb())
            && std::isnan(GraphicEqResponsePreview(invalid, 48000).transientTrimDb()));
    }
    for (const auto phase : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase})
    {
        auto owned = std::make_unique<GraphicEqProcessor>(phase); auto& effect = *owned; std::string error;
        const GraphicEqCurve curve{{{20, 6}, {200, 3}, {2000, 0}, {20000, 6}}, 0};
        effect.setCurve(curve, error); effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorIfNeeded());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get());
        const auto prefix = phase == GraphicEqProcessor::PhaseMode::linearPhase ? "linear" : "minimum";
        check(juce::String(prefix) + " prepared transient headroom stays available through visible curve tools", effect.isPrepared() && panel
            && panel->curveTools.isVisible() && panel->curveTools.isEnabled()
            && !panel->transientHeadroom.isVisible() && panel->transientHeadroom.isEnabled());
        if (panel && effect.isPrepared())
        {
            const auto latency = effect.getLatencySamples(); const auto impulse = effect.preparedImpulse();
            double absoluteSum = 0; for (auto tap : impulse) absoluteSum += std::abs(double(tap));
            effect.setParameterPlain("trim", 6); panel->timerCallback(); panel->transientHeadroom.onClick();
            const auto appliedTrim = effect.outputTrimDb();
            check(juce::String(prefix) + " explicit transient action reduces positive TRIM without changing curve or latency",
                appliedTrim <= -1 - 20 * std::log10(std::max(1., absoluteSum)) + 1e-5
                && appliedTrim >= -24 && effect.curve() == curve && effect.preparedImpulse() == impulse
                && effect.getLatencySamples() == latency);
            panel->timerCallback();
            check(juce::String(prefix) + " transient notice survives normal refresh and controls fit faceplate",
                panel->headroomNotice.isNotEmpty() && panel->getLocalBounds().contains(panel->transientHeadroom.getBounds())
                && !panel->showSource.getBounds().intersects(panel->transientHeadroom.getBounds()));
            auto image = directory.getChildFile(juce::String("graphic-eq-transient-") + prefix + ".png").createOutputStream();
            check(juce::String(prefix) + " transient headroom native faceplate renders", image
                && juce::PNGImageFormat().writeImageToStream(panel->createComponentSnapshot(panel->getLocalBounds(), true, 1.5f), *image));
            for (const float mix : {0.f, 50.f, 100.f})
            {
                effect.setParameterPlain("mix", mix);
                std::vector<double> effective(impulse.size());
                for (size_t i = 0; i < impulse.size(); ++i) effective[i] = double(mix / 100) * impulse[i];
                effective[effect.firGroupDelaySamples()] += 1 - double(mix / 100);
                double norm = 0; for (auto tap : effective) norm += std::abs(tap);
                const size_t leading = 2048, frames = leading + 2 * impulse.size() + size_t(latency) + 256;
                // Reverse the effective coefficient signs: at one output sample
                // every convolution term is positive, attaining its L1 norm.
                const auto render = [&](float trimDb, bool irregular)
                {
                    effect.setParameterPlain("trim", trimDb); effect.reset();
                    std::vector<float> output(frames * 2); juce::AudioBuffer<float> block(2, 256); juce::MidiBuffer midi;
                    const std::array<size_t, 5> packets{1, 7, 63, 256, 19}; size_t packet = 0;
                    for (size_t at = 0; at < frames;)
                    {
                        const auto count = int(std::min(frames - at, irregular ? packets[packet++ % packets.size()] : size_t(256)));
                        block.setSize(2, count, false, false, true); block.clear();
                        for (int i = 0; i < count; ++i)
                            if (at + size_t(i) >= leading && at + size_t(i) < leading + effective.size())
                            {
                                const auto tap = effective[effective.size() - 1 - (at + size_t(i) - leading)];
                                const float input = tap > 0 ? 1.f : tap < 0 ? -1.f : 0.f;
                                block.setSample(0, i, input); block.setSample(1, i, -.375f * input);
                            }
                        effect.processBlock(block, midi);
                        for (int i = 0; i < count; ++i) for (int channel = 0; channel < 2; ++channel)
                            output[2 * (at + size_t(i)) + size_t(channel)] = block.getSample(channel, i);
                        at += size_t(count);
                    }
                    return output;
                };
                const auto raw = render(0, false), safe = render(appliedTrim, false), partitioned = render(appliedTrim, true);
                double peak = 0, rawPeak = 0, scalingError = 0; bool finite = true;
                const auto scalar = double(juce::Decibels::decibelsToGain(appliedTrim));
                for (size_t i = 0; i < safe.size(); ++i)
                {
                    finite &= std::isfinite(safe[i]) && std::isfinite(raw[i]);
                    peak = std::max(peak, std::abs(double(safe[i]))); rawPeak = std::max(rawPeak, std::abs(double(raw[i])));
                    scalingError = std::max(scalingError, std::abs(double(safe[i]) - double(raw[i]) * scalar));
                }
                check(juce::String(prefix) + " sign-reversed FIR actual PCM attains bound and static trim preserves dynamics MIX " + juce::String(mix),
                    finite && std::abs(rawPeak - norm) <= 2e-5 && peak <= std::pow(10., -1. / 20) + 2e-5
                    && scalingError <= 2e-5 && safe == partitioned);
                auto* row = new juce::DynamicObject(); row->setProperty("phase", prefix); row->setProperty("mix", mix);
                row->setProperty("trimDb", appliedTrim); row->setProperty("impulseL1", absoluteSum); row->setProperty("effectiveL1", norm);
                row->setProperty("untrimmedPeak", rawPeak); row->setProperty("trimmedPeak", peak); row->setProperty("scalingError", scalingError);
                row->setProperty("partitionBitExact", safe == partitioned); transientHeadroomEvidence.add(juce::var(row));
            }
            effect.setParameterPlain("trim", -24); panel->timerCallback(); panel->transientHeadroom.onClick();
            juce::MemoryBlock saved; effect.getStateInformation(saved);
            auto reopened = std::make_unique<GraphicEqProcessor>(); reopened->setStateInformation(saved.getData(), int(saved.getSize()));
            check(juce::String(prefix) + " lower existing trim remains and serializes through existing state",
                effect.outputTrimDb() == -24 && reopened->stateWasAccepted() && reopened->outputTrimDb() == -24
                && reopened->curve() == curve && reopened->phaseMode() == phase);
            const auto ordinaryRange = panel->trim.getNormalisableRange();
            panel->trim.setNormalisableRange(juce::NormalisableRange<double>(-24, 12, 8));
            panel->trim.setValue(8, juce::sendNotificationSync); panel->timerCallback(); panel->transientHeadroom.onClick();
            check(juce::String(prefix) + " coarse slider cannot falsely confirm reserved headroom",
                effect.outputTrimDb() > appliedTrim && panel->headroomNotice.contains(juce::String::fromUTF8("未能确认")));
            panel->trim.setNormalisableRange(ordinaryRange);
            panel->response = GraphicEqResponsePreview(std::array<float, 1>{100}, 48000);
            effect.setParameterPlain("trim", -3); panel->timerCallback(); panel->transientHeadroom.onClick();
            check(juce::String(prefix) + " insufficient trim range refuses without partial adjustment",
                effect.outputTrimDb() == -3 && panel->headroomNotice.contains("-24dB"));
            panel->setCurveCommitAction([](GraphicEqCurve, GraphicEqProcessor::PhaseMode) {});
            panel->transientHeadroom.onClick();
            auto refusalImage = directory.getChildFile(juce::String("graphic-eq-transient-refused-") + prefix + ".png").createOutputStream();
            check(juce::String(prefix) + " authoring transient refusal renders on existing status display", refusalImage
                && juce::PNGImageFormat().writeImageToStream(panel->createComponentSnapshot(panel->getLocalBounds(), true, 1.5f), *refusalImage));
            panel->response = GraphicEqResponsePreview(impulse, 48000, effect.firGroupDelaySamples());
            panel->gain.setValue(5, juce::sendNotificationSync); panel->transientHeadroom.onClick();
            check(juce::String(prefix) + " unapplied draft cannot calculate headroom against old FIR", panel->draftChanged()
                && !panel->transientHeadroom.isEnabled() && effect.outputTrimDb() == -3);
            panel->resetCurve.onClick();
            const bool requested = effect.requestLiveCurve(GraphicEqCurve{{{20, 0}, {20000, 0}}, 0}, error);
            panel->transientHeadroom.onClick(); panel->timerCallback();
            check(juce::String(prefix) + " callback refuses live pending curve before any timer refresh",
                requested && !panel->transientHeadroom.isEnabled() && effect.outputTrimDb() == -3);
            effect.releaseResources(); panel->transientHeadroom.onClick(); panel->timerCallback();
            check(juce::String(prefix) + " released FIR cannot use stale headroom snapshot", !panel->transientHeadroom.isEnabled()
                && effect.outputTrimDb() == -3);
            const auto previousEpoch = panel->snapshotLifetime;
            const bool reconfigured = effect.setCurve(GraphicEqCurve{{{20, 12}, {20000, 12}}, 0}, error);
            effect.prepareToPlay(48000, 256); panel->timerCallback(); panel->transientHeadroom.onClick();
            check(juce::String(prefix) + " same-geometry reprepare cannot reuse prior curve headroom",
                reconfigured && effect.isPrepared() && effect.preparedSampleRate() == 48000
                && effect.tapCount() == impulse.size() && effect.preparedLifetimeId() > previousEpoch
                && !panel->transientHeadroom.isEnabled() && effect.outputTrimDb() == -3);
        }
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    {
        auto owned = std::make_unique<GraphicEqProcessor>();
        auto& effect = *owned; std::string error;
        const std::string original = "# Synthetic curve, not a headphone measurement\nGraphicEQ: 20 -6; 200 -3; 2000 -8; 20000 -6\n";
        GraphicEqCurve curve{{{20, -6}, {200, -3}, {2000, -8}, {20000, -6}}, 0};
        const bool configured = effect.setCurve(curve, error, original, "Synthetic headphone correction");
        effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorIfNeeded());
        auto* native = dynamic_cast<GraphicEqEditor*>(editor.get());
        auto* mix = editor ? dynamic_cast<juce::Slider*>(findControl(*editor, "mix")) : nullptr;
        auto* trim = editor ? dynamic_cast<juce::Slider*>(findControl(*editor, "trim")) : nullptr;
        auto* source = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "graphicEqSource")) : nullptr;
        check("curve correction opens a real configured native faceplate", configured && effect.isPrepared() && native && mix && trim && source);
        if (native && mix && trim && source)
        {
            const auto render = [&](const char* name)
            {
                auto stream = directory.getChildFile(name).createOutputStream();
                return stream && juce::PNGImageFormat().writeImageToStream(editor->createComponentSnapshot(editor->getLocalBounds(), true, 1.5f), *stream);
            };
            check("curve correction faceplate renders target and actual preparation readouts", render("graphic-eq.png"));
            mix->setValue(37.5, juce::sendNotificationSync);
            check("curve mix publishes its target before any mouse release", effect.wetMixPercent() == 37.5f);
            check("curve mix double click uses the parameter default", mix->isDoubleClickReturnEnabled() && mix->getDoubleClickReturnValue() == 100);
            trim->setValue(-6, juce::sendNotificationSync);
            const auto time = juce::Time::getCurrentTime();
            const juce::Point<float> down(float(trim->getWidth()) / 2, 60);
            const auto event = [&](juce::Point<float> point, bool dragged, int clicks = 1)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                trim, trim, time, down, time, clicks, dragged); };
            trim->mouseDown(event(down, false));
            trim->mouseDrag(event(down.translated(0, -30), true));
            check("curve trim native drag publishes before mouseUp", effect.outputTrimDb() > -6
                && effect.outputTrimDb() == float(trim->getValue()));
            trim->mouseUp(event(down.translated(0, -30), true));
            trim->mouseDoubleClick(event(down, false, 2));
            check("curve trim actual doubleclick restores zero", trim->isDoubleClickReturnEnabled()
                && trim->getDoubleClickReturnValue() == 0 && effect.outputTrimDb() == 0);
            trim->setValue(-3, juce::sendNotificationSync);
            check("curve trim supports dB entry and retains invalid entry", trim->getValueFromText("-12 dB") == -12
                && trim->getValueFromText("nan") == -3 && trim->getValueFromText("13 dB") == -3);
            check("curve MIX and TRIM both fit the hardware faceplate", editor->getLocalBounds().contains(trim->getBounds())
                && !mix->getBounds().intersects(trim->getBounds()) && render("graphic-eq-trim.png"));
            source->onClick();
            check("source display preserves curve mix and trim while rendering original text", effect.sourceText() == original && effect.curve() == curve
                && effect.wetMixPercent() == 37.5f && effect.outputTrimDb() == -3 && render("graphic-eq-source.png"));
            source->onClick();
            check("returning to target display retains the actual parameter", effect.wetMixPercent() == 37.5f && !source->getToggleState());
            // Compare the UI's steady-target model against real finite PCM,
            // not an independent copy of its complex mixing formula.
            const GraphicEqResponsePreview preview(effect.preparedImpulse(), effect.preparedSampleRate());
            effect.reset();
            std::vector<float> rendered(effect.requiredHistorySamples() + 1);
            juce::AudioBuffer<float> block(2, 256); juce::MidiBuffer midi;
            for (std::size_t at = 0; at < rendered.size(); at += 256)
            {
                const auto count = int(std::min<std::size_t>(256, rendered.size() - at));
                block.setSize(2, count, false, false, true); block.clear();
                if (at == 0) { block.setSample(0, 0, 1); block.setSample(1, 0, 1); }
                effect.processBlock(block, midi);
                std::copy_n(block.getReadPointer(0), count, rendered.begin() + at);
            }
            double largestMagnitudeError = 0;
            for (const auto index : {0u, 64u, 128u, 192u, 256u})
            {
                const auto angle = -2 * juce::MathConstants<double>::pi * GraphicEqResponsePreview::frequency(index) / 48000;
                const std::complex<double> step{std::cos(angle), std::sin(angle)};
                std::complex<double> rotation{1, 0}, measured{};
                for (const auto sample : rendered) { measured += double(sample) * rotation; rotation *= step; }
                const auto expected = std::pow(10., preview.db(index, 37.5, -3) / 20);
                largestMagnitudeError = std::max(largestMagnitudeError, std::abs(std::abs(measured) - expected));
            }
            check("curve mixed preview matches full rendered impulse at five log frequencies", largestMagnitudeError <= 1e-5);
            const auto mixedImage = editor->createComponentSnapshot(editor->getLocalBounds());
            mix->setValue(0, juce::sendNotificationSync);
            const auto dryImage = editor->createComponentSnapshot(editor->getLocalBounds());
            bool graphChanged = false;
            for (int y = 178; y < 375 && !graphChanged; ++y)
                for (int x = 77; x < 570; ++x)
                    if (mixedImage.getPixelAt(x, y) != dryImage.getPixelAt(x, y)) { graphChanged = true; break; }
            check("curve plot itself follows MIX rather than only changing knob text", graphChanged && render("graphic-eq-dry-trim.png"));
            mix->setValue(37.5, juce::sendNotificationSync);
            check("curve mixed plot retains source and realtime parameter targets", effect.sourceText() == original
                && effect.curve() == curve && effect.outputTrimDb() == -3 && render("graphic-eq-mixed-preview.png"));
        }
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    {
        auto owned = std::make_unique<GraphicEqProcessor>(GraphicEqProcessor::PhaseMode::linearPhase);
        auto& effect = *owned; std::string error;
        const GraphicEqCurve curve{{{20, -3}, {200, 0}, {2000, -6}, {20000, -3}}, -3};
        const bool configured = effect.setCurve(curve, error, {}, "Linear phase curve");
        {
            GraphicEqEditor preview(effect);
            preview.setCurveCommitAction([](GraphicEqCurve, GraphicEqProcessor::PhaseMode) {});
            preview.setPreviewSampleRate(88200);
            const auto taps = GraphicEqDesign::tapCount(88200, GraphicEqDesign::PhaseMode::linearPhase);
            const auto delay = juce::String(1000.0 * (MatrixConvolver::latencySamples + (taps - 2) / 2) / 88200, 0);
            check("stopped Curve EQ phase tooltip reflects the requested internal rate and delay",
                !effect.isPrepared() && preview.phase.getTooltip().contains("88.2 kHz")
                && preview.phase.getTooltip().contains(delay + " ms"));
        }
        effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorIfNeeded());
        auto* native = dynamic_cast<GraphicEqEditor*>(editor.get());
        auto* mix = editor ? dynamic_cast<juce::Slider*>(findControl(*editor, "mix")) : nullptr;
        auto stream = directory.getChildFile("graphic-eq-linear-phase.png").createOutputStream();
        check("linear phase curve native faceplate renders prepared delay and phase", configured && effect.isPrepared()
            && effect.getLatencySamples() > 256 && native && mix && stream
            && juce::PNGImageFormat().writeImageToStream(editor->createComponentSnapshot(editor->getLocalBounds(), true, 1.5f), *stream));
        if (mix) mix->setValue(50, juce::sendNotificationSync);
        check("linear phase native MIX changes continuously without redesigning kernel", mix && effect.wetMixPercent() == 50
            && effect.phaseMode() == GraphicEqProcessor::PhaseMode::linearPhase && effect.isPrepared());
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    {
        auto owned = std::make_unique<GraphicEqProcessor>(); auto& effect = *owned; std::string error;
        const GraphicEqCurve original{{{20, 0}, {1000, -3}, {20000, 0}}, -3};
        const bool configured = effect.setCurve(original, error);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native = dynamic_cast<GraphicEqEditor*>(editor.get());
        check("curve authoring is opt-in and worker editor keeps original layout", configured && native
            && native->getHeight() == 508 && !native->authoring() && !native->frequency.isVisible());
        if (native)
        {
            int submissions = 0; GraphicEqCurve submitted; auto mode = GraphicEqProcessor::PhaseMode::minimumPhase;
            native->setCurveCommitAction([&](GraphicEqCurve curve, GraphicEqProcessor::PhaseMode phase)
            { ++submissions; submitted = std::move(curve); mode = phase; });
            const auto displayed = [](juce::Slider& slider)
            {
                juce::String text;
                for (auto* child : slider.getChildren()) if (auto* label = dynamic_cast<juce::Label*>(child)) text += label->getText();
                return text;
            };
            check("fresh draft dials show units without stale default decimal labels", displayed(native->frequency) == "20.00 Hz"
                && displayed(native->gain) == "0.00 dB" && displayed(native->preamp) == "-3.00 dB");
            const auto point = native->pointPosition(original.points[1]);
            const auto time = juce::Time::getCurrentTime();
            const auto event = [&](juce::Point<float> p, bool dragged, int clicks = 1)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), p,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                native, native, time, point, time, clicks, dragged); };
            native->mouseDown(event(point, false)); native->mouseDrag(event(point.translated(35, -10), true));
            check("curve point drag changes draft before release while processor stays exact", native->graphDragging
                && native->draftCurve() != original && effect.curve() == original && submissions == 0);
            native->mouseUp(event(point.translated(35, -10), true));
            native->gain.setValue(-5, juce::sendNotificationSync); native->preamp.setValue(-6, juce::sendNotificationSync);
            check("draft knobs update continuously and preserve strict numeric entry", native->draftCurve().points[1].gainDb == -5
                && native->draftCurve().preampDb == -6 && native->frequency.getValueFromText("1.2 kHz") == 1200
                && native->gain.getValueFromText("nan") == -5 && native->gain.getValueFromText("25 dB") == -5
                && native->frequency.isDoubleClickReturnEnabled() && native->frequency.getDoubleClickReturnValue() == 1000
                && native->gain.getDoubleClickReturnValue() == 0 && native->preamp.getDoubleClickReturnValue() == 0);
            const auto count = native->draftCurve().points.size();
            native->addPoint.onClick(); native->deletePoint.onClick();
            check("draft add delete operates without touching applied curve", native->draftCurve().points.size() == count
                && effect.curve() == original && submissions == 0);
            native->phase.setSelectedId(int(GraphicEqDesign::PhaseMode::linearPhase) + 1, juce::sendNotificationSync);
            native->applyCurve.onClick();
            check("explicit APPLY submits copied curve and phase and locks controls", submissions == 1
                && submitted == native->draftCurve() && mode == GraphicEqProcessor::PhaseMode::linearPhase
                && native->commitPending && !native->frequency.isEnabled() && !native->mix.isEnabled()
                && !native->trim.isEnabled() && effect.curve() == original
                && effect.phaseMode() == GraphicEqProcessor::PhaseMode::minimumPhase);
            native->finishCurveCommit("Synthetic fidelity refusal");
            check("failed curve commit preserves editable draft and staged phase", !native->commitPending
                && native->frequency.isEnabled() && native->draftCurve() == submitted && native->draftPhase() == mode
                && native->commitError.contains("refusal") && native->applyCurve.isEnabled());
            auto stream = directory.getChildFile("graphic-eq-authoring-failed.png").createOutputStream();
            check("curve draft knobs and explicit error render on native faceplate", stream
                && juce::PNGImageFormat().writeImageToStream(native->createComponentSnapshot(native->getLocalBounds(), true, 1.5f), *stream));
            native->resetCurve.onClick();
            check("discard restores last applied draft without processing mutations", native->draftCurve() == original
                && native->draftPhase() == effect.phaseMode() && !native->applyCurve.isEnabled() && effect.curve() == original);
        }
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    for (const auto phase : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase})
    {
        const auto prefix = phase == GraphicEqProcessor::PhaseMode::linearPhase ? "linear-export-" : "minimum-export-";
        auto owned = std::make_unique<GraphicEqProcessor>(phase); auto& effect = *owned; std::string error;
        const GraphicEqCurve original{{{20, -.123456789012345}, {1000.1234567890123, -3.123456789012345}, {20000, -1}}, -3.123456789012345};
        effect.setCurve(original, error); effect.setParameterPlain("mix", 50); effect.setParameterPlain("trim", -6);
        juce::MemoryBlock before, after; effect.getStateInformation(before);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get());
        check("native curve export stays available through visible tools before authoring opt in", panel
            && panel->curveTools.isVisible() && panel->curveTools.isEnabled()
            && !panel->exportCurve.isVisible() && panel->exportCurve.isEnabled());
        if (panel)
        {
            const auto savedText = panel->curveTargetText(); GraphicEqCurve parsed;
            check("exported target round trips exact fractional doubles and excludes independent MIX TRIM", GraphicEqText::parse(savedText.toStdString(), parsed, error)
                && parsed == original && savedText.contains("MIX and TRIM excluded") && savedText.contains("State: applied curve")
                && savedText.contains(phase == GraphicEqProcessor::PhaseMode::linearPhase ? "AURA phase: linear" : "AURA phase: minimum"));
            panel->setCurveCommitAction([](GraphicEqCurve, GraphicEqProcessor::PhaseMode) {});
            panel->selectedPoint = 1; panel->updateDraftControls(); panel->gain.setValue(-5, juce::sendNotificationSync);
            const auto wanted = panel->draftCurve(); const auto frozenText = panel->curveTargetText();
            auto complete = panel->curveExportSelection(); const auto historyBefore = panel->undoStates.size();
            panel->preamp.setValue(-8, juce::sendNotificationSync);
            const auto changed = panel->draftCurve(); const auto destination = directory.getChildFile(juce::String(prefix) + "snapshot.txt");
            if (complete) complete(destination);
            const auto fileText = destination.loadFileAsString();
            check("actual export callback writes click-time target despite later tuning without applying it", complete && fileText == frozenText
                && fileText.contains("State: unapplied draft") && GraphicEqText::parse(fileText.toStdString(), parsed, error) && parsed == wanted
                && panel->draftCurve() == changed && panel->undoStates.size() == historyBefore + 1 && effect.curve() == original);
            juce::String importError; const auto imported = makeEqTextSession(fileText.toStdString(), "exported target", importError, phase);
            PluginLibrary library; auto importedOwner = std::make_unique<ProcessGraph>(); auto& importedGraph = *importedOwner;
            const bool loaded = importError.isEmpty() && importedGraph.loadSession(imported, library).isEmpty();
            auto* importedCurve = loaded && !importedGraph.lanes.empty() && !importedGraph.lanes[0]->slots.empty()
                ? dynamic_cast<GraphicEqProcessor*>(importedGraph.lanes[0]->slots[0]->processor.get()) : nullptr;
            check("actual AURA GraphicEQ import restores exported target with explicitly selected phase", importedCurve
                && importedCurve->curve() == wanted && importedCurve->phaseMode() == phase);
            const auto duplicate = directory.getChildFile(juce::String(prefix) + "duplicate.txt"); if (complete) complete(duplicate);
            check("export completion is consumed once and cannot create a duplicate file", !duplicate.exists());
            const auto existing = directory.getChildFile(juce::String(prefix) + "existing.txt"); existing.replaceWithText("KEEP EXISTING FILE");
            complete = panel->curveExportSelection(); if (complete) complete(existing);
            check("curve export refuses an existing destination without overwriting its bytes", existing.loadFileAsString() == "KEEP EXISTING FILE"
                && panel->exportNotice.contains(juce::String::fromUTF8("目标已存在")));
            const auto directoryTarget = directory.getChildFile(juce::String(prefix) + "directory.txt"); directoryTarget.createDirectory();
            complete = panel->curveExportSelection(); if (complete) complete(directoryTarget);
            check("curve export refuses a directory and preserves it", directoryTarget.isDirectory() && panel->exportNotice.isNotEmpty());
            const auto wrong = directory.getChildFile(juce::String(prefix) + "wrong.aura");
            complete = panel->curveExportSelection(); if (complete) complete(wrong);
            check("curve export refuses a non text target without creating it", !wrong.exists());
            const auto canceled = directory.getChildFile(juce::String(prefix) + "canceled.txt");
            complete = panel->curveExportSelection(); if (complete) { complete({}); complete(canceled); }
            check("curve export cancellation consumes intent and preserves draft history", !canceled.exists()
                && !panel->exportPending && panel->draftCurve() == changed && panel->undoStates.size() == historyBefore + 1);
            panel->gain.onDragStart(); const bool held = !panel->curveExportSelection(); panel->gain.onDragEnd();
            panel->applyCurve.onClick(); const bool pending = !panel->curveExportSelection(); panel->finishCurveCommit("Synthetic refusal");
            check("held gesture and pending stopped Apply cannot capture an ambiguous export", held && pending);
            const auto validDraft = panel->draft; panel->draft.points[1].frequencyHz = panel->draft.points[0].frequencyHz;
            check("invalid draft cannot produce a text export intent", !panel->curveExportSelection() && !panel->exportPending);
            panel->draft = validDraft; panel->updateDraftControls();
            panel->chooseCurveExport(false);
            auto* picker = panel->curveExportChooser.get(); bool rendered = false;
            if (picker)
            {
                auto stream = directory.getChildFile(juce::String(prefix) + "browser.png").createOutputStream();
                rendered = stream && juce::PNGImageFormat().writeImageToStream(picker->getContentComponent()->createComponentSnapshot(
                    picker->getContentComponent()->getLocalBounds(), true, 1.25f), *stream);
            }
            check("curve target browser is non modal while tuning and history controls remain available", picker && rendered && !picker->isVisible()
                && !picker->isCurrentlyModal() && panel->gain.isEnabled() && panel->undoCurve.isEnabled() && !panel->exportCurve.isEnabled());
            if (picker) picker->closeButtonPressed();
            check("closing actual export browser cancels without changing the curve", !panel->exportPending && panel->draftCurve() == changed);
            effect.getStateInformation(after);
            check("all target export operations preserve exact processor state", before == after);
            const auto abandoned = directory.getChildFile(juce::String(prefix) + "closed-owner.txt");
            complete = panel->curveExportSelection(); effect.editorBeingDeleted(editor.get()); editor.reset();
            if (complete) complete(abandoned);
            check("a completion after editor destruction cannot write a file", !abandoned.exists());
        }
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    {
        auto effect = std::make_unique<GraphicEqProcessor>(); std::string error; GraphicEqCurve maximum;
        for (size_t i = 0; i < GraphicEqDesign::maxPoints; ++i)
            maximum.points.push_back({20 * std::pow(1000., double(i) / double(GraphicEqDesign::maxPoints - 1)), -double(i % 13) / 7});
        maximum.points.back().frequencyHz = 20000; maximum.preampDb = -3.123456789012345;
        effect->setCurve(maximum, error); std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get()); GraphicEqCurve parsed;
        const auto text = panel ? panel->curveTargetText() : juce::String();
        check("maximum1024 point curve plus export metadata remains bounded and exact", panel && !text.isEmpty()
            && text.getNumBytesAsUTF8() <= GraphicEqText::maxTextBytes && GraphicEqText::parse(text.toStdString(), parsed, error) && parsed == maximum);
        if (editor) effect->editorBeingDeleted(editor.get());
    }
    for (const auto phase : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase})
    {
        auto owned = std::make_unique<GraphicEqProcessor>(phase); auto& effect = *owned; std::string error;
        const GraphicEqCurve original{{{20, 0}, {1000, -3}, {20000, 0}}, -3};
        effect.setCurve(original, error);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get());
        check("curve history actual native editor is available at both phases", panel != nullptr);
        if (panel)
        {
            int submissions = 0;
            panel->setCurveCommitAction([&](GraphicEqCurve, GraphicEqProcessor::PhaseMode) { ++submissions; });
            panel->selectedPoint = 1; panel->updateDraftControls();
            panel->gain.onDragStart(); panel->gain.setValue(-4, juce::sendNotificationSync);
            panel->gain.setValue(-5, juce::sendNotificationSync);
            const auto moved = panel->draftCurve(); panel->undoCurve.onClick();
            check("held gesture updates draft but history is unavailable until release", moved.points[1].gainDb == -5
                && panel->draftCurve() == moved && panel->undoStates.empty() && !panel->undoCurve.isEnabled());
            panel->gain.onDragEnd();
            check("one continuous knob gesture creates exactly one curve undo step", panel->undoStates.size() == 1 && panel->undoCurve.isEnabled());
            panel->undoCurve.onClick();
            check("curve undo restores exact original points preamp phase and selection", panel->draftCurve() == original
                && panel->draftPhase() == phase && panel->selectedPoint == 1 && panel->redoCurve.isEnabled());
            const auto redoCount = panel->redoStates.size();
            panel->gain.setValue(-3, juce::sendNotificationSync); panel->gain.onDragStart(); panel->gain.onDragEnd();
            panel->insertPoint(1000, -3);
            check("no-op value gesture and selecting an existing point preserve redo", panel->undoStates.empty() && panel->redoStates.size() == redoCount);
            panel->redoCurve.onClick();
            check("curve redo restores the exact edited target", panel->draftCurve() == moved && panel->redoStates.empty());
            panel->preamp.setValue(-6, juce::sendNotificationSync); const auto preamped = panel->draftCurve();
            panel->phase.setSelectedId(int(GraphicEqDesign::PhaseMode::shortLinearPhase) + 1, juce::sendNotificationSync);
            const auto changedPhase = panel->draftPhase();
            panel->insertPoint(5000, -2); const auto inserted = panel->draftCurve();
            panel->deletePoint.onClick();
            panel->undoCurve.onClick();
            check("delete undo restores the inserted frequency point and its selection", panel->draftCurve() == inserted
                && panel->selectedPoint >= 0 && panel->draftCurve().points[size_t(panel->selectedPoint)].frequencyHz == 5000);
            panel->undoCurve.onClick(); panel->undoCurve.onClick();
            check("multiple history steps reverse insertion and staged phase independently", panel->draftCurve() == preamped
                && panel->draftPhase() == phase && changedPhase != phase);
            panel->mix.setValue(50, juce::sendNotificationSync); panel->trim.setValue(-6, juce::sendNotificationSync);
            panel->undoCurve.onClick();
            check("curve history preserves independent live MIX TRIM and applied processor curve", panel->draftCurve() == moved
                && effect.wetMixPercent() == 50 && effect.outputTrimDb() == -6 && effect.curve() == original && submissions == 0);
            panel->preamp.setValue(-9, juce::sendNotificationSync);
            check("a new curve edit clears the old redo branch", panel->redoStates.empty() && !panel->redoCurve.isEnabled());
            const auto beforeReset = panel->draftCurve(); panel->resetCurve.onClick(); panel->undoCurve.onClick();
            check("reset itself is reversible without modifying the applied processor", panel->draftCurve() == beforeReset && effect.curve() == original);
            panel->applyCurve.onClick(); const auto beforePending = panel->draftCurve(); panel->undoCurve.onClick();
            check("pending stopped APPLY locks both history buttons and refuses direct undo", submissions == 1 && panel->commitPending
                && !panel->undoCurve.isEnabled() && !panel->redoCurve.isEnabled() && panel->draftCurve() == beforePending);
            panel->finishCurveCommit("Synthetic admission refusal"); panel->undoCurve.onClick();
            check("failed APPLY preserves a usable local history", !panel->commitPending && panel->draftCurve() == moved);
            panel->clearHistory(); panel->updateDraftControls();
            const bool consumed = panel->keyPressed(juce::KeyPress('Z', juce::ModifierKeys::commandModifier, 'z'));
            check("empty curve keyboard undo is consumed instead of undoing rack structure", consumed && panel->draftCurve() == moved);
            panel->preamp.setValue(-10, juce::sendNotificationSync);
            panel->keyPressed(juce::KeyPress('Z', juce::ModifierKeys::commandModifier, 'z'));
            const bool undoKey = panel->draftCurve() == moved;
            panel->keyPressed(juce::KeyPress('Z', juce::ModifierKeys::commandModifier | juce::ModifierKeys::shiftModifier, 'z'));
            check("curve keyboard undo and redo operate the same history as buttons", undoKey && panel->draftCurve().preampDb == -10);
            for (int i = 0; i < 80; ++i) panel->gain.setValue(i % 2 ? -7 : -8, juce::sendNotificationSync);
            check("curve history is bounded to 64 complete steps", panel->undoStates.size() == 64 && panel->redoStates.empty());
            auto stream = directory.getChildFile(phase == GraphicEqProcessor::PhaseMode::linearPhase
                ? "graphic-eq-linear-history.png" : "graphic-eq-history.png").createOutputStream();
            check("native history buttons fit the existing faceplate and render with the curve", stream
                && panel->undoCurve.getBounds().getX() > 666 && !panel->undoCurve.getBounds().intersects(panel->redoCurve.getBounds())
                && juce::PNGImageFormat().writeImageToStream(panel->createComponentSnapshot(panel->getLocalBounds(), true, 1.5f), *stream));
        }
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    {
        auto effect=std::make_unique<GraphicEqProcessor>();std::string error;
        const GraphicEqCurve flat{{{1000,0}},0};effect->setCurve(flat,error);effect->prepareToPlay(48000,256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        auto* native=dynamic_cast<GraphicEqEditor*>(editor.get());
        check("live curve native panel exists on the actual prepared processor",native && effect->isPrepared());
        if(native)
        {
            native->setLiveCurveEditing(true);native->gain.onDragStart();native->gain.setValue(-6,juce::sendNotificationSync);
            check("live knob submits before release without exposing a phase or Apply operation",native->axesFrozen
                && native->liveEditing && effect->liveCurveEditPending() && !native->phase.isEnabled()
                && !native->applyCurve.isVisible() && effect->curve()==flat
                && native->gain.isDoubleClickReturnEnabled() && native->gain.getDoubleClickReturnValue()==0);
            juce::AudioBuffer<float> block(2,256);juce::MidiBuffer midi;
            const auto deadline=juce::Time::getMillisecondCounterHiRes()+10000;
            while(effect->liveCurveEditPending() && juce::Time::getMillisecondCounterHiRes()<deadline)
            {
                block.clear();effect->processBlock(block,midi);native->timerCallback();juce::Thread::sleep(1);
            }
            check("live gain reaches the audible FIR while the knob gesture is still held",!effect->liveCurveEditPending()
                && native->axesFrozen && effect->curve().points[0].gainDb==-6 && native->savedCurve==effect->curve()
                && native->commitError.isEmpty() && effect->audibleCurveGeneration()==1);
            native->gain.onDragEnd();
            const GraphicEqCurve impossible{{{20,0},{999,0},{1000,-60},{1001,0},{20000,0}},0};
            effect->requestLiveCurve(impossible,error);native->gain.setValue(-3,juce::sendNotificationSync);
            const auto wanted=native->draft;
            bool sawRefusal=false;
            const auto queuedDeadline=juce::Time::getMillisecondCounterHiRes()+10000;
            while(effect->liveCurveEditPending() && juce::Time::getMillisecondCounterHiRes()<queuedDeadline)
            {
                block.clear();effect->processBlock(block,midi);native->timerCallback();
                sawRefusal |= native->commitError.isNotEmpty();juce::Thread::sleep(1);
            }
            check("successful queued live edit clears an earlier design refusal on the faceplate",sawRefusal
                && !effect->liveCurveEditPending() && effect->curve()==wanted && native->commitError.isEmpty());
            juce::MemoryBlock fixedState;effect->getStateInformation(fixedState);
            for(const auto phase:{GraphicEqProcessor::PhaseMode::minimumPhase,GraphicEqProcessor::PhaseMode::linearPhase})
                for(const double rate:{48000.,96000.,192000.,384000.})
                {
                    auto saved=fixedState;
                    if(saved.getSize()>40)
                    {
                        auto* bytes=static_cast<std::uint8_t*>(saved.getData());bytes[32]=std::uint8_t(phase);bytes[36]=8;
                    }
                    auto rateCopy=std::make_unique<GraphicEqProcessor>();rateCopy->setStateInformation(saved.getData(),int(saved.getSize()));
                    rateCopy->prepareToPlay(rate,256);
                    check("saved live length budget remains admissible across stopped rate changes at both phases",rateCopy->isPrepared()
                        && rateCopy->curve()==wanted && rateCopy->phaseMode()==phase
                        && rateCopy->tapCount()==GraphicEqDesign::maxTaps-(phase==GraphicEqProcessor::PhaseMode::linearPhase?1:0)
                        && rateCopy->maximumErrorDb()<=GraphicEqDesign::maximumErrorDb);
                }
            auto stream=directory.getChildFile("graphic-eq-live-audition.png").createOutputStream();
            const auto visibleGeneration = effect->requestedCurveGeneration();
            const auto liveCurve = native->draftCurve();
            native->detailView.onClick();
            auto detailImage=directory.getChildFile("graphic-eq-live-details.png").createOutputStream();
            check("live curve technical controls keep latency locked and use the same audio generation", native->isDetailView()
                && native->phase.isVisible() && !native->phase.isEnabled() && native->mix.isVisible() && native->trim.isVisible()
                && !native->applyCurve.isVisible() && detailImage
                && juce::PNGImageFormat().writeImageToStream(native->createComponentSnapshot(native->getLocalBounds(),true,1.5f),*detailImage));
            native->detailView.onClick();
            check("live curve returns to everyday controls without resubmitting audio", !native->isDetailView()
                && native->draftCurve()==liveCurve && effect->requestedCurveGeneration()==visibleGeneration
                && !native->mix.isVisible() && !native->trim.isVisible() && !native->phase.isVisible());
            check("live curve native faceplate renders the acknowledged curve and fixed latency",stream
                && juce::PNGImageFormat().writeImageToStream(native->createComponentSnapshot(native->getLocalBounds(),true,1.5f),*stream));
        }
        if(editor)effect->editorBeingDeleted(editor.get());
    }
    {
        const char* names[]{"MIN gain escape", "MIN gain enter", "MIN frequency escape", "MIN frequency enter",
            "MIN preamp escape", "MIN preamp enter", "MIN invalid gain enter", "MIN unchanged gain enter",
            "LINEAR gain escape", "LINEAR gain enter", "OWNED gain enter"};
        for(int scenario=0;scenario<11;++scenario)
        {
            const bool linear=scenario==8||scenario==9, owned=scenario==10;
            const int field=scenario==2||scenario==3?0:scenario==4||scenario==5?2:1;
            const bool escape=scenario==0||scenario==2||scenario==4||scenario==8;
            const bool submit=!escape&&scenario!=6&&scenario!=7;
            auto effect=std::make_unique<GraphicEqProcessor>(linear?GraphicEqProcessor::PhaseMode::linearPhase:GraphicEqProcessor::PhaseMode::minimumPhase);
            const GraphicEqCurve original{{{20,0},{1000,0},{20000,0}},0},external{{{20,-3},{20000,-3}},-2};
            std::string error;const bool configured=effect->setCurve(original,error);effect->prepareToPlay(48000,256);
            const auto latency=effect->getLatencySamples();bool queued=false;
            if(!owned)queued=effect->requestLiveCurve(external,error);
            std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());auto* panel=dynamic_cast<GraphicEqEditor*>(editor.get());
            if(panel){panel->setLiveCurveEditing(true);panel->selectedPoint=1;panel->updateDraftControls();panel->addToDesktop(0);panel->setVisible(true);}
            if(owned&&panel){panel->preamp.setValue(-2,juce::sendNotificationSync);queued=effect->liveCurveEditPending();}
            const auto visible=panel?panel->draftCurve():GraphicEqCurve{};const auto incoming=owned?visible:external;
            auto wanted=visible;
            if(submit&&wanted.points.size()>1){if(field==0)wanted.points[1].frequencyHz=1600;else if(field==1)wanted.points[1].gainDb=-7.5;else wanted.preampDb=-9;}
            juce::Slider* dial=panel?(field==0?&panel->frequency:field==1?&panel->gain:&panel->preamp):nullptr;
            juce::Label* label=nullptr;if(dial)for(auto* child:dial->getChildren())if(auto* value=dynamic_cast<juce::Label*>(child)){label=value;break;}
            if(label)label->showEditor();juce::Component::SafePointer<juce::TextEditor> text(label?label->getCurrentTextEditor():nullptr);
            const auto typed=scenario==6?juce::String("-"):scenario==7&&dial?dial->getTextFromValue(dial->getValue()):field==0?juce::String("1.6k"):field==1?juce::String("-7.5"):juce::String("-9");
            if(text){text->setText(typed,false);text->grabKeyboardFocus();}
            auto* peer=panel?panel->getPeer():nullptr;const bool focused=text&&text->hasKeyboardFocus(false);
            const auto generation=effect->requestedCurveGeneration();juce::AudioBuffer<float> block(2,256);juce::MidiBuffer midi;
            const auto advance=[&](const std::function<bool()>& done)
            {
                const auto deadline=juce::Time::getMillisecondCounterHiRes()+10000;
                while(!done()&&juce::Time::getMillisecondCounterHiRes()<deadline)
                {block.clear();effect->processBlock(block,midi);if(panel)panel->timerCallback();juce::Thread::sleep(1);}
                return done();
            };
            const bool adopted=advance([&]{return !effect->liveCurveEditPending();});
            const bool retained=text&&label&&label->getCurrentTextEditor()==text.getComponent()&&text->getText()==typed&&text->hasKeyboardFocus(false);
            check(juce::String(names[scenario])+" keeps in-progress numeric text during adoption",configured&&queued&&focused&&adopted&&retained&&panel
                &&panel->draftCurve()==visible&&panel->selectedPoint==1&&panel->savedCurve==incoming&&effect->curve()==incoming
                &&panel->displayedAudible==effect->audibleCurveGeneration()&&effect->requestedCurveGeneration()==generation&&effect->getLatencySamples()==latency);
            auto* observed=new juce::DynamicObject;observed->setProperty("initialTextFocused",focused);observed->setProperty("audibleAdopted",adopted);
            observed->setProperty("textRetained",retained);observed->setProperty("selectedPoint",panel?panel->selectedPoint:-1);
            observed->setProperty("draftPoints",panel?int(panel->draftCurve().points.size()):0);observed->setProperty("typed",typed);
            cases.getLast().getDynamicObject()->setProperty("pendingNumberObservation",juce::var(observed));
            const bool delivered=text&&peer&&peer->handleKeyPress(juce::KeyPress(escape?juce::KeyPress::escapeKey:juce::KeyPress::returnKey));
            // TextEditor posts Return/Escape listener notifications. Process
            // that real queue before inspecting the Label commit/cancel.
            auto keyDrained=std::make_shared<bool>(false);juce::MessageManager::callAsync([keyDrained]{*keyDrained=true;});
            MSG message{};const auto keyDeadline=GetTickCount64()+2000;
            while(!*keyDrained&&GetTickCount64()<keyDeadline)
                if(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
                {if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);}}
                else Sleep(1);
            if(panel)panel->timerCallback();
            const bool local=panel&&panel->draftCurve()==wanted&&effect->requestedCurveGeneration()>generation;
            const bool completed=submit?local&&advance([&]{return !effect->liveCurveEditPending();}):!effect->liveCurveEditPending();
            check(juce::String(names[scenario])+" applies original numeric target after deferred adoption",delivered&&*keyDrained&&completed&&panel
                &&(submit?effect->curve()==wanted&&panel->draftCurve()==wanted:effect->curve()==incoming&&panel->draftCurve()==incoming&&effect->requestedCurveGeneration()==generation)
                &&!label->isBeingEdited()&&effect->getLatencySamples()==latency);
            auto* outcome=new juce::DynamicObject;outcome->setProperty("keyDelivered",delivered);outcome->setProperty("keyQueueDrained",*keyDrained);
            outcome->setProperty("newLocalTarget",local);outcome->setProperty("completed",completed);outcome->setProperty("liveError",juce::String(effect->liveCurveError()));
            outcome->setProperty("generationBefore",juce::String(generation));outcome->setProperty("generationAfter",juce::String(effect->requestedCurveGeneration()));
            cases.getLast().getDynamicObject()->setProperty("pendingNumberOutcome",juce::var(outcome));
            if(label&&label->isBeingEdited())label->hideEditor(true);
            if(panel){panel->setVisible(false);panel->removeFromDesktop();}
            if(editor)effect->editorBeingDeleted(editor.get());
        }
    }
    for (const bool live : {false, true})
    {
        auto processor=std::make_unique<GraphicEqProcessor>(GraphicEqProcessor::PhaseMode::minimumPhase);auto& effect=*processor;
        const GraphicEqCurve original{{{20,0},{1000,0},{20000,0}},-4};
        std::string error; const bool configured=effect.setCurve(original,error); effect.prepareToPlay(48000,256);
        const auto latency=effect.getLatencySamples(); int commits=0;
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
        auto* panel=dynamic_cast<GraphicEqEditor*>(editor.get());
        if(panel)
        {
            if(live)panel->setLiveCurveEditing(true);
            else panel->setCurveCommitAction([&](auto,auto){++commits;});
            panel->selectedPoint=1;panel->updateDraftControls();panel->addToDesktop(0);panel->setVisible(true);
        }
        auto* peer=panel?panel->getPeer():nullptr;
        // Start on an existing genuinely focusable child. Never force focus
        // onto the draft target whose reachability this workflow checks.
        bool lastStartFocused=false;
        const auto reach=[&](juce::Component* target,bool backwards)
        {
            lastStartFocused=false;
            if(!panel||!peer||!target)return false;
            auto& origin = panel->isDetailView() ? static_cast<juce::Component&>(panel->mix)
                                                 : static_cast<juce::Component&>(panel->detailView);
            origin.grabKeyboardFocus();lastStartFocused=origin.hasKeyboardFocus(false);if(!lastStartFocused)return false;
            for(int step=0;step<32;++step)
            {
                if(target->hasKeyboardFocus(false))return true;
                if(!peer->handleKeyPress(juce::KeyPress(juce::KeyPress::tabKey,
                    juce::ModifierKeys(backwards?juce::ModifierKeys::shiftModifier:0),0)))return false;
            }
            return target->hasKeyboardFocus(false);
        };
        const auto prefix=juce::String(live?"LIVE":"STOPPED");
        const char* fields[]{"frequency","gain","preamp"};
        for(int field=0;field<3;++field)
        {
            juce::Slider* dial=panel?(field==0?&panel->frequency:field==1?&panel->gain:&panel->preamp):nullptr;
            const auto before=panel?panel->draftCurve():GraphicEqCurve{};const auto generation=effect.requestedCurveGeneration();
            const bool forwards=reach(dial,false),forwardStarted=lastStartFocused;
            const bool backwards=reach(dial,true),backwardStarted=lastStartFocused;
            const bool delivered=backwards&&peer->handleKeyPress(juce::KeyPress(juce::KeyPress::upKey));
            auto expected=before;
            if(dial&&expected.points.size()>1)
            {if(field==0)expected.points[1].frequencyHz=dial->getValue();else if(field==1)expected.points[1].gainDb=dial->getValue();else expected.preampDb=dial->getValue();}
            check(prefix+" curve "+fields[field]+" receives Tab, Shift+Tab and arrow edits",configured&&forwards&&backwards&&delivered&&panel
                &&panel->draftCurve()==expected&&expected!=before&&panel->selectedPoint==1&&effect.curve()==original&&commits==0
                &&(live?effect.requestedCurveGeneration()>generation:effect.requestedCurveGeneration()==generation)&&effect.getLatencySamples()==latency);
            auto* observation=new juce::DynamicObject;observation->setProperty("forwardStarted",forwardStarted);observation->setProperty("backwardStarted",backwardStarted);
            observation->setProperty("forwardReached",forwards);observation->setProperty("backwardReached",backwards);
            observation->setProperty("arrowDelivered",delivered);observation->setProperty("wantsFocus",dial&&dial->getWantsKeyboardFocus());
            observation->setProperty("focusedTarget",dial&&dial->hasKeyboardFocus(false));
            cases.getLast().getDynamicObject()->setProperty("curveNavigation",juce::var(observation));
        }
        const auto draft=panel?panel->draftCurve():GraphicEqCurve{};
        if(panel)panel->detailView.onClick();
        check(prefix+" all three point dials also remain keyboard accessible with details open",panel&&panel->isDetailView()
            &&reach(&panel->frequency,false)&&reach(&panel->frequency,true)&&reach(&panel->gain,false)&&reach(&panel->gain,true)
            &&reach(&panel->preamp,false)&&reach(&panel->preamp,true));
        check(prefix+" curve navigation retains existing MIX and TRIM traversal",panel&&reach(&panel->mix,true)&&reach(&panel->trim,false)
            &&reach(&panel->trim,true)&&panel->draftCurve()==draft&&panel->mix.getValue()==100&&panel->trim.getValue()==0&&commits==0);
        if(panel){panel->setVisible(false);panel->removeFromDesktop();}if(editor)effect.editorBeingDeleted(editor.get());
    }
    {
        auto processor=std::make_unique<GraphicEqProcessor>(GraphicEqProcessor::PhaseMode::minimumPhase);auto& effect=*processor;effect.prepareToPlay(48000,256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());auto* panel=dynamic_cast<GraphicEqEditor*>(editor.get());
        if(panel){panel->addToDesktop(0);panel->setVisible(true);panel->mix.grabKeyboardFocus();}
        bool started=panel&&panel->mix.hasKeyboardFocus(false),skipped=started,visitedTrim=false;auto* peer=panel?panel->getPeer():nullptr;
        for(int step=0;step<24&&skipped;++step)
        {
            skipped=peer&&peer->handleKeyPress(juce::KeyPress(juce::KeyPress::tabKey));
            skipped=skipped&&!panel->frequency.hasKeyboardFocus(false)&&!panel->gain.hasKeyboardFocus(false)&&!panel->preamp.hasKeyboardFocus(false);
            visitedTrim=visitedTrim||panel->trim.hasKeyboardFocus(false);
        }
        check("READONLY curve navigation skips hidden draft controls",started&&skipped&&visitedTrim&&panel
            &&!panel->frequency.isVisible()&&!panel->gain.isVisible()&&!panel->preamp.isVisible()&&!panel->hasUnappliedDraft());
        if(panel){panel->setVisible(false);panel->removeFromDesktop();}if(editor)effect.editorBeingDeleted(editor.get());
    }
    for(const auto rate:{48000.,384000.})
    {
        // A reopened editor must follow an outstanding edit from its predecessor,
        // without replacing a newer local intention with an intermediate adoption.
        auto effect=std::make_unique<GraphicEqProcessor>(rate>96000
            ? GraphicEqProcessor::PhaseMode::linearPhase : GraphicEqProcessor::PhaseMode::minimumPhase);
        const GraphicEqCurve original{{{20,0},{1000,0},{20000,0}},0};
        const GraphicEqCurve incoming{{{20,-3},{20000,-3}},-2};
        std::string error;effect->setCurve(original,error);effect->prepareToPlay(rate,256);
        const auto latency=effect->getLatencySamples();
        const auto openStarted = juce::Time::getMillisecondCounterHiRes();
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        const auto openMs = juce::Time::getMillisecondCounterHiRes() - openStarted;
        auto* panel=dynamic_cast<GraphicEqEditor*>(editor.get());
        const auto reopen=[&]
        {
            if(editor)effect->editorBeingDeleted(editor.get());
            editor.reset();editor.reset(effect->createEditor());
            panel=dynamic_cast<GraphicEqEditor*>(editor.get());
            if(panel)panel->setLiveCurveEditing(true);
        };
        juce::AudioBuffer<float> block(2,256);juce::MidiBuffer midi;
        const auto advance=[&](const auto& completed)
        {
            const auto deadline=juce::Time::getMillisecondCounterHiRes()+10000;
            while(!completed() && juce::Time::getMillisecondCounterHiRes()<deadline)
            {
                block.clear();effect->processBlock(block,midi);
                if(panel)panel->timerCallback();
                juce::Thread::sleep(1);
            }
            return completed();
        };
        if (rate > 96000)
        {
            const auto firstPaint = panel ? panel->createComponentSnapshot(panel->getLocalBounds()) : juce::Image{};
            const bool controlsReady = panel && panel->responseNeedsRefresh && !panel->response.isAvailable()
                && panel->draftCurve() == original && panel->mix.isEnabled() && panel->trim.isEnabled()
                && !panel->transientHeadroom.isEnabled() && firstPaint.isValid();
            const bool settled = panel && advance([&]{ return !panel->responseNeedsRefresh; });
            const auto referenceStart = juce::Time::getMillisecondCounterHiRes();
            const GraphicEqResponsePreview reference(effect->preparedImpulse(), effect->preparedSampleRate(), effect->firGroupDelaySamples());
            const auto referenceMs = juce::Time::getMillisecondCounterHiRes() - referenceStart;
            bool exact = settled && panel->response.isAvailable() && panel->transientHeadroom.isEnabled();
            for (size_t point = 0; exact && point < GraphicEqResponsePreview::points; ++point)
                exact &= panel->response.db(point, 37.5, -1.5) == reference.db(point, 37.5, -1.5);
            check("long FIR opens a usable face before the matching read-only response preview arrives", controlsReady && exact);
            auto* observation = cases.getLast().getDynamicObject();
            observation->setProperty("rate", rate);
            observation->setProperty("taps", int(effect->tapCount()));
            observation->setProperty("editorConstructionMs", openMs);
            observation->setProperty("synchronousReferenceMs", referenceMs);
        }
        if(panel)panel->setLiveCurveEditing(true);
        const bool queued=effect->requestLiveCurve(incoming,error);
        reopen();if(panel){panel->selectedPoint=2;panel->preamp.onDragStart();} // Hold before predecessor adoption.
        const bool adopted=advance([&]{return !effect->liveCurveEditPending();});
        check("reopened live curve controls follow predecessor adoption and clamp selection",queued && adopted && panel
            && effect->curve()==incoming && panel->draftCurve()==incoming && panel->selectedPoint==1
            && panel->frequency.getValue()==20000 && panel->gain.getValue()==-3 && panel->preamp.getValue()==-2);
        check("predecessor adoption rebases an unmoved held knob gesture without ending it", panel && panel->axesFrozen
            && panel->gestureStart && panel->gestureStart->curve == incoming && panel->undoStates.empty());
        if(panel){panel->preamp.setValue(-3,juce::sendNotificationSync);panel->preamp.setValue(-4,juce::sendNotificationSync);panel->preamp.onDragEnd();}
        check("remaining knob movement after external adoption is still a single complete history step", panel
            && panel->undoStates.size() == 1 && panel->undoStates.back().curve == incoming);
        const auto liveText = panel ? panel->curveTargetText() : juce::String();
        const auto liveWanted = panel ? panel->draftCurve() : GraphicEqCurve{};
        auto liveExport = panel ? panel->curveExportSelection() : std::function<void(const juce::File&)>();
        const auto liveFile = directory.getChildFile("live-pending-target-" + juce::String(rate, 0) + ".txt");
        if (panel) panel->preamp.setValue(-5, juce::sendNotificationSync);
        if (liveExport) liveExport(liveFile);
        GraphicEqCurve liveParsed; std::string liveParseError;
        check("live text export freezes requested target before adoption while later tuning keeps running", liveExport && panel
            && liveFile.loadFileAsString() == liveText && liveText.contains("requested target")
            && GraphicEqText::parse(liveText.toStdString(), liveParsed, liveParseError) && liveParsed == liveWanted
            && effect->curve() == incoming && panel->preamp.getValue() == -5 && effect->liveCurveEditPending());
        if (panel) panel->undoCurve.onClick();
        const bool nextAdopted=advance([&]{return !effect->liveCurveEditPending();});
        auto adjusted=incoming;adjusted.preampDb=-4;
        check("first knob after reopened adoption retains every other incoming frequency and gain",nextAdopted
            && effect->curve()==adjusted && effect->getLatencySamples()==latency);

        if (panel)
        {
            panel->preamp.onDragStart(); panel->preamp.setValue(-5, juce::sendNotificationSync);
            panel->preamp.setValue(-6, juce::sendNotificationSync); panel->preamp.onDragEnd();
            panel->undoCurve.onClick();
        }
        const bool historyUndo = advance([&]{return !effect->liveCurveEditPending();});
        check("real live history undo remains the latest target through asynchronous adoption at both rates", historyUndo && panel
            && effect->curve() == adjusted && panel->draftCurve() == adjusted && effect->getLatencySamples() == latency
            && panel->redoCurve.isEnabled() && !panel->phase.isEnabled());
        if (panel) panel->redoCurve.onClick();
        const bool historyRedo = advance([&]{return !effect->liveCurveEditPending();});
        auto redone = adjusted; redone.preampDb = -6;
        check("real live history redo becomes audible without changing phase or latency", historyRedo && panel
            && effect->curve() == redone && panel->draftCurve() == redone && effect->getLatencySamples() == latency);
        const bool previewReady = panel && advance([&]{ return !panel->responseNeedsRefresh; });
        const auto referenceStarted = juce::Time::getMillisecondCounterHiRes();
        const GraphicEqResponsePreview reference(effect->preparedImpulse(), effect->preparedSampleRate(), effect->firGroupDelaySamples());
        const auto referenceMs = juce::Time::getMillisecondCounterHiRes() - referenceStarted;
        bool previewExact = previewReady && historyRedo && effect->curve() == redone && reference.isAvailable();
        for (size_t i = 0; previewExact && i < GraphicEqResponsePreview::points; ++i)
            for (const float mix : {0.f, 50.f, 100.f})
                previewExact &= panel->response.db(i, mix, -1.5) == reference.db(i, mix, -1.5);
        check("background live frequency preview matches every point of the latest audible FIR",
            previewExact && panel->response.transientTrimDb() == reference.transientTrimDb());
        auto* previewCheck = cases.getLast().getDynamicObject();
        previewCheck->setProperty("rate", rate);
        previewCheck->setProperty("taps", int(effect->tapCount()));
        previewCheck->setProperty("synchronousReferenceMs", referenceMs);
        if (panel) panel->undoCurve.onClick();
        const bool historyReturned = advance([&]{return !effect->liveCurveEditPending();});
        const bool externalQueued = effect->requestLiveCurve(original, error);
        const bool externalAdopted = advance([&]{return !effect->liveCurveEditPending();});
        check("external adopted curve clears incompatible history and old redo targets", historyReturned && externalQueued && externalAdopted
            && panel && panel->draftCurve() == original && panel->undoStates.empty() && panel->redoStates.empty()
            && !panel->undoCurve.isEnabled() && !panel->redoCurve.isEnabled());
        const bool restoreQueued = effect->requestLiveCurve(adjusted, error);
        const bool restoreAdopted = advance([&]{return !effect->liveCurveEditPending();});
        check("external history boundary keeps the processor and display coherent", restoreQueued && restoreAdopted
            && panel && effect->curve() == adjusted && panel->draftCurve() == adjusted);

        const bool queuedAgain=effect->requestLiveCurve(original,error);
        reopen();
        if(panel)panel->preamp.setValue(-6,juce::sendNotificationSync);
        auto newer=adjusted;newer.preampDb=-6;
        const auto beforeIntermediate=effect->audibleCurveGeneration();
        const bool intermediate=advance([&]{return effect->audibleCurveGeneration()>beforeIntermediate;});
        check("intermediate adoption after reopening preserves a newer locally submitted curve",queuedAgain && intermediate
            && panel && effect->curve()==original && panel->draftCurve()==newer && panel->preamp.getValue()==-6);
        const bool newerAdopted=advance([&]{return !effect->liveCurveEditPending();});
        check("newer local curve still becomes audible after predecessor adoption",newerAdopted && panel
            && effect->curve()==newer && panel->draftCurve()==newer);

        const bool queuedUndo=effect->requestLiveCurve(incoming,error);
        reopen();
        if(panel)
        {
            // Two genuine knob changes request the currently audible A again
            // while B is pending. Equality with savedCurve is not an ownership test.
            panel->preamp.setValue(-5,juce::sendNotificationSync);
            panel->preamp.setValue(-6,juce::sendNotificationSync);
        }
        const auto beforeUndo=effect->audibleCurveGeneration();
        const bool undoIntermediate=advance([&]{return effect->audibleCurveGeneration()>beforeUndo;});
        check("explicit return to the audible curve survives an earlier pending adoption",queuedUndo && undoIntermediate
            && panel && effect->curve()==incoming && panel->draftCurve()==newer && panel->preamp.getValue()==-6);
        const bool undoAdopted=advance([&]{return !effect->liveCurveEditPending();});
        check("explicit return eventually restores its complete curve without latency changes",undoAdopted
            && effect->curve()==newer && effect->getLatencySamples()==latency);

        const bool queuedBeforeRefusal=effect->requestLiveCurve(incoming,error);
        reopen();
        const GraphicEqCurve refused{{{20,0},{999,0},{1000,-60},{1001,0},{20000,0}},0};
        if(panel){panel->draft=refused;panel->liveDirty=true;panel->submitLiveDraft();}
        const auto beforeRefusal=effect->audibleCurveGeneration();
        const bool refusalIntermediate=advance([&]{return effect->audibleCurveGeneration()>beforeRefusal;});
        check("intermediate adoption preserves a locally requested curve that may fail quality admission",queuedBeforeRefusal
            && refusalIntermediate && panel && effect->curve()==incoming && panel->draftCurve()==refused);
        const bool refusalCompleted=advance([&]{return !effect->liveCurveEditPending();});
        check("quality refusal retains its visible local draft and error while audible curve stays valid",refusalCompleted
            && panel && panel->draftCurve()==refused && panel->commitError.isNotEmpty() && effect->curve()==incoming);
        auto invalid=refused;invalid.points[1].frequencyHz=invalid.points[0].frequencyHz;
        const auto previousQualityError=panel?panel->commitError:juce::String();
        if(panel){panel->draft=invalid;panel->liveDirty=true;panel->submitLiveDraft();}
        const auto validationError=panel?panel->commitError:juce::String();
        if(panel)panel->timerCallback();
        check("new synchronous validation error is not replaced by an older quality refusal",panel
            && validationError.isNotEmpty() && validationError!=previousQualityError && panel->commitError==validationError);
        const bool queuedBeforeInvalid=effect->requestLiveCurve(original,error);
        reopen();
        if(panel){panel->draft=invalid;panel->liveDirty=true;panel->submitLiveDraft();}
        check("synchronously refused local draft keeps a visible error and has no accepted request identity",panel
            && panel->commitError.isNotEmpty() && panel->ownsLiveDraft && panel->localDraftGeneration==0);
        const bool invalidCompleted=advance([&]{return !effect->liveCurveEditPending();});
        check("older adoption does not erase a synchronously refused draft or its error",queuedBeforeInvalid && invalidCompleted
            && panel && effect->curve()==original && panel->draftCurve()==invalid && panel->commitError.isNotEmpty());
        const bool queuedWhileOpeningGraph = effect->requestLiveCurve(incoming, error);
        reopen();
        if (panel)
        {
            const auto point = panel->pointPosition(original.points[1]);
            const auto time = juce::Time::getCurrentTime();
            const juce::MouseEvent press(juce::Desktop::getInstance().getMainMouseSource(), point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0, panel, panel,
                time, point, time, 1, false);
            panel->mouseDown(press);
            const bool delivered = advance([&] { return !effect->liveCurveEditPending(); });
            check("an audible update leaves the held curve point and axes stable under the pointer",
                queuedWhileOpeningGraph && delivered && effect->curve() == incoming && panel->savedCurve == incoming
                && panel->graphDragging && panel->axesFrozen && panel->selectedCurvePoint() == 1
                && panel->draftCurve() == original && panel->deferredDraftFollow && panel->undoStates.empty());
            panel->mouseUp(press);
            panel->timerCallback();
            check("releasing an unmoved curve point follows the already audible curve without a new request",
                !panel->graphDragging && !panel->axesFrozen && panel->draftCurve() == incoming
                && !panel->deferredDraftFollow && panel->undoStates.empty() && !effect->liveCurveEditPending()
                && effect->getLatencySamples() == latency);
        }
        if(editor)effect->editorBeingDeleted(editor.get());
    }
    for (const auto mode : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase})
    {
        auto effect = std::make_unique<GraphicEqProcessor>(mode); std::string error;
        const GraphicEqCurve boosted{{{20, 0}, {1000, 6}, {20000, -3}}, 0};
        effect->setCurve(boosted, error); effect->setParameterPlain("mix", 63); effect->setParameterPlain("trim", 2);
        juce::MemoryBlock before, after; effect->getStateInformation(before);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get());
        check("curve headroom is hidden and refuses a direct callback in read-only mode", panel && !panel->headroom.isVisible());
        if (panel)
        {
            panel->headroom.onClick();
            check("read-only headroom cannot mutate imported curve", panel->draftCurve() == boosted);
            panel->setCurveCommitAction([](auto, auto) {});
            check("curve headroom button fits native authoring faceplate", panel->headroom.isVisible() && panel->headroom.isEnabled()
                && panel->getLocalBounds().contains(panel->headroom.getBounds()) && !panel->preamp.getBounds().intersects(panel->headroom.getBounds()));
            panel->headroom.onClick(); const auto reserved = panel->draftCurve();
            check("headroom reserves one dB below maximum target without editing points phase MIX or TRIM", reserved.preampDb == -7
                && reserved.points == boosted.points && panel->draftPhase() == mode && std::abs(value(*effect,"mix") - 63) < 1.e-4 && std::abs(value(*effect,"trim") - 2) < 1.e-4);
            bool bounded = true;
            for (int i = 0; i <= 400; ++i) bounded &= GraphicEqDesign::targetDb(reserved, 20 * std::pow(1000.0, double(i)/400)) <= -1.0 + 1.e-9;
            check("all sampled log-interpolated targets stay below minus one dB", bounded);
            check("stopped headroom remains unapplied and is one undoable edit", effect->curve() == boosted && panel->undoStates.size() == 1);
            panel->headroom.onClick();
            check("repeat headroom is idempotent and creates no extra undo", panel->draftCurve() == reserved && panel->undoStates.size() == 1);
            panel->undoCurve.onClick(); check("headroom undo restores exact original draft", panel->draftCurve() == boosted);
            panel->redoCurve.onClick(); check("headroom redo restores exact reserved draft", panel->draftCurve() == reserved);
            auto lowered = boosted; lowered.preampDb = -12; panel->draft = lowered; panel->clearHistory(); panel->updateDraftControls(); panel->headroom.onClick();
            check("headroom never raises an existing lower preamp", panel->draftCurve() == lowered && panel->undoStates.empty());
            panel->draft = {{{1000, -3}}, 0}; panel->updateDraftControls(); panel->headroom.onClick();
            check("already attenuating curve needs no extra preamp", panel->draft.preampDb == 0 && panel->undoStates.empty());
            panel->draft = {{{20, 1.11}, {1234, 5.37}, {20000, -3.11}}, -2.45}; panel->clearHistory(); panel->updateDraftControls(); panel->headroom.onClick();
            GraphicEqCurve fractional;
            check("fractional headroom round trips every double without rounding away margin", std::abs(panel->draft.preampDb + 6.37) < 1.e-12
                && GraphicEqText::parse(panel->curveTargetText().toStdString(), fractional, error) && fractional == panel->draft);
            auto exportComplete = panel->curveExportSelection();
            check("starting curve export removes stale headroom status", exportComplete && panel->headroomNotice.isEmpty());
            panel->headroom.onClick(); if (exportComplete) exportComplete({});
            check("export cancellation result takes priority over a newer headroom notice", panel->headroomNotice.isEmpty() && panel->exportNotice.isNotEmpty());
            panel->headroom.onClick();
            check("explicit headroom action replaces an older export result", !panel->headroomNotice.isEmpty() && panel->exportNotice.isEmpty());
            panel->draft = {{{1000, 24}}, 0}; panel->updateDraftControls(); panel->headroom.onClick();
            check("headroom preamp floor preserves gains and explicitly reports unmet margin", panel->draft.preampDb == -24
                && panel->draft.points[0].gainDb == 24 && panel->headroomNotice.contains("-24dB") && panel->headroomNotice.contains("0.00"));
            panel->draft = boosted; panel->clearHistory(); panel->beginDraftGesture(); panel->headroom.onClick();
            check("held physical knob rejects direct headroom click", panel->draftCurve() == boosted && !panel->headroom.isEnabled()); panel->endDraftGesture();
            panel->commitPending = true; panel->updateDraftControls(); panel->headroom.onClick();
            check("pending Apply rejects direct headroom click", panel->draftCurve() == boosted && !panel->headroom.isEnabled()); panel->commitPending = false;
            panel->draft.points.clear(); panel->updateDraftControls(); panel->headroom.onClick();
            check("invalid empty target is rejected without dereferencing a maximum", panel->draft.points.empty() && !panel->headroom.isEnabled());
            panel->draft = reserved; panel->updateDraftControls(); GraphicEqCurve parsed;
            check("headroom target exports through existing exact curve format", GraphicEqText::parse(panel->curveTargetText().toStdString(), parsed, error) && parsed == reserved);
            auto stream = directory.getChildFile(mode == GraphicEqProcessor::PhaseMode::linearPhase ? "linear-headroom.png" : "minimum-headroom.png").createOutputStream();
            check("headroom native button and readout render", stream && juce::PNGImageFormat().writeImageToStream(
                panel->createComponentSnapshot(panel->getLocalBounds(), true, 1.5f), *stream));
            effect->getStateInformation(after); check("stopped headroom preserves exact processor bytes before Apply", before == after);
        }
        if (editor) effect->editorBeingDeleted(editor.get());
    }
    for (const auto mode : {GraphicEqProcessor::PhaseMode::minimumPhase, GraphicEqProcessor::PhaseMode::linearPhase})
    {
        auto effect = std::make_unique<GraphicEqProcessor>(mode); std::string error;
        const GraphicEqCurve boosted{{{1000, 6}}, 0}; effect->setCurve(boosted, error); effect->prepareToPlay(48000, 256);
        const auto latency = effect->getLatencySamples(); const auto taps = effect->tapCount();
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        auto* panel = dynamic_cast<GraphicEqEditor*>(editor.get());
        check("live headroom uses the actual prepared editor", panel && effect->isPrepared());
        if (panel)
        {
            panel->setLiveCurveEditing(true);
            auto predecessor = boosted; predecessor.points[0].gainDb = 9;
            const bool queued = effect->requestLiveCurve(predecessor, error);
            panel->headroom.onClick();
            check("headroom supersedes an in-flight live curve using the current visible draft", queued && panel->ownsLiveDraft
                && panel->draft.points == boosted.points && panel->draft.preampDb == -7 && panel->localDraftGeneration == effect->requestedCurveGeneration());
            check("live headroom queues background design without immediate audible replacement", effect->liveCurveEditPending()
                && effect->curve() == boosted && panel->draft.preampDb == -7 && !panel->applyCurve.isVisible());
            juce::AudioBuffer<float> block(2, 256); juce::MidiBuffer midi;
            const auto deadline = juce::Time::getMillisecondCounterHiRes() + 10000;
            while (effect->liveCurveEditPending() && juce::Time::getMillisecondCounterHiRes() < deadline)
            { block.clear(); effect->processBlock(block, midi); panel->timerCallback(); juce::Thread::sleep(1); }
            check("live headroom becomes audible through existing fixed-latency adoption", !effect->liveCurveEditPending()
                && effect->curve() == panel->draftCurve() && effect->curve().preampDb == -7
                && effect->getLatencySamples() == latency && effect->tapCount() == taps && panel->commitError.isEmpty());
            for (size_t n = 0; n < taps / 256 + 16; ++n)
            {
                for (int ch = 0; ch < 2; ++ch) juce::FloatVectorOperations::fill(block.getWritePointer(ch), .1f, 256);
                effect->processBlock(block, midi);
            }
            const auto expected = .1 * std::pow(10., -1. / 20.); double maximumError = 0;
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < 256; ++n)
                maximumError = std::max(maximumError, std::abs(double(block.getSample(ch, n)) - expected));
            check("headroom actual offline stereo PCM has minus one dB net gain", maximumError < 1.e-4);
            juce::MemoryBlock state; effect->getStateInformation(state); auto restored = std::make_unique<GraphicEqProcessor>();
            restored->setStateInformation(state.getData(), int(state.getSize()));
            check("adopted headroom uses existing saved curve and phase state", restored->curve() == effect->curve() && restored->phaseMode() == mode);
        }
        if (editor) effect->editorBeingDeleted(editor.get());
    }
    for(const auto rate:{96000.,176400.,192000.,352800.,384000.})
    {
        auto effect=std::make_unique<GraphicEqProcessor>();std::string error;
        const GraphicEqCurve flat{{{1000,0}},0};effect->setCurve(flat,error);effect->prepareToPlay(rate,256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect->createEditor());
        auto* native=dynamic_cast<GraphicEqEditor*>(editor.get());
        if(native)native->setLiveCurveEditing(true);
        check("scheduled high-rate audition preserves native curve knobs and ordinary live controls",effect->isPrepared() && native
            && effect->liveCurveEditingAvailable() && native->liveEditing
            && native->mix.isEnabled() && native->trim.isEnabled());
        if(rate>96000)
        {
            const auto latency=effect->getLatencySamples();auto wanted=flat;wanted.preampDb=-3;
            check("high-rate curve queues off-thread and preserves audible state until adoption",effect->requestLiveCurve(wanted,error)
                && error.empty() && effect->liveCurveEditPending()
                && effect->curve()==flat && effect->getLatencySamples()==latency && effect->isPrepared());
        }
        if(editor)effect->editorBeingDeleted(editor.get());
    }
    {
        // Presentation fixture only: does not claim LV2 provider/cache sync.
        SpectralProcessor parameters;
        std::vector<float> before;
        for (auto* parameter : parameters.getParameters()) before.push_back(parameter->getValue());
        Lv2ParameterEditor panel(parameters);
        const auto render = [&](const char* name)
        {
            auto stream = directory.getChildFile(name).createOutputStream();
            return stream && juce::PNGImageFormat().writeImageToStream(
                panel.createComponentSnapshot(panel.getLocalBounds(), true, 1.5f), *stream);
        };
        check("hosted parameter faceplate renders original generic controls", render("lv2-faceplate.png"));
        const auto findViewport = [](auto&& self, juce::Component& component) -> juce::Viewport*
        {
            if (auto* viewport = dynamic_cast<juce::Viewport*>(&component)) return viewport;
            for (auto* child : component.getChildren()) if (auto* found = self(self, *child)) return found;
            return nullptr;
        };
        auto* viewport = findViewport(findViewport, panel);
        if (viewport) viewport->setViewPosition(0, 100000);
        check("hosted parameter faceplate preserves scrolling and renders later rows", viewport && render("lv2-faceplate-scrolled.png"));
        panel.setSize(480, 320);
        check("hosted parameter faceplate renders compact view without rebuilding controls", render("lv2-faceplate-compact.png"));
        bool unchanged = true;
        for (int n = 0; n < parameters.getParameters().size(); ++n)
            unchanged &= parameters.getParameters()[n]->getValue() == before[size_t(n)];
        check("opening painting scrolling and resizing hosted faceplate never change parameter targets", unchanged);
    }
    for (const auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::shortWindow,
                           SpectralProcessor::AnalysisMode::bassLong})
    {
        SpectralProcessor effect(mode); effect.prepareToPlay(48000,256);
        const auto label = effect.getName() + " native A/B: ";
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        check(label + "comparison tools start folded", native && !native->toneA.isVisible()
            && !native->toneB.isVisible() && !native->toneCopy.isVisible());
        if (native) native->spectralDetails.onClick();
        check(label + "hardware buttons fit without covering band screen or starting menu", native && native->getWidth() == 1080 && !native->isResizable() && native->toneA.isVisible()
            && native->toneB.isVisible() && native->toneCopy.isVisible() && native->toneA.getBottom()<107
            && !native->toneCopy.getBounds().intersects(native->spectralStart.getBounds()));
        if (!native) continue;
        native->toneCopy.onClick(); native->toneB.onClick(); effect.setParameterPlain("depth", .72f);
        native->toneA.onClick();
        check(label + "real buttons recall A", value(effect,"depth") == .35f && native->toneA.getToggleState());
        native->toneB.onClick();
        check(label + "real buttons recall edited B", std::abs(value(effect,"depth")-.72f)<1e-6 && native->toneB.getToggleState());
        effect.editorBeingDeleted(editor.get()); editor.reset();
        editor.reset(effect.createEditorAndMakeActive()); native=dynamic_cast<BuiltinEditor*>(editor.get());
        check(label + "closing and reopening retains instance banks", native && native->toneB.getToggleState());
        if (!native) continue;
        effect.setParameterPlain("mix", .67f); effect.setParameterPlain("delta",1);
        native->dryCompare.onClick(); native->toneA.onClick();
        check(label + "tuning switch preserves pending dry return", native->comparisonReturn && native->returnCompare.isEnabled()
            && value(effect,"mix")==0 && value(effect,"delta")==0);
        native->returnCompare.onClick();
        check(label + "return recalls original monitor state", std::abs(value(effect,"mix")-.67f)<1e-6 && value(effect,"delta")==1);
        check(label + "compact hardware renders", native->screenshot(directory.getChildFile(effect.getName()+"-ab.png")).isEmpty());
        native->spectralDetails.onClick();
        check(label + "full hardware renders", native->screenshot(directory.getChildFile(effect.getName()+"-ab-full.png")).isEmpty());
    }
    const auto compactOutput = [&](auto& editor, const juce::String& file, juce::Point<int> minimum = {668, 364})
    {
        auto& device = *editor.getAudioProcessor();
        juce::MemoryBlock before, after;
        device.getStateInformation(before);
        const auto initial = juce::Point<int>(editor.getWidth(), editor.getHeight());
        bool fits = initial.y <= (minimum.x == 668 ? 400 : 426);
        for (const auto size : {minimum, juce::Point<int>(1072, 498)})
        {
            fits &= NativeEditorViewport::fitOwnedEditor(editor, size, 12)
                && editor.getWidth() == size.x && editor.getHeight() == size.y;
            for (auto* a : editor.getChildren()) if (a->isVisible())
            {
                fits &= editor.getLocalBounds().contains(a->getBounds()) && !a->getBounds().isEmpty();
                for (auto* b : editor.getChildren()) if (a != b && b->isVisible())
                    fits &= !a->getBounds().intersects(b->getBounds());
            }
            if (size == minimum)
                fits &= editor.screenshot(directory.getChildFile(file + "-compact.png")).isEmpty();
        }
        editor.setSize(initial.x, initial.y);
        device.getStateInformation(after);
        return fits && before == after;
    };
    {
        LoudnessProcessor meter; juce::MemoryBlock before, after; meter.getStateInformation(before);
        meter.prepareToPlay(48000, 256); juce::MidiBuffer midi; juce::AudioBuffer<float> audio(2, 256);
        for (int block = 0; block < 600; ++block) {
            for (int i = 0; i < 256; ++i) { const float sample = .1f * float(std::sin(juce::MathConstants<double>::twoPi * 997 * (block * 256 + i) / 48000)); audio.setSample(0, i, sample); audio.setSample(1, i, sample); }
            meter.processBlock(audio, midi);
        }
        LoudnessObservation reading;
        check("loudness native instance observes actual PCM", meter.readObservation(reading) && reading.shortTermReady && reading.shortTermValid && std::abs(reading.shortTermLufs + 20) < .1);
        std::unique_ptr<juce::AudioProcessorEditor> editor(meter.createEditor());
        auto* native = dynamic_cast<LoudnessEditor*>(editor.get());
        check("loudness actual native fascia renders live LUFS", native && native->screenshot(directory.getChildFile("loudness-meter.png")).isEmpty());
        check("all three loudness windows and reset key fit a small drawer without changing meter state",
            native && compactOutput(*native, "loudness-meter", {724, 318}));
        check("loudness actual native integrated reading is ready", meter.readObservation(reading) && reading.integratedReady
              && reading.integratedValid && std::abs(reading.integratedLufs + 20) < .1);
        auto* resetButton = native ? dynamic_cast<juce::Button*>(native->findChildWithID("loudnessReset")) : nullptr;
        const auto previousEpoch = reading.resetGeneration;
        if (resetButton && resetButton->onClick) resetButton->onClick();
        check("loudness physical reset queues an epoch without touching audio history", resetButton
              && meter.measurementResetGeneration() != previousEpoch && meter.readObservation(reading)
              && reading.resetGeneration == previousEpoch && reading.integratedReady);
        check("loudness reset-pending screen hides old readings", native && native->screenshot(directory.getChildFile("loudness-reset-pending.png")).isEmpty());
        meter.processBlock(audio, midi);
        check("loudness audio block acknowledges actual button reset", meter.readObservation(reading)
              && reading.resetGeneration == meter.measurementResetGeneration() && reading.frames == 0 && !reading.integratedReady);
        meter.releaseResources();
        check("loudness native stopped screen renders without stale readings", native && native->screenshot(directory.getChildFile("loudness-stopped.png")).isEmpty());
        meter.prepareToPlay(48000, 256);
        check("loudness native awaiting audio screen", native && native->screenshot(directory.getChildFile("loudness-waiting.png")).isEmpty());
        audio.setSize(2, 9600); audio.clear(); meter.processBlock(audio, midi);
        check("loudness native incomplete window screen", native && native->screenshot(directory.getChildFile("loudness-warming.png")).isEmpty());
        audio.setSize(2, 4800); audio.clear();
        for (int block = 0; block < 30; ++block) meter.processBlock(audio, midi);
        check("loudness native real silence infinity glyph", native && native->screenshot(directory.getChildFile("loudness-silence.png")).isEmpty());
        audio.setSample(0, 0, std::numeric_limits<float>::quiet_NaN()); meter.processBlock(audio, midi);
        check("loudness native contaminated window screen", native && native->screenshot(directory.getChildFile("loudness-invalid.png")).isEmpty());
        audio.clear(); for (int block = 0; block < 31; ++block) meter.processBlock(audio, midi);
        check("loudness integrated invalidity persists after rolling windows recover", meter.readObservation(reading)
              && reading.momentaryValid && reading.shortTermValid && !reading.integratedValid && !reading.integratedFull);
        check("loudness integrated-only fault remains visible", native && native->screenshot(directory.getChildFile("loudness-integrated-invalid.png")).isEmpty());
        meter.getStateInformation(after);
        check("loudness native panel leaves machine state unchanged", before == after);
    }
    #if defined(AURA_CONTROL_FORMAT_FIXTURES)
    {
        const juce::File fixtureFile(AURA_CLAP_FIXTURE_PATH);
        juce::DynamicLibrary module(fixtureFile.getFullPathName());
        using Mode = void (*)(int);
        const auto mode = reinterpret_cast<Mode>(module.getFunction("AuraClapEmptyStateMode"));
        struct Reset { Mode mode; ~Reset() { if (mode) mode(0); } } reset{mode};
        if (mode) mode(1);
        PluginLibrary library; ProcessGraph source; source.protection = false;
        const auto descriptions = library.scan(fixtureFile);
        for (const auto& description : descriptions)
            if (!description.name.contains("Mono"))
            {
                auto slot = library.create(description, 48000, 256, fixtureFile.getFullPathName());
                if (slot && slot->processor) { source.lanes[0]->slots.push_back(std::move(slot)); break; }
            }
        auto* original = source.lanes[0]->slots.empty() ? nullptr : source.lanes[0]->slots[0]->processor.get();
        auto gain = [](juce::AudioProcessor* processor) -> juce::AudioProcessorParameter*
        { return processor && !processor->getParameters().isEmpty() ? processor->getParameters()[0] : nullptr; };
        // This CLAP hosted parameter is normalized over the fixture's 0..2 gain.
        if (auto* parameter = gain(original)) parameter->setValueNotifyingHost(.125f);
        juce::String error; const auto document = source.session(&error);
        juce::MemoryBlock decoded;
        const bool captured = mode && original && error.isEmpty() && document.isObject()
            && decoded.fromBase64Encoding(document["lanes"][0]["slots"][0]["state"].toString()) && decoded.getSize() == 0;
        check("actual CLAP fixture successfully saves a valid empty state (mode=" + juce::String(int(mode != nullptr))
            + ", instances=" + juce::String(int(source.lanes[0]->slots.size())) + ", descriptions="
            + juce::String(descriptions.size()) + ", error=" + error + ")", captured);
        ProcessGraph restored;
        const bool loaded = captured && restored.loadSession(document, library).isEmpty()
            && restored.lanes[0]->slots[0]->processor;
        auto* restoredParameter = loaded ? gain(restored.lanes[0]->slots[0]->processor.get()) : nullptr;
        check("empty CLAP session load applies provider state rather than constructor default", loaded && restoredParameter
            && std::abs(restoredParameter->getValue() - .125f) < 1e-6f);
        const bool copied = captured && source.duplicateLane(0, library).isEmpty() && source.lanes.size() == 2;
        auto* clone = copied ? source.lanes[1]->slots[0]->processor.get() : nullptr;
        auto* cloneParameter = gain(clone);
        check("empty CLAP bus copy restores independent muted plugin instance", copied && clone && clone != original
            && cloneParameter && source.lanes[1]->mute && !source.lanes[1]->solo
            && std::abs(cloneParameter->getValue() - .125f) < 1e-6f);
        if (cloneParameter) cloneParameter->setValueNotifyingHost(.375f);
        if (copied) { source.lanes[0]->mute = true; source.lanes[1]->mute = false; }
        bool pcm = loaded && copied && restored.prepare(48000, 256).isEmpty() && source.prepare(48000, 256).isEmpty();
        std::array<float, 256> inputLeft{}, inputRight{}, originalLeft{}, originalRight{}, cloneLeft{}, cloneRight{};
        inputLeft.fill(.2f); inputRight.fill(-.2f);
        const float* inputs[]{inputLeft.data(), inputRight.data()};
        float* restoredOutputs[]{originalLeft.data(), originalRight.data()}; float* copiedOutputs[]{cloneLeft.data(), cloneRight.data()};
        for (int block = 0; block < 12 && pcm; ++block)
        { restored.process(inputs, 2, restoredOutputs, 2, 256); source.process(inputs, 2, copiedOutputs, 2, 256); }
        for (size_t n = 0; n < inputLeft.size(); ++n)
            pcm &= std::abs(originalLeft[n] - .05f) <= 2e-6f && std::abs(originalRight[n] + .05f) <= 2e-6f
                && std::abs(cloneLeft[n] - .15f) <= 2e-6f && std::abs(cloneRight[n] + .15f) <= 2e-6f;
        check("loaded empty CLAP state and independently edited copy produce actual stereo PCM", pcm);
        restored.release(); source.release();
        if (cloneParameter) cloneParameter->setValueNotifyingHost(.125f);
        if (mode) mode(2);
        ProcessGraph rejected;
        const bool rejectedLoad = captured && rejected.loadSession(document, library).isEmpty();
        check("provider rejection of empty CLAP state is retained as missing slot", rejectedLoad
            && !rejected.lanes[0]->slots[0]->processor && rejected.lanes[0]->slots[0]->error.contains("State restore failed"));
        const auto countBefore = source.lanes.size();
        check("empty CLAP copy restore failure preserves original graph instances", captured && source.duplicateLane(0, library).isNotEmpty()
            && source.lanes.size() == countBefore && source.lanes[0]->slots[0]->processor.get() == original);
    }
    #endif
    {
        PluginLibrary library; ProcessGraph graph; graph.protection = false;
        auto slot = library.builtin("Trim");
        auto* originalProcessor = slot->processor.get();
        *static_cast<Builtin*>(originalProcessor)->amount = -6;
        graph.lanes[0]->gainDb = -3; graph.lanes[0]->pan = .2f; graph.lanes[0]->solo = true;
        auto* extension = new juce::DynamicObject(); extension->setProperty("userNote", "Keep lane extension");
        graph.lanes[0]->sessionRecord = juce::var(extension);
        graph.lanes[0]->slots.push_back(std::move(slot));
        juce::String error; const auto original = graph.session(&error);
        auto* originalLane = graph.lanes[0].get();
        const bool copied = error.isEmpty() && graph.duplicateLane(0, library).isEmpty() && graph.lanes.size() == 2;
        check("copy bus builds independent muted non-solo candidate", copied && graph.lanes[1]->mute && !graph.lanes[1]->solo
            && graph.lanes[1]->gainDb == -3 && graph.lanes[1]->pan == .2f && graph.lanes[1]->name.endsWith(" COPY"));
        check("copy bus preserves original lane and processor objects", copied && graph.lanes[0].get() == originalLane
            && graph.lanes[0]->slots[0]->processor.get() == originalProcessor
            && graph.lanes[1]->slots[0]->processor.get() != originalProcessor);
        const auto after = graph.session(&error);
        // A copied machine needs a fresh routing identity. Compare every other
        // serialized field exactly; reusing the source ID would alias its cables.
        auto copiedSlots = after["lanes"][1]["slots"].clone();
        const auto originalSlotId = original["lanes"][0]["slots"][0]["instanceId"].toString();
        const auto copiedSlotId = copiedSlots[0]["instanceId"].toString();
        if (auto* object = copiedSlots[0].getDynamicObject()) object->setProperty("instanceId", originalSlotId);
        check("copy bus preserves exact source record ordered state and lane extensions", copied && error.isEmpty()
            && juce::JSON::toString(after["lanes"][0]) == juce::JSON::toString(original["lanes"][0])
            && juce::JSON::toString(copiedSlots) == juce::JSON::toString(original["lanes"][0]["slots"])
            && after["lanes"][1]["userNote"].toString() == "Keep lane extension");
        check("copy bus assigns independent valid lane and machine routing identities", copied
            && juce::Uuid(copiedSlotId).toString() == copiedSlotId && copiedSlotId != originalSlotId
            && after["lanes"][1]["instanceId"].toString() != original["lanes"][0]["instanceId"].toString());
        if (copied)
        {
            *static_cast<Builtin*>(graph.lanes[1]->slots[0]->processor.get())->amount = -12;
            check("copied plugin edit does not alias source parameter", static_cast<Builtin*>(originalProcessor)->amount->get() == -6);
            ProcessGraph baseline;
            bool exact = baseline.loadSession(original, library).isEmpty() && baseline.prepare(48000, 256).isEmpty()
                && graph.prepare(48000, 256).isEmpty();
            std::array<float, 256> left{}, right{}, baseLeft{}, baseRight{}, copyLeft{}, copyRight{};
            const float* inputs[]{left.data(), right.data()}; float* baseOutputs[]{baseLeft.data(), baseRight.data()};
            float* copyOutputs[]{copyLeft.data(), copyRight.data()}; double difference = 0;
            for (int block = 0; block < 32 && exact; ++block)
            {
                for (int n = 0; n < 256; ++n) { left[size_t(n)] = .2f * std::sin(float(block * 256 + n) * .03f); right[size_t(n)] = -left[size_t(n)]; }
                baseline.process(inputs, 2, baseOutputs, 2, 256); graph.process(inputs, 2, copyOutputs, 2, 256);
                for (size_t n = 0; n < left.size(); ++n)
                    difference = std::max({difference, std::abs(double(baseLeft[n]) - copyLeft[n]), std::abs(double(baseRight[n]) - copyRight[n])});
            }
            check("muted bus copy preserves actual original graph PCM", exact && difference <= 2e-6);
            check("prepared graph rejects bus copy without changing instances", graph.duplicateLane(0, library).isNotEmpty()
                && graph.lanes.size() == 2 && graph.lanes[0]->slots[0]->processor.get() == originalProcessor);
            baseline.release(); graph.release();
            graph.lanes[0]->mute = true; graph.lanes[0]->solo = false; graph.lanes[1]->mute = false;
            bool audible = graph.prepare(48000, 256).isEmpty(); left.fill(.2f); right.fill(.2f);
            for (int block = 0; block < 12 && audible; ++block) graph.process(inputs, 2, copyOutputs, 2, 256);
            const float expected = .2f * float(std::pow(10.0, -15.0 / 20));
            for (size_t n = 0; n < left.size(); ++n)
                audible &= std::abs(copyLeft[n] - expected * .8f) <= 2e-6 && std::abs(copyRight[n] - expected) <= 2e-6;
            check("explicitly enabled copied bus processes its independent state and mix", audible && expected > .01f);
            graph.release();
        }
        ProcessGraph missing; auto document = original.clone();
        document["lanes"][0]["slots"][0]["identity"].getDynamicObject()->setProperty("builtinVersion", 99);
        const bool retained = missing.loadSession(document, library).isEmpty() && !missing.lanes[0]->slots[0]->processor;
        const auto beforeMissing = missing.session(&error);
        const bool duplicatedMissing = retained && missing.duplicateLane(0, library).isEmpty();
        const auto afterMissing = missing.session(&error);
        auto copiedMissingSlots = afterMissing["lanes"][1]["slots"].clone();
        const auto missingSourceId = beforeMissing["lanes"][0]["slots"][0]["instanceId"].toString();
        const auto missingCopyId = copiedMissingSlots[0]["instanceId"].toString();
        if (auto* object = copiedMissingSlots[0].getDynamicObject()) object->setProperty("instanceId", missingSourceId);
        check("missing bus copy retains exact unsupported state and identity", duplicatedMissing && error.isEmpty()
            && !missing.lanes[1]->slots[0]->processor
            && missingCopyId != missingSourceId
            && juce::JSON::toString(copiedMissingSlots) == juce::JSON::toString(beforeMissing["lanes"][0]["slots"]));
        ProcessGraph failure; auto invalid = library.builtin("parametric-eq");
        auto* bad = new BadCopyState(); invalid->processor = std::unique_ptr<BadCopyState>(bad);
        failure.lanes[0]->slots.push_back(std::move(invalid));
        check("copy restore failure retains original graph and processor", failure.duplicateLane(0, library).isNotEmpty()
            && failure.lanes.size() == 1 && failure.lanes[0]->slots[0]->processor.get() == bad);
        failure.running = true;
        check("running graph rejects copy before capture", failure.duplicateLane(0, library).isNotEmpty() && failure.lanes.size() == 1);
        failure.running = false;
        check("invalid bus index does not mutate graph", failure.duplicateLane(2, library).isNotEmpty() && failure.lanes.size() == 1);
        ProcessGraph full; while (full.lanes.size() < size_t(ProcessGraph::maxLanes)) full.addLane();
        check("parallel bus maximum rejects extra copy", full.duplicateLane(0, library).isNotEmpty() && full.lanes.size() == size_t(ProcessGraph::maxLanes));
    }
    {
        ParametricEqProcessor effect;
        auto* editor = effect.createEditorAndMakeActive();
        auto* actions = editor ? findControl(*editor, "eqActions") : nullptr;
        const auto minimum = NativeEditorViewport::minimumOwnedEditorSize(*editor);
        {
            NativeEditorViewport viewport(editor, {740, 520});
            check("narrow viewport retains minimum EQ width and fills the available height",
                editor->getWidth() == minimum.x && editor->getHeight() >= minimum.y
                && viewport.visibleEditorArea().getHeight() == editor->getHeight());
            auto* details = findControl(*editor, "eqDetails");
            check("a laptop rack opens the entire EQ including presets and precision without scrolling",
                actions && details && actions->isVisible() && details->isVisible() && viewport.visibleEditorArea().contains(editor->getLocalBounds())
                && editor->getComponentAt(actions->getBounds().getCentre()) == actions
                && editor->getComponentAt(details->getBounds().getCentre()) == details);
            viewport.setSize(560, 520);
            check("a narrower fallback still begins with the preset menu partially offscreen", actions && actions->isVisible() && !viewport.visibleEditorArea().contains(actions->getBounds()));
            check("small native viewport top renders", viewport.screenshot(directory.getChildFile("eq-small-top.png")).isEmpty());
            viewport.reveal(actions);
            check("focus reveal brings complete EQ preset menu into small viewport", actions && viewport.visibleEditorArea().contains(actions->getBounds()));
            check("small native viewport preset menu renders", viewport.screenshot(directory.getChildFile("eq-small-presets.png")).isEmpty());
            const auto footerArea = viewport.visibleEditorArea();
            juce::Component otherMachine;
            viewport.reveal(&otherMachine); viewport.reveal(editor); viewport.reveal(nullptr);
            check("unrelated or editor-level focus leaves scrolled controls in place", viewport.visibleEditorArea() == footerArea);
            viewport.setSize(1200, 950); viewport.reveal(actions);
            check("expanded viewport exposes complete original native editor", viewport.visibleEditorArea().contains(editor->getLocalBounds()));
        }
        check("viewport destruction unbinds native editor before processor reuse", effect.getActiveEditor() == nullptr);
        const auto fitted = NativeEditorViewport::fittedSize({1060, 884}, {1920, 0, 853, 640});
        check("logical HiDPI available area bounds viewport dimensions", fitted.x == 805 && fitted.y == 544);
    }
    {
        // Same bare viewport used by the worker surface.
        ParametricEqProcessor effect;
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* actions = editor ? findControl(*editor, "eqActions") : nullptr;
        const auto actionArea = actions ? editor->getLocalArea(actions,actions->getLocalBounds()) : juce::Rectangle<int>();
        const auto originalSize = editor->getLocalBounds();
        juce::Viewport viewport; viewport.setSize(700,440); viewport.setViewedComponent(editor.get(),false);
        check("worker-sized EQ viewport begins with presets outside view", actions && actions->isVisible() && !viewport.getViewArea().contains(actionArea));
        NativeEditorViewport::revealControl(viewport,*editor,actions);
        check("embedded viewport reveals complete EQ preset menu without resizing editor", actions
            && viewport.getViewArea().contains(actionArea) && editor->getLocalBounds()==originalSize);
        viewport.setViewedComponent(nullptr,false);
        if (editor) effect.editorBeingDeleted(editor.get());
    }
    auto edit = [&](juce::AudioProcessorEditor& editor, const juce::String& id, double plain)
    {
        auto* slider = dynamic_cast<juce::Slider*>(findControl(editor, id));
        if (!slider) return false;
        slider->setValue(plain, juce::sendNotificationSync); return true;
    };
    auto enterText = [&](juce::AudioProcessorEditor& editor, const juce::String& id, const juce::String& text)
    {
        auto* slider = dynamic_cast<juce::Slider*>(findControl(editor, id));
        if (!slider) return false;
        slider->showTextBox();
        for (auto* child : slider->getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child))
                if (auto* input = label->getCurrentTextEditor())
                {
                    input->setText(text, false); slider->hideTextBox(false);
                    return true; // Actual label commit invokes production parser/attachment.
                }
        slider->hideTextBox(true); return false;
    };
    {
        BandLimitProcessor band;
        juce::MemoryBlock before, after; band.getStateInformation(before);
        std::unique_ptr<juce::AudioProcessorEditor> editor(band.createEditorAndMakeActive());
        auto* native = dynamic_cast<BandLimitEditor*>(editor.get());
        check("band limit opens its native hardware panel", native != nullptr);
        bool controlsPresent = native != nullptr;
        for (const auto* id : {"lowCutEnabled", "highCutEnabled", "lowCutHz", "highCutHz", "lowCutSlope", "highCutSlope"})
            controlsPresent &= editor && findControl(*editor, id);
        check("band limit exposes both complete independent hardware controls", controlsPresent);
        check("band limit untouched bypass preview renders", native && native->screenshot(directory.getChildFile("band-limit-off.png")).isEmpty());
        band.getStateInformation(after);
        check("opening band limit and painting preserve its exact saved controls", before == after && !band.settings().lowCutEnabled && !band.settings().highCutEnabled);
        if(native)
        {
            const auto down=native->cutPoint(0); const auto now=juce::Time::getCurrentTime();
            const auto event=[&](juce::Point<float> point,bool dragged,int clicks=1)
            {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,native,native,now,down,now,clicks,dragged);};
            native->mouseDown(event(down,false));native->mouseDrag(event(down.translated(45,0),true));
            check("cut curve point updates frequency before release without enabling filters",band.settings().lowCutHz>20
                && !band.settings().lowCutEnabled && !band.settings().highCutEnabled && band.settings().highCutHz==20000);
            native->mouseUp(event(down.translated(45,0),true));
            native->mouseDoubleClick(event(native->cutPoint(0),false,2));
            check("cut curve point double click restores frequency default and keeps slopes",band.settings().lowCutHz==20
                && band.settings().highCutHz==20000 && !band.settings().lowCutEnabled);
        }
        check("band limit actual Hz text attachments accept units", native && enterText(*native, "lowCutHz", "80Hz")
            && enterText(*native, "highCutHz", "12kHz") && band.settings().lowCutHz == 80 && band.settings().highCutHz == 12000);
        auto* lowOn = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "lowCutEnabled")) : nullptr;
        auto* highOn = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "highCutEnabled")) : nullptr;
        auto* lowSlope = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "lowCutSlope24")) : nullptr;
        auto* highSlope = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "highCutSlope48")) : nullptr;
        const auto slopeLatched = [&](const juce::String& prefix, int selected)
        {
            for (const int slope : {12, 24, 48})
            {
                auto* key = editor ? dynamic_cast<juce::Button*>(findControl(*editor, prefix + "Slope" + juce::String(slope))) : nullptr;
                if (!key || key->getToggleState() != (slope == selected)) return false;
            }
            return true;
        };
        bool firstView = native && native->getWidth() == 920 && native->getHeight() <= 430;
        if (native)
            for (const auto* id : {"lowCutEnabled", "highCutEnabled", "lowCutHz", "highCutHz", "lowCutSlope", "highCutSlope"})
            {
                auto* control = findControl(*native, id);
                firstView &= control && juce::Rectangle<int>(0, 0, 920, 350).contains(native->getLocalArea(control, control->getLocalBounds()));
            }
        check("band limit essential controls fit the first 350 logical pixels without scrolling", firstView);
        check("band limit slope keys show exactly the stored choice on both ends", slopeLatched("lowCut", 12) && slopeLatched("highCut", 12));
        if (lowOn) lowOn->setToggleState(true, juce::sendNotificationSync);
        if (highOn) highOn->setToggleState(true, juce::sendNotificationSync);
        if (lowSlope) lowSlope->onClick();
        if (highSlope) highSlope->onClick();
        check("band limit buttons and slope selectors change actual processor", band.settings().lowCutEnabled && band.settings().highCutEnabled
            && band.settings().lowCutSlope == 24 && band.settings().highCutSlope == 48);
        band.setParameterPlain("lowCutSlope", 48);
        check("band limit external choice updates relatch keys without changing the other end", slopeLatched("lowCut", 48)
            && slopeLatched("highCut", 48) && band.settings().lowCutSlope == 48 && band.settings().highCutSlope == 48);
        if (lowSlope) lowSlope->onClick();
        juce::MemoryBlock beforeRepeat, afterRepeat; band.getStateInformation(beforeRepeat);
        if (lowSlope) lowSlope->onClick();
        band.getStateInformation(afterRepeat);
        check("band limit pressing the selected slope preserves exact state and keeps it latched", beforeRepeat == afterRepeat
            && slopeLatched("lowCut", 24) && slopeLatched("highCut", 48));
        check("band limit active two-ended panel renders", native && native->screenshot(directory.getChildFile("band-limit-active.png")).isEmpty());
        check("both cut controls and the response fit in a 740 pixel drawer without retuning",
            native && compactOutput(*native, "band-limit-active", {740, 350}));
        if (lowOn) lowOn->setToggleState(false, juce::sendNotificationSync);
        check("disabling one cutoff keeps the other and all stored tuning", !band.settings().lowCutEnabled && band.settings().highCutEnabled
            && band.settings().lowCutHz == 80 && band.settings().lowCutSlope == 24 && band.settings().highCutHz == 12000 && band.settings().highCutSlope == 48);
        check("band limit invalid native frequency text retains tuning", native && enterText(*native, "lowCutHz", "nan")
            && enterText(*native, "highCutHz", "21kHz") && band.settings().lowCutHz == 80 && band.settings().highCutHz == 12000);
        band.setParameterPlain("highCutHz", 20000); band.prepareToPlay(44100, 256);
        check("band limit effective 44.1k corner renders without rewriting 20k target", band.isPrepared()
            && BandLimitKernel::effectiveFrequency(band.settings().highCutHz, band.sampleRate()) == 19845
            && native && native->screenshot(directory.getChildFile("band-limit-capped.png")).isEmpty() && band.settings().highCutHz == 20000);
        band.setParameterPlain("lowCutEnabled", 1); band.setParameterPlain("lowCutHz", 5000); band.setParameterPlain("highCutHz", 3000);
        check("band limit crossed target panel renders without silently exchanging cutoffs", native
            && native->screenshot(directory.getChildFile("band-limit-crossed.png")).isEmpty()
            && band.settings().lowCutHz == 5000 && band.settings().highCutHz == 3000);
        if (native)
        {
            bool distinct = true;
            for (const int target : {20, 20000, 1000})
            {
                band.setParameterPlain("lowCutHz", target);
                band.setParameterPlain("highCutHz", target);
                const auto pair = native->handles(native->response());
                distinct &= pair[0].point == pair[1].point && !pair[0].label.intersects(pair[1].label);
                for (int i = 0; i < 2; ++i)
                    distinct &= native->display().contains(pair[i].label)
                        && int(native->plot().getY()) > pair[i].label.getBottom()
                        && native->hit(pair[i].label.getCentre().toFloat(), pair) == i;
            }
            check("coincident cuts keep both drag handles separate at either edge and in the centre", distinct
                && native->screenshot(directory.getChildFile("band-limit-coincident.png")).isEmpty());
            const auto grab = native->handles(native->response())[1].label.getCentre().toFloat();
            const auto event = [&](juce::Point<float> point, bool moved, int clicks = 1)
            {
                const auto now = juce::Time::getCurrentTime();
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
                    juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0, native, native,
                    now, grab, now, clicks, moved);
            };
            native->mouseDown(event(grab, false));
            native->mouseDrag(event(grab.translated(0, 14), true));
            check("grabbing a displaced label does not jump to its screen position", band.settings().highCutHz == 1000);
            native->mouseDrag(event(grab.translated(19, 0), true));
            check("high cut label moves only high cut before release", band.settings().highCutHz > 1000
                && band.settings().lowCutHz == 1000 && band.settings().highCutEnabled && band.settings().lowCutEnabled);
            native->mouseUp(event(grab.translated(19, 0), true));
            native->mouseDoubleClick(event(native->handles(native->response())[1].label.getCentre().toFloat(), false, 2));
            const auto edge = native->handles(native->response())[1].label.getCentre().toFloat();
            native->mouseDown(event(edge, false));
            native->mouseDrag(event(edge.translated(0, -8), true));
            native->mouseUp(event(edge.translated(0, -8), true));
            check("label reset and vertical motion preserve the high cut target above the rate cap",
                band.settings().highCutHz == 20000 && band.settings().lowCutHz == 1000);
        }
        band.releaseResources();
    }
    {
        PluginLibrary library;
        for (const auto* builtinId : {"spectral-resonance", "parametric-eq", "crossfeed", "channel-alignment", "precision-alignment"})
        {
            auto slot = library.builtin(builtinId); auto& effect = *slot->processor;
            std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
            juce::RangedAudioParameter* parameter = nullptr; juce::Slider* slider = nullptr;
            for (auto* candidate : effect.getParameters())
                if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(candidate))
                    if (auto* control = dynamic_cast<juce::Slider*>(findControl(*editor, ranged->getParameterID())))
                    { parameter = ranged; slider = control; break; }
            const float before = parameter ? parameter->getValue() : 0;
            // EQ preamp starts at its legal maximum (0 dB); exercise the arrow
            // toward available range instead of demanding an out-of-range gain.
            const bool decrease = before >= 1;
            const bool keyAccepted = slider && slider->keyPressed(juce::KeyPress(decrease ? juce::KeyPress::leftKey : juce::KeyPress::rightKey));
            check(juce::String(builtinId) + " actual knob is keyboard reachable and arrow updates attached processor", slider
                && slider->getWantsKeyboardFocus() && keyAccepted && parameter
                && (decrease ? parameter->getValue() < before : parameter->getValue() > before)
                && std::abs(slider->getValue() - parameter->convertFrom0to1(parameter->getValue())) < .0001);
            if (parameter) parameter->setValueNotifyingHost(before);
            effect.editorBeingDeleted(editor.get()); editor.reset();
        }
    }
    {
        PluginLibrary library;
        auto graph=std::make_unique<ProcessGraph>();
        auto slot=library.builtin("precision-alignment");
        auto* effect=slot?dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get()):nullptr;
        if(slot)graph->master.slots.push_back(std::move(slot));
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect?effect->createEditorAndMakeActive():nullptr);
        auto* native=dynamic_cast<ChannelAlignmentEditor*>(editor.get());
        const bool edited=native && enterText(*native,"leftDelayMs","0.010ms")
            && enterText(*native,"rightDelayMs","0.011ms");
        auto* knob=native?dynamic_cast<juce::Slider*>(findControl(*native,"leftDelayMs")):nullptr;
        if(knob)knob->setValue(.012,juce::sendNotificationSync);
        check("precision native knob updates fractional target before release and retains double-click default",edited && knob
            && effect->settings().leftDelayMs==.012f && effect->settings().rightDelayMs==.011f
            && knob->isDoubleClickReturnEnabled() && knob->getDoubleClickReturnValue()==0);
        if(knob)knob->setValue(.010,juce::sendNotificationSync);
        const bool prepared=graph->prepare(48000,256).isEmpty();
        check("precision native faceplate shows fractional target and separately accounts for common64",prepared && effect
            && effect->getLatencySamples()==64 && graph->pdcLatency==64 && native
            && native->screenshot(directory.getChildFile("precision-alignment.png")).isEmpty());
        check("precision timing controls and both delay tracks fit the narrow drawer without changing PDC",
            native && compactOutput(*native, "precision-alignment", {704, 390}) && graph->pdcLatency == 64);
        if(editor)effect->editorBeingDeleted(editor.get());
        editor.reset();graph->stop();
    }
    {
        PluginLibrary library; ProcessGraph graph;
        auto slot = library.builtin("channel-alignment");
        auto* effect = dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get());
        graph.master.slots.push_back(std::move(slot));
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect ? effect->createEditorAndMakeActive() : nullptr);
        auto* native = dynamic_cast<ChannelAlignmentEditor*>(editor.get());
        check("channel calibration registry opens dedicated native stereo controls", effect && native);
        const bool entered = native && enterText(*native, "leftGainDb", "-6dB") && enterText(*native, "leftDelayMs", "1ms");
        check("native calibration text changes actual independent gain and delay", entered
            && std::abs(effect->settings().leftGainDb + 6) < 1e-5f && effect->settings().leftDelayMs == 1
            && effect->settings().rightGainDb == 0 && effect->settings().rightDelayMs == 0);
        auto* polarity = native ? dynamic_cast<juce::ToggleButton*>(findControl(*native, "rightInvert")) : nullptr;
        if (polarity) polarity->setToggleState(true, juce::sendNotificationSync);
        check("native right polarity control does not alter left channel", polarity && effect->settings().rightInvert && !effect->settings().leftInvert);
        juce::MemoryBlock before, after;
        if (effect) effect->getStateInformation(before);
        const bool rejected = native && enterText(*native, "leftDelayMs", "21ms") && enterText(*native, "leftGainDb", "bad");
        if (effect) effect->getStateInformation(after);
        check("invalid native calibration text retains exact saved state", rejected && before == after && before.getSize() != 0);
        if (effect) effect->prepareToPlay(48000, 256);
        check("native calibration view renders real 48-frame target", native && native->screenshot(directory.getChildFile("channel-alignment.png")).isEmpty());
        check("stereo trim, polarity and both timing tracks fit the narrow drawer without retuning",
            native && compactOutput(*native, "channel-alignment", {704, 390}));
        if (effect) effect->releaseResources();
        juce::String error; const auto session = graph.session(&error); ProcessGraph restored;
        check("calibration state survives actual master session restore", effect && error.isEmpty()
            && restored.loadSession(session, library).isEmpty() && restored.master.slots.size() == 1
            && restored.master.slots[0]->processor && juce::JSON::toString(restored.session()) == juce::JSON::toString(session));
        const bool prepared = restored.prepare(48000, 256).isEmpty();
        check("calibration graph preserves full finite delay history without cancelling intended timing", prepared
            && restored.preparedInputHistory().kind == PreparedInputHistory::Kind::finite
            && restored.preparedInputHistory().warmupCoverageSamples == 960 && restored.pdcLatency == 0);
        restored.release();
        auto damaged = session.clone(); juce::MemoryBlock invalid; invalid.setSize(4, true);
        damaged["master"]["slots"][0].getDynamicObject()->setProperty("state", invalid.toBase64Encoding());
        ProcessGraph missing;
        check("damaged calibration state stays missing with original bytes retained", missing.loadSession(damaged, library).isEmpty()
            && missing.hasMissing() && missing.session()["master"]["slots"][0]["state"].toString() == invalid.toBase64Encoding());
        auto* reset = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "alignmentNeutral")) : nullptr;
        if (reset) reset->onClick();
        check("native calibration neutral restores both channels without device changes", reset
            && effect->settings() == ChannelAlignmentSettings{} && !graph.running);
        editor.reset();
    }
    {
        PluginLibrary shelfLibrary;
        // Observe what JUCE is asked to repair. Forced screenshots alone hide
        // both missing invalidations and an unchanged panel repainting at 15 Hz.
        struct ShelfDamage final : juce::CachedComponentImage
        {
            juce::Rectangle<int> screen, frequency, status;
            int plots = 0, corners = 0, transitions = 0, full = 0, children = 0;
            void clear() { plots = corners = transitions = full = children = 0; }
            bool invalidateAll() override { ++full; return false; }
            bool invalidate(const juce::Rectangle<int>& area) override
            {
                if (area == screen) ++plots;
                else if (area == frequency) ++corners;
                else if (area == status) ++transitions;
                else if (area.intersects(screen) || area.intersects(frequency) || area.intersects(status)) ++full;
                else ++children;
                return false;
            }
            void paint(juce::Graphics&) override {}
            void releaseResources() override {}
        };
        const auto watchShelf = [](BuiltinEditor& face)
        {
            face.setVisible(true);
            auto* damage = new ShelfDamage();
            damage->screen = face.shelfResponseBounds();
            damage->frequency = face.shelfCornerBounds().expanded(1);
            damage->status = face.shelfTransitionBounds().expanded(1);
            face.setCachedComponentImage(damage);
            damage->clear();
            return damage;
        };
        const auto exposeShelf = [](BuiltinEditor& face, juce::Rectangle<int> clip)
        {
            juce::Image frame(juce::Image::ARGB, face.getWidth(), face.getHeight(), true);
            juce::Graphics g(frame); g.reduceClipRegion(clip); face.paint(g);
        };
        for (const auto* id : {"low-q-shelf","high-q-shelf"})
        {
            ProcessGraph shelfGraph;shelfGraph.protection=false;
            shelfGraph.master.slots.push_back(shelfLibrary.builtin(id));
            auto* shelf=dynamic_cast<QShelfProcessor*>(shelfGraph.master.slots[0]->processor.get());
            std::unique_ptr<juce::AudioProcessorEditor> shelfEditor(shelf->createEditorAndMakeActive());
            check(juce::String(id)+" has native metal Q controls",dynamic_cast<BuiltinEditor*>(shelfEditor.get())!=nullptr
                && findControl(*shelfEditor,"shelfQ") && findControl(*shelfEditor,"frequencyHz"));
            auto* shelfGain=dynamic_cast<MeteredSlider*>(findControl(*shelfEditor,"gainDb"));
            check(juce::String(id)+" gain knob exposes output peak ring without tagging shelf Q",shelfGain
                && bool(shelfGain->getProperties()["auraSignalMeter"]) && !bool(findControl(*shelfEditor,"shelfQ")->getProperties()["auraSignalMeter"]));
            auto* native = dynamic_cast<BuiltinEditor*>(shelfEditor.get());
            auto* damage = native ? watchShelf(*native) : nullptr;
            check(juce::String(id)+" actual native Hz gain Q commits",enterText(*shelfEditor,"frequencyHz","1kHz")
                && enterText(*shelfEditor,"gainDb","+6dB") && enterText(*shelfEditor,"shelfQ","1.5 Q")
                && shelf->settings().frequencyHz==1000 && std::abs(shelf->settings().gainDb-6)<1e-4 && std::abs(shelf->settings().q-1.5)<1e-4);
            if (native && damage)
            {
                check(juce::String(id)+" typed edits refresh the target immediately while the preview corner stays unavailable",
                    damage->plots == 3 && !damage->corners && !damage->transitions && !damage->full);
                damage->clear();
                for (int i = 0; i < 30; ++i) native->timerCallback();
                check(juce::String(id)+" 30 idle observations request no paint",
                    !damage->plots && !damage->corners && !damage->transitions && !damage->full && !damage->children);
                const auto down=native->shelfPoint(); const auto now=juce::Time::getCurrentTime();
                const auto event=[&](juce::Point<float> point,bool dragged,int clicks=1)
                {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,
                    juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,native,native,now,down,now,clicks,dragged);};
                native->mouseDown(event(down,false));native->mouseDrag(event(down.translated(35,-3),true));
                check(juce::String(id)+" curve point changes real parameters before release and preserves Q",
                    shelf->settings().frequencyHz>1000 && shelf->settings().gainDb>6 && shelf->settings().q==1.5f);
                native->mouseUp(event(down.translated(35,-3),true));
                native->mouseDoubleClick(event(native->shelfPoint(),false,2));
                check(juce::String(id)+" curve point double click returns gain to zero",shelf->settings().gainDb==0 && shelf->settings().q==1.5f);
                check(juce::String(id)+" drag and reset each damage the target once without a full paint",
                    damage->plots == 2 && !damage->corners && !damage->transitions && !damage->full);
                enterText(*native,"frequencyHz","1kHz");enterText(*native,"gainDb","+6dB");
                damage->clear();
                shelf->prepareToPlay(44100, 256);
                exposeShelf(*native, damage->screen.withWidth(24));
                exposeShelf(*native, damage->frequency.withWidth(24));
                shelf->releaseResources();
                native->timerCallback(); native->timerCallback();
                check(juce::String(id)+" a rate change exposed then released between polls repairs both affected regions once",
                    native->cachedShelfResponse && native->cachedShelfResponse->preparedRate == 44100
                    && damage->plots == 1 && damage->corners == 1 && !damage->transitions && !damage->full);
                exposeShelf(*native, damage->screen);
                damage->clear();
            }
            juce::String captureError;const auto shelfSaved=shelfGraph.session(&captureError);
            check(juce::String(id)+" prepares real native provider with zero PDC",captureError.isEmpty()
                && shelfGraph.prepare(48000,256).isEmpty() && shelf->isPrepared() && shelfGraph.pdcLatency==0);
            std::array<float,256> inL{},inR{},outL{},outR{};inL[0]=.01f;inR[0]=-.02f;
            const float* input[]{inL.data(),inR.data()};float* output[]{outL.data(),outR.data()};
            shelfGraph.process(input,2,output,2,256);bool shelfPcm=true;double shelfDifference=0;
            for(size_t frame=0;frame<256;++frame){shelfPcm &= std::isfinite(outL[frame]) && std::isfinite(outR[frame])
                && std::abs(outR[frame]+2*outL[frame])<1e-6;shelfDifference+=std::abs(outL[frame]-inL[frame]);}
            check(juce::String(id)+" actual stereo graph filters rather than unity",shelfPcm && shelfDifference>1e-4);
            if (native && damage && shelfGain)
            {
                // Use the actual gain control's entire clip, a superset of its
                // ring damage, without opening a desktop peer in these checks.
                const auto ring = native->getLocalArea(shelfGain, shelfGain->getLocalBounds());
                exposeShelf(*native, ring);
                native->timerCallback(); native->timerCallback();
                check(juce::String(id)+" a meter paint cannot consume preview-to-prepared 48k damage or rebuild the target",
                    !ring.isEmpty() && !ring.intersects(damage->screen) && native->cachedShelfResponse
                    && native->cachedShelfResponse->preparedRate == 0 && damage->plots == 1 && damage->corners == 1
                    && !damage->transitions && !damage->full);
                exposeShelf(*native, damage->screen);
                const auto previous = native->shelfCurve;
                damage->clear();
                shelf->setParameterPlain("shelfQ", 2.f);
                exposeShelf(*native, ring);
                const bool deferred = native->cachedShelfResponse && native->cachedShelfResponse->settings.q == 1.5f
                    && damage->plots == 1 && !damage->corners && !damage->transitions && !damage->full;
                exposeShelf(*native, damage->screen);
                native->timerCallback();
                check(juce::String(id)+" host Q updates the prepared target once and only inside its clip",
                    deferred && native->cachedShelfResponse && native->cachedShelfResponse->settings == shelf->settings()
                    && native->shelfCurveValid && native->shelfCurve != previous && damage->plots == 1 && !damage->full);
                shelf->setParameterPlain("shelfQ", 1.5f);
            }
            if (native) native->setCachedComponentImage(nullptr);
            check(juce::String(id)+" actual native shelf screenshot",static_cast<BuiltinEditor*>(shelfEditor.get())->screenshot(directory.getChildFile(juce::String(id)+".png")).isEmpty());
            shelfGraph.stop();ProcessGraph shelfRecalled;
            check(juce::String(id)+" exact state recalls as native provider",shelfRecalled.loadSession(shelfSaved,shelfLibrary).isEmpty()
                && dynamic_cast<QShelfProcessor*>(shelfRecalled.master.slots[0]->processor.get())!=nullptr
                && shelfRecalled.session()["master"]["slots"][0]["state"]==shelfSaved["master"]["slots"][0]["state"]);
            auto wrongFamily=shelfSaved.clone();auto& shelfRecord=wrongFamily["master"]["slots"].getArray()->getReference(0);
            const auto opposite=shelfLibrary.builtin(juce::String(id)=="low-q-shelf"?"high-q-shelf":"low-q-shelf");
            juce::MemoryBlock oppositeState;opposite->processor->getStateInformation(oppositeState);
            shelfRecord.getDynamicObject()->setProperty("state",oppositeState.toBase64Encoding());ProcessGraph rejectedShelf;
            check(juce::String(id)+" wrong shelf family retained missing without partial adoption",rejectedShelf.loadSession(wrongFamily,shelfLibrary).isEmpty()
                && !rejectedShelf.master.slots[0]->processor && rejectedShelf.master.slots[0]->error.contains("restore failed"));
            check(juce::String(id)+" response preview renders without audio preparation",static_cast<BuiltinEditor*>(shelfEditor.get())->screenshot(directory.getChildFile(juce::String(id)+"-preview.png")).isEmpty());
            shelf->setParameterPlain("frequencyHz",20000);shelf->setParameterPlain("gainDb",12);shelf->setParameterPlain("shelfQ",8);
            check(juce::String(id)+" high Q corner response renders at 44.1k native rate",shelfGraph.prepare(44100,256).isEmpty()
                && static_cast<BuiltinEditor*>(shelfEditor.get())->screenshot(directory.getChildFile(juce::String(id)+"-edge.png")).isEmpty());
            shelfGraph.stop();
        }
        auto machine = shelfLibrary.builtin("low-q-shelf-linear-short");
        auto* shelf = machine ? dynamic_cast<QShelfProcessor*>(machine->processor.get()) : nullptr;
        if (shelf)
        {
            shelf->prepareToPlay(48000, 256);
            std::unique_ptr<juce::AudioProcessorEditor> editor(shelf->createEditorAndMakeActive());
            auto* face = dynamic_cast<BuiltinEditor*>(editor.get());
            auto* recover = face ? dynamic_cast<juce::TextButton*>(findControl(*face, "restoreShelfTuning")) : nullptr;
            auto* damage = face ? watchShelf(*face) : nullptr;
            const auto applied = shelf->settings();
            const auto latency = shelf->getLatencySamples();
            const bool hiddenInitially = recover && !recover->isVisible();
            const QShelfSettings rejected{false, 20, 12, 8};
            std::array<uint8_t, QShelfKernel::stateSize> state{};
            if (QShelfKernel::encodeState(rejected, state)) shelf->setStateInformation(state.data(), int(state.size()));
            juce::AudioBuffer<float> signal(2, 256); juce::MidiBuffer midi;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool pcmUnchanged = true;
            int samples = 0;
            do
            {
                for (int ch = 0; ch < 2; ++ch)
                    for (int n = 0; n < 256; ++n) signal.setSample(ch, n, ch ? -.25f : .125f);
                shelf->processBlock(signal, midi);
                if (samples >= latency + 256)
                    pcmUnchanged &= std::abs(signal.getSample(0, 255) - .125f) < 1e-6f
                        && std::abs(signal.getSample(1, 255) + .25f) < 1e-6f;
                samples += 256;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while ((shelf->linearEditPending() || samples < latency + 512) && std::chrono::steady_clock::now() < until);
            if (face) face->timerCallback();
            juce::MemoryBlock refused;
            shelf->getStateInformation(refused);
            check("short Q shelf native panel exposes recovery only after a failed live reconfiguration", hiddenInitially
                && recover->isVisible() && recover->isEnabled() && shelf->settings() == rejected && refused.getSize() == 0
                && shelf->linearError().contains("0.10 dB") && pcmUnchanged);
            check("short Q shelf failure updates the local FIR readout and target", damage && damage->transitions > 0
                && damage->plots > 0 && damage->corners > 0 && !damage->full
                && face->observedShelfTransition && face->observedShelfTransition->unapplied);
            if (face && damage)
            {
                damage->clear();
                for (int i = 0; i < 30; ++i) face->timerCallback();
                check("short Q shelf stable rejection keeps recovery visible without repeated paint",
                    recover && recover->isVisible() && recover->isEnabled() && !damage->full && !damage->plots
                    && !damage->corners && !damage->transitions && !damage->children);
                damage->clear();
            }
            if (recover && recover->isEnabled()) recover->onClick();
            if (face) face->timerCallback();
            juce::MemoryBlock restored;
            shelf->getStateInformation(restored);
            QShelfSettings saved;
            check("short Q shelf recover restores saveable controls without replacing the sounding FIR", recover && !recover->isVisible()
                && shelf->settings() == applied && shelf->linearRequestedIsAudible() && shelf->getLatencySamples() == latency
                && QShelfKernel::decodeState(restored.getData(), restored.getSize(), saved) && saved == applied);
            check("short Q shelf recovery refreshes both readouts and the restored response without full damage",
                damage && !damage->full && damage->plots > 0 && damage->corners > 0 && damage->transitions > 0
                && face->observedShelfResponse && face->observedShelfResponse->settings == applied
                && face->observedShelfTransition && !face->observedShelfTransition->unapplied);
            if (face) face->setCachedComponentImage(nullptr);
        }
        else check("short Q shelf provider opens for live recovery", false);
    }
    {
        PluginLibrary library;auto slot=library.builtin("stereo-field");
        auto* field=slot?dynamic_cast<StereoFieldProcessor*>(slot->processor.get()):nullptr;
        check("registry provides real stereo field processor",field!=nullptr);
        if(field){
            std::unique_ptr<juce::AudioProcessorEditor> editor(field->createEditor());
            auto* mono=dynamic_cast<juce::Button*>(findControl(*editor,"fieldMono"));
            auto* stereo=dynamic_cast<juce::Button*>(findControl(*editor,"fieldStereo"));
            auto* swap=dynamic_cast<juce::Button*>(findControl(*editor,"swapChannels"));
            auto* width=dynamic_cast<juce::Slider*>(findControl(*editor,"widthPercent"));
            check("stereo field uses native controls with strict percent text",dynamic_cast<BuiltinEditor*>(editor.get())&&mono&&stereo&&width
                && width->getValueFromText("150 %")==150 && width->getValueFromText("201 %")==width->getValue());
            auto* fieldTrim=dynamic_cast<MeteredSlider*>(findControl(*editor,"gainDb"));
            check("stereo field output trim exposes a real signal ring without marking the width control",fieldTrim
                && bool(fieldTrim->getProperties()["auraSignalMeter"]) && width && !bool(width->getProperties()["auraSignalMeter"]));
            editor->addToDesktop(0);editor->setVisible(true);
            if (width)
            {
                width->showTextBox();
                juce::Label* label = nullptr;
                for (auto* child : width->getChildren()) if (auto* item = dynamic_cast<juce::Label*>(child)) label = item;
                juce::Component::SafePointer<juce::TextEditor> text(label ? label->getCurrentTextEditor() : nullptr);
                if (text) text->setText("37.2", false);
                const auto initial = editor->getLocalBounds();
                const bool resized = NativeEditorViewport::fitOwnedEditor(*editor, {668, 364}, 12);
                check("narrowing the stereo window retains the live width editor without applying the draft",
                    resized && text && text->getText() == "37.2" && label && label->getCurrentTextEditor() == text.getComponent()
                    && field->settings().widthPercent == 100);
                width->hideTextBox(true);
                editor->setSize(initial.getWidth(), initial.getHeight());
            }
            hifi::bindSignalMeters(*editor,[]{return .25f;});
            check("stereo field nested output ring receives bound real amplitude",fieldTrim && fieldTrim->signalAvailable()
                && std::abs(fieldTrim->signalDb()+12.0412f)<.001f);
            if(fieldTrim)fieldTrim->clearSignalSource();
            check("stereo field ring clears its source without a parameter write",fieldTrim && !fieldTrim->signalAvailable()
                && value(*field,"gainDb")==0);
            editor->setVisible(false);editor->removeFromDesktop();
            field->setParameterPlain("gainDb",-3);if(mono&&mono->onClick)mono->onClick();
            field->prepareToPlay(48000,256);juce::AudioBuffer<float> audio(2,256);juce::MidiBuffer midi;
            for(int n=0;n<256;++n){audio.setSample(0,n,.4f);audio.setSample(1,n,-.2f);}field->processBlock(audio,midi);
            check("native MONO button drives actual average with retained output trim",field->settings().widthPercent==0&&field->settings().gainDb==-3
                && std::abs(audio.getSample(0,0)-.1*std::pow(10.,-3./20.))<1e-6&&audio.getSample(0,0)==audio.getSample(1,0)&&field->getLatencySamples()==0);
            check("mono action lights just the matching width key", mono && mono->getToggleState()
                && stereo && !stereo->getToggleState());
            if(stereo&&stereo->onClick)stereo->onClick();
            check("native STEREO button restores width without discarding trim",field->settings().widthPercent==100&&field->settings().gainDb==-3);
            check("stereo action restores the original width lamp", mono && !mono->getToggleState()
                && stereo && stereo->getToggleState());
            field->setParameterPlain("widthPercent",200);
            auto* nativeField = static_cast<BuiltinEditor*>(editor.get());
            check("left/right control is visible, starts unlatched and is reachable",swap&&swap->isVisible()
                && swap->getWantsKeyboardFocus()&&!swap->getToggleState()&&!swap->getBounds().isEmpty());
            if(swap)swap->setToggleState(true,juce::sendNotificationSync);
            check("native left/right control changes the real parameter",field->settings().swapChannels);
            const auto fieldProfile = directory.getChildFile("stereo-field-profile.stf");
            juce::MemoryBlock fieldBytes;
            check("stereo field exports exact STF2 without touching prepared audio", nativeField->saveStereoProfile(fieldProfile).isEmpty()
                && fieldProfile.loadFileAsData(fieldBytes) && fieldBytes.getSize()==12
                && std::memcmp(fieldBytes.getData(), "STF2", 4)==0 && field->isPrepared() && field->settings().swapChannels);
            field->setParameterPlain("widthPercent",100); field->setParameterPlain("gainDb",-6);
            field->setParameterPlain("swapChannels",0);
            check("stereo field restores width, trim and order through live targets", nativeField->loadStereoProfile(fieldProfile).isEmpty()
                && field->settings().widthPercent==200 && field->settings().gainDb==-3 && field->isPrepared() && field->settings().swapChannels);
            check("latched sound channel switch renders",nativeField->screenshot(directory.getChildFile("stereo-field-swapped.png")).isEmpty());
            if(swap)swap->setToggleState(false,juce::sendNotificationSync);
            check("native left/right control restores normal order",!field->settings().swapChannels);
            const auto legacyProfile = directory.getChildFile("stereo-field-normal.stf");
            juce::MemoryBlock legacyBytes;
            const bool wroteLegacy = nativeField->saveStereoProfile(legacyProfile).isEmpty() && legacyProfile.loadFileAsData(legacyBytes)
                && legacyBytes.getSize()==12 && std::memcmp(legacyBytes.getData(), "STF1", 4)==0;
            field->setParameterPlain("swapChannels",1);
            check("normal-order export remains STF1 and loading it restores normal order",
                wroteLegacy && nativeField->loadStereoProfile(legacyProfile).isEmpty() && !field->settings().swapChannels);
            const auto brokenProfile = directory.getChildFile("stereo-field-extra.stf");
            fieldBytes.append("x",1);
            brokenProfile.replaceWithData(fieldBytes.getData(),fieldBytes.getSize());
            check("stereo field rejects extra profile bytes without changing live targets", nativeField->loadStereoProfile(brokenProfile).isNotEmpty()
                && field->settings().widthPercent==200 && field->settings().gainDb==-3 && field->isPrepared());
            check("stereo width and automatic headroom panel renders",static_cast<BuiltinEditor*>(editor.get())->screenshot(directory.getChildFile("stereo-field.png")).isEmpty());
            field->prepareToPlay(48000,256);
            for(int block=0;block<57;++block){
                for(int n=0;n<256;++n){audio.setSample(0,n,.4f);audio.setSample(1,n,-.2f);}
                field->processBlock(audio,midi);
            }
            StereoObservation observed;
            check("native stereo panel reads actual complete output window",field->readOutputObservation(observed)
                &&observed.frames==14400&&observed.validCorrelation&&std::abs(observed.correlation+1)<1e-10
                &&observed.leftRms>observed.rightRms);
            check("native stereo correlation and RMS render actual negative output",static_cast<BuiltinEditor*>(editor.get())->screenshot(directory.getChildFile("stereo-field-negative.png")).isEmpty());
            check("stereo keys and meters fit a shallow window without changing the processor",
                compactOutput(*nativeField, "stereo-field-negative"));
            if(mono&&mono->onClick)mono->onClick();field->prepareToPlay(48000,256);
            for(int block=0;block<57;++block){
                for(int n=0;n<256;++n){audio.setSample(0,n,.4f);audio.setSample(1,n,-.2f);}
                field->processBlock(audio,midi);
            }
            check("native MONO observation confirms processed matching channels",field->readOutputObservation(observed)
                &&observed.validCorrelation&&std::abs(observed.correlation-1)<1e-10&&observed.leftRms==observed.rightRms);
            check("native stereo meter renders measured mono output",static_cast<BuiltinEditor*>(editor.get())->screenshot(directory.getChildFile("stereo-field-mono.png")).isEmpty());
            field->reset();audio.clear();for(int block=0;block<57;++block)field->processBlock(audio,midi);
            check("native silent stereo observation never reports zero correlation",field->readOutputObservation(observed)
                &&observed.validSignal&&!observed.validCorrelation&&observed.leftRms==0&&observed.rightRms==0);
            check("native stereo meter renders silence with undefined correlation",static_cast<BuiltinEditor*>(editor.get())->screenshot(directory.getChildFile("stereo-field-silent.png")).isEmpty());
            field->releaseResources();
        }
    }
    {
        PluginLibrary library; auto slot=library.builtin("spectral-resonance-bass");
        auto* actual=slot?dynamic_cast<SpectralProcessor*>(slot->processor.get()):nullptr;
        check("Bass catalog creates the actual immutable Bass machine",actual && actual->mode()==SpectralProcessor::AnalysisMode::bassLong);
        if (actual)
        {
        ProcessGraph graph; graph.protection=false;graph.master.slots.push_back(std::move(slot));
        auto& bass=*actual;
        check("Bass actual graph prepares with its full PDC",graph.prepare(48000,256).isEmpty() && graph.pdcLatency==8192);
        std::unique_ptr<juce::AudioProcessorEditor> editor(bass.createEditorAndMakeActive());
        check("Bass opens its existing single hardware panel",editor
            && editor->getWidth() >= NativeEditorViewport::minimumOwnedEditorSize(*editor).x
            && findControl(*editor,"depth") && findControl(*editor,"highHz"));
        auto* depth=editor?dynamic_cast<juce::Slider*>(findControl(*editor,"depth")):nullptr;
        if(depth)depth->setValue(.5,juce::sendNotificationSync);
        juce::MemoryBlock saved;bass.getStateInformation(saved);
        check("Bass native controls retain unique machine state and fixed PDC",depth && saved.getSize()==56
            && bass.getLatencySamples()==8192 && bass.stateSaveSucceeded());
        if(auto* native=dynamic_cast<BuiltinEditor*>(editor.get()))
            check("Bass hardware panel renders actual rate and long delay",native->screenshot(directory.getChildFile("spectral-bass.png")).isEmpty());
        juce::String error;const auto session=graph.session(&error);
        ProcessGraph recalled;
        const auto reload=recalled.loadSession(session,library);
        auto* reloaded= !recalled.master.slots.empty()?dynamic_cast<SpectralProcessor*>(recalled.master.slots[0]->processor.get()):nullptr;
        check("Bass real graph save reload retains its independent provider",error.isEmpty() && reload.isEmpty()
            && reloaded && reloaded->mode()==SpectralProcessor::AnalysisMode::bassLong);
        bass.editorBeingDeleted(editor.get());editor.reset();graph.stop();
        }
    }
    {
        PluginLibrary limiterLibrary;
        auto limiterSlot = limiterLibrary.builtin("peak-limiter");
        auto* limiter = limiterSlot ? dynamic_cast<PeakLimiterProcessor*>(limiterSlot->processor.get()) : nullptr;
        std::unique_ptr<juce::AudioProcessorEditor> limiterEditor(limiter ? limiter->createEditorAndMakeActive() : nullptr);
        auto* ceilingControl = limiterEditor ? dynamic_cast<juce::Slider*>(findControl(*limiterEditor, "ceilingDb")) : nullptr;
        auto* releaseControl = limiterEditor ? dynamic_cast<juce::Slider*>(findControl(*limiterEditor, "releaseMs")) : nullptr;
        check("peak limiter exposes native ceiling and release knobs", limiter && ceilingControl && releaseControl);
        if (limiter && ceilingControl && releaseControl)
        {
            ceilingControl->setValue(-3, juce::sendNotificationSync); releaseControl->setValue(200, juce::sendNotificationSync);
            check("limiter native edits reach actual processor targets", std::abs(limiter->settings().ceilingDb+3)<1e-4
                && std::abs(limiter->settings().releaseMs-200)<1e-4);
            check("limiter native text rejects out-of-range and malformed values", ceilingControl->getValueFromText("+1 dB") == ceilingControl->getValue()
                && releaseControl->getValueFromText("0 ms") == releaseControl->getValue()
                && releaseControl->getValueFromText("NaN") == releaseControl->getValue());
            limiter->prepareToPlay(48000,256);
            juce::AudioBuffer<float> limiterAudio(2,256);juce::MidiBuffer limiterMidi;
            PeakLimiterKernel referenceLimiter; const bool referenceReady = referenceLimiter.prepare(limiter->settings(),48000);
            std::array<float,256> referenceLeft{},referenceRight{};
            bool linkedAudio = true, unchangedAudio = referenceReady; double maxOutput=0;
            for(int block=0;block<16;++block)
            {
                for(int frame=0;frame<256;++frame) {limiterAudio.setSample(0,frame,2);limiterAudio.setSample(1,frame,-1);}
                referenceLeft.fill(2);referenceRight.fill(-1);referenceLimiter.process(referenceLeft.data(),referenceRight.data(),256);
                limiter->processBlock(limiterAudio,limiterMidi);
                for(int frame=0;frame<256;++frame)
                {
                    linkedAudio &= std::abs(limiterAudio.getSample(0,frame)+2*limiterAudio.getSample(1,frame))<1e-6;
                    unchangedAudio &= limiterAudio.getSample(0,frame)==referenceLeft[size_t(frame)] && limiterAudio.getSample(1,frame)==referenceRight[size_t(frame)];
                    maxOutput=std::max(maxOutput,std::abs(double(limiterAudio.getSample(0,frame))));
                }
            }
            check("limiter native controls produce bounded linked PCM and real reduction", linkedAudio && maxOutput>.1
                && maxOutput<=std::pow(10.,-3./20.)+1e-6 && limiter->gainReductionDb()>6 && limiter->getLatencySamples()==144);
            check("output estimator observes actual limited PCM without changing PDC", limiter->hasOutputPeakObservation()
                && std::isfinite(limiter->estimatedOutputPeak()) && limiter->estimatedOutputPeak() >= maxOutput && limiter->getLatencySamples()==144);
            check("output-only peak meter preserves exact existing limiter PCM",unchangedAudio);
            auto* clearPeak = dynamic_cast<juce::Button*>(findControl(*limiterEditor, "peakHoldClear"));
            check("limiter exposes a visible peak-hold clear key", clearPeak && clearPeak->isVisible()
                && limiterEditor->getLocalBounds().contains(clearPeak->getBounds()));
            if (clearPeak)
            {
                const auto before = limiter->estimatedOutputPeak();
                clearPeak->onClick();
                juce::AudioBuffer<float> empty(2,0); limiter->processBlock(empty,limiterMidi);
                check("peak clear waits for PCM instead of changing a stopped display",limiter->peakHoldClearPending()
                    && limiter->estimatedOutputPeak()==before);
                bool continued = true;
                for(int block=0;block<8;++block)
                {
                    limiterAudio.clear(); referenceLeft.fill(0); referenceRight.fill(0);
                    referenceLimiter.process(referenceLeft.data(),referenceRight.data(),256);
                    limiter->processBlock(limiterAudio,limiterMidi);
                    for(int frame=0;frame<256;++frame)
                        continued &= limiterAudio.getSample(0,frame)==referenceLeft[size_t(frame)]
                            && limiterAudio.getSample(1,frame)==referenceRight[size_t(frame)];
                }
                // Clear again after the real lookahead/FIR tail has drained.
                clearPeak->onClick(); limiterAudio.clear(); limiter->processBlock(limiterAudio,limiterMidi);
                check("peak clear starts a fresh observation without resetting audio or PDC",continued
                    && !limiter->peakHoldClearPending() && limiter->hasOutputPeakObservation()
                    && limiter->estimatedOutputPeak()==0 && limiter->getLatencySamples()==144
                    && std::abs(limiter->settings().ceilingDb+3)<1e-4 && std::abs(limiter->settings().releaseMs-200)<1e-4);
                TruePeakMeter continuousMeter, clearedMeter;
                float impulse=1, silence=0;
                continuousMeter.process(&impulse,&silence,1); clearedMeter.process(&impulse,&silence,1); clearedMeter.clearHold();
                double tail=0; bool sameTail=true;
                for(int frame=0;frame<int(TruePeakMeter::historyFrames);++frame)
                {
                    const auto a=continuousMeter.process(&silence,&silence,1);
                    const auto b=clearedMeter.process(&silence,&silence,1);
                    sameTail &= a==b; tail=std::max(tail,b);
                }
                check("peak clear retains the interpolation tail across its boundary",sameTail && tail>.9);
            }
            juce::MemoryBlock limiterState;limiter->getStateInformation(limiterState);
            PeakLimiterProcessor recalledLimiter;recalledLimiter.setStateInformation(limiterState.getData(),int(limiterState.getSize()));
            check("limiter native targets save and restore ordinary provider state", limiter->stateSaveSucceeded()
                && recalledLimiter.stateWasAccepted() && recalledLimiter.settings()==limiter->settings());
            if (auto* nativeLimiter = dynamic_cast<BuiltinEditor*>(limiterEditor.get())) {
                const auto profile = directory.getChildFile("peak-limiter-profile.lmp");
                const auto originalSettings = limiter->settings();
                const int originalLatency = limiter->getLatencySamples();
                check("limiter exposes accessible native load and save controls", findControl(*limiterEditor, "limiterLoad") && findControl(*limiterEditor, "limiterSave"));
                juce::MemoryBlock bytes; PeakLimiterSettings decoded;
                check("limiter exports exact APO-compatible LMP1 from prepared instance", nativeLimiter->saveLimiterProfile(profile).isEmpty()
                    && profile.loadFileAsData(bytes) && bytes.getSize()==PeakLimiterKernel::stateSize
                    && PeakLimiterKernel::decodeState(bytes.getData(),bytes.getSize(),decoded) && decoded==originalSettings
                    && limiter->isPrepared() && limiter->getLatencySamples()==originalLatency);
                limiter->setParameterPlain("ceilingDb",-9);limiter->setParameterPlain("releaseMs",20);
                check("limiter loads both validated live targets without changing prepared delay", nativeLimiter->loadLimiterProfile(profile).isEmpty()
                    && limiter->settings()==originalSettings && limiter->isPrepared() && limiter->getLatencySamples()==originalLatency);
                bytes.append("x",1);const auto broken=directory.getChildFile("peak-limiter-extra.lmp");
                const bool brokenWritten=broken.replaceWithData(bytes.getData(),bytes.getSize());
                check("limiter rejects trailing data without changing live targets",brokenWritten && nativeLimiter->loadLimiterProfile(broken).isNotEmpty()
                    && limiter->settings()==originalSettings && limiter->getLatencySamples()==originalLatency);
                // Compare an existing delayed tail through a same-setting import;
                // a hidden reset would discard the remaining 144-frame signal.
                limiter->reset();PeakLimiterProcessor reference;reference.setParameterPlain("ceilingDb",originalSettings.ceilingDb);
                reference.setParameterPlain("releaseMs",originalSettings.releaseMs);reference.prepareToPlay(48000,256);
                juce::AudioBuffer<float> actual(2,64), expected(2,64);
                actual.clear();actual.setSample(0,63,.2f);actual.setSample(1,63,-.1f);expected.makeCopyOf(actual);
                limiter->processBlock(actual,limiterMidi);reference.processBlock(expected,limiterMidi);
                bool continuous=nativeLimiter->loadLimiterProfile(profile).isEmpty(), emerged=false;
                for(int block=0;block<4;++block){actual.clear();expected.clear();limiter->processBlock(actual,limiterMidi);reference.processBlock(expected,limiterMidi);
                    for(int ch=0;ch<2;++ch)for(int n=0;n<64;++n){continuous &= actual.getSample(ch,n)==expected.getSample(ch,n);emerged |= actual.getSample(ch,n)!=0;}}
                check("limiter profile load preserves active lookahead tail",continuous&&emerged);
                check("limiter native meter renders actual prepared PCM observation",nativeLimiter->screenshot(directory.getChildFile("peak-limiter.png")).isEmpty());
                check("peak hold and both limiter controls fit a shallow window without changing the processor",
                    compactOutput(*nativeLimiter, "peak-limiter"));
            }
            limiter->reset();
            check("limiter reset clears observed gain reduction and peak hold",limiter->gainReductionDb()==0
                && !limiter->hasOutputPeakObservation() && limiter->estimatedOutputPeak()==0);
            limiter->releaseResources();
        }
    }
    {
        ParametricEqProcessor eq; eq.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(eq.createEditorAndMakeActive());
        if(auto* panel=dynamic_cast<ParametricEqEditor*>(editor.get())) panel->detailView.onClick();
        check("native text commit 1kHz applies 1000Hz to actual EQ", enterText(*editor, "band3Hz", "1kHz")
            && value(eq, "band3Hz") == 1000);
        check("native text commit decimal k shorthand applies actual EQ frequency", enterText(*editor, "band3Hz", "1.25k")
            && value(eq, "band3Hz") == 1250);
        check("native text commit accepts spaced case insensitive Hz", enterText(*editor, "band3Hz", " +2400 HZ ")
            && value(eq, "band3Hz") == 2400);
        check("native text commit accepts complete scientific frequency", enterText(*editor, "band3Hz", "1.5e3Hz")
            && value(eq, "band3Hz") == 1500);
        check("native text units control actual EQ gain Q and preamp", enterText(*editor, "band3Gain", "-3.25dB")
            && enterText(*editor, "band3Q", "1.234 Q") && enterText(*editor, "preamp", "-4.5 DB")
            && std::abs(value(eq, "band3Gain") + 3.25f) < 1e-4f
            && std::abs(value(eq, "band3Q") - 1.234f) < 1e-4f && std::abs(value(eq, "preamp") + 4.5f) < 1e-4f);
        juce::MemoryBlock original; eq.getStateInformation(original);
        for (const auto* invalid : {"", "abc", "1knoise", "1,500", "nan", "inf", "1e999", "20001Hz", "-1Hz", "1kHzHz", "+-1", "1ms"})
        {
            const bool committed = enterText(*editor, "band3Hz", invalid);
            juce::MemoryBlock after; eq.getStateInformation(after);
            auto* frequency = dynamic_cast<juce::Slider*>(findControl(*editor, "band3Hz"));
            check(juce::String("invalid native text preserves exact EQ state: ") + invalid,
                committed && after == original && frequency && frequency->getValue() == 1500);
        }
        check("precise EQ text controls render readable units", dynamic_cast<ParametricEqEditor*>(editor.get())->screenshot(
            directory.getChildFile("eq-precise-text.png")).isEmpty());
    }
    {
        CrossfeedProcessor effect; effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        check("native crossfeed text controls actual Hz percent ms and dB", enterText(*editor, "cutoffHz", ".9kHz")
            && enterText(*editor, "feed", "25%") && enterText(*editor, "delayMs", ".357ms")
            && enterText(*editor, "trimDb", "-3.21dB") && value(effect, "cutoffHz") == 900
            && std::abs(value(effect, "feed") - 25) < 1e-4f
            && std::abs(value(effect, "delayMs") - .357f) < 1e-4f && std::abs(value(effect, "trimDb") + 3.21f) < 1e-4f);
        juce::MemoryBlock before, after; effect.getStateInformation(before);
        const bool entered = enterText(*editor, "delayMs", "50%"); effect.getStateInformation(after);
        check("wrong native unit preserves exact crossfeed state", entered && before == after);
        auto* delay = dynamic_cast<juce::Slider*>(findControl(*editor, "delayMs"));
        check("native crossfeed shows explicit milliseconds", delay && delay->getTextFromValue(delay->getValue()).endsWith(" ms"));
    }
    {
        ColorProcessor effect(4);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        check("native colour text commits actual signed dB and ratio", enterText(*editor, "drive", "+6.5dB")
            && enterText(*editor, "trim", "-5.75 DB") && enterText(*editor, "mix", ".5")
            && std::abs(value(effect, "drive") - 6.5f) < 1e-4f
            && std::abs(value(effect, "trim") + 5.75f) < 1e-4f && std::abs(value(effect, "mix") - .5f) < 1e-4f);
        juce::MemoryBlock before, after; effect.getStateInformation(before);
        const bool entered = enterText(*editor, "mix", "50%"); effect.getStateInformation(after);
        check("unitless native ratio rejects percent without changing exact colour state", entered && before == after);
    }
    {
        // Large inline DSP histories belong on the heap in this combined suite.
        auto effectOwner = std::make_unique<SpectralProcessor>();
        auto& effect = *effectOwner;
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        check("native spectral text controls actual frequency gain and time", enterText(*editor, "lowHz", "1.5k")
            && enterText(*editor, "highHz", "12kHz") && enterText(*editor, "maxCut", "6.5dB")
            && enterText(*editor, "attack", "12.25ms") && std::abs(value(effect, "lowHz") - 1500) < .01f
            && std::abs(value(effect, "highHz") - 12000) < .01f && std::abs(value(effect, "maxCut") - 6.5f) < 1e-4f
            && std::abs(value(effect, "attack") - 12.25f) < 1e-4f);
    }
    {
        CrossfeedProcessor crossfeed; crossfeed.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(crossfeed.createEditorAndMakeActive());
        auto* native = dynamic_cast<CrossfeedEditor*>(editor.get());
        auto* crossTrim=dynamic_cast<MeteredSlider*>(findControl(*editor,"trimDb"));
        auto* crossFeed=dynamic_cast<juce::Slider*>(findControl(*editor,"feed"));
        check("crossfeed output trim exposes a real signal ring without marking crossfeed amount",crossTrim
            && bool(crossTrim->getProperties()["auraSignalMeter"]) && crossFeed && !bool(crossFeed->getProperties()["auraSignalMeter"]));
        editor->addToDesktop(0); editor->setVisible(true);
        auto* details = dynamic_cast<juce::TextButton*>(findControl(*editor, "crossfeedDetails"));
        auto* example = dynamic_cast<juce::TextButton*>(findControl(*editor, "crossfeedExample"));
        const auto reaches = [&](juce::Component* control)
        {
            if (!control || !control->isShowing()) return false;
            const auto r = editor->getLocalArea(control, control->getLocalBounds());
            auto* hit = editor->getComponentAt(r.getCentre());
            return editor->getLocalBounds().contains(r) && hit && (hit == control || control->isParentOf(hit));
        };
        check("headphone space opens at neutral with one accessible blend dial and no file actions",
            native && reaches(crossFeed) && reaches(details) && reaches(example) && !reaches(crossTrim)
            && !reaches(findControl(*editor, "crossfeedLoad")) && crossfeed.settings() == CrossfeedSettings{}
            && native->screenshot(directory.getChildFile("crossfeed-compact.png")).isEmpty());
        if (example) example->onClick();
        auto* offKey = dynamic_cast<juce::Button*>(findControl(*editor, "crossfeedDirect"));
        auto* recallKey = dynamic_cast<juce::Button*>(findControl(*editor, "crossfeedRecall"));
        const auto blended = crossfeed.settings();
        const auto exampleWorks = blended.feed == 12 && blended.cutoffHz == 700 && blended.trimDb == 0
            && reaches(offKey) && !reaches(recallKey) && !reaches(example);
        if (offKey) offKey->onClick();
        const auto heldForRecall = crossfeed.settings().feed == 0 && reaches(recallKey) && !reaches(example) && !reaches(offKey);
        if (recallKey) recallKey->onClick();
        check("one comparison position tries a known amount and can turn off and restore only the blend",
            exampleWorks && heldForRecall && crossfeed.settings() == blended && reaches(offKey));
        if (details) details->onClick();
        check("precise controls replace the same face, leaving the signal and current parameter targets intact",
            reaches(crossFeed) && reaches(crossTrim) && reaches(findControl(*editor, "delayMs"))
            && reaches(findControl(*editor, "cutoffHz")) && reaches(findControl(*editor, "crossfeedLoad"))
            && reaches(findControl(*editor, "crossfeedSave")) && crossfeed.settings() == blended);
        hifi::bindSignalMeters(*editor,[]{return .5f;});
        check("crossfeed nested output ring receives bound real amplitude",crossTrim && crossTrim->signalAvailable()
            && std::abs(crossTrim->signalDb()+6.0206f)<.001f);
        if(crossTrim)crossTrim->clearSignalSource();
        check("crossfeed ring clears its source without a parameter write",crossTrim && !crossTrim->signalAvailable()
            && value(crossfeed,"trimDb")==0);
        editor->setVisible(false);editor->removeFromDesktop();
        check("crossfeed actual processor opens dedicated native panel", native != nullptr);
        if (native)
        {
            check("crossfeed four knobs edit actual parameters", edit(*native, "feed", 25) && edit(*native, "cutoffHz", 900)
                && edit(*native, "delayMs", .4) && edit(*native, "trimDb", -3)
                && std::abs(value(crossfeed, "feed") - 25) < 1e-4f && std::abs(value(crossfeed, "delayMs") - .4f) < 1e-4f);
            const auto settingsBeforeFold = crossfeed.settings();
            const auto outerSize = native->getLocalBounds();
            check("crossfeed transfer and file controls fit the original editor without increasing window height",
                details && details->getToggleState() && native->getHeight() == 468
                && native->screenshot(directory.getChildFile("crossfeed-response.png")).isEmpty());
            if (details) details->onClick();
            check("the single dial view returns without changing the editor or hiding the amount",
                native->getLocalBounds() == outerSize && crossfeed.settings() == settingsBeforeFold
                && native->screenshot(directory.getChildFile("crossfeed-front.png")).isEmpty());
            if (details) details->onClick();
            {
                const auto original = crossfeed.settings();
                auto* direct = dynamic_cast<juce::TextButton*>(findControl(*native, "crossfeedDirect"));
                auto* recall = dynamic_cast<juce::TextButton*>(findControl(*native, "crossfeedRecall"));
                auto* neutral = dynamic_cast<juce::TextButton*>(findControl(*native, "crossfeedNeutral"));
                check("one comparison action is shown beside reset for the current state", direct && recall && neutral
                    && direct->isVisible() && !recall->isVisible() && !direct->getBounds().intersects(neutral->getBounds())
                    && native->getLocalBounds().contains(direct->getBounds()) && !recall->isEnabled());
                if (direct && recall && neutral)
                {
                    direct->onClick(); const auto disabled = crossfeed.settings();
                    check("crossfeed off preserves lowpass delay and output attenuation", disabled.feed == 0 && disabled.cutoffHz == original.cutoffHz
                        && disabled.delayMs == original.delayMs && disabled.trimDb == original.trimDb && recall->isEnabled());
                    direct->onClick();
                    crossfeed.setParameterPlain("cutoffHz", 1100); crossfeed.setParameterPlain("delayMs", .6f); crossfeed.setParameterPlain("trimDb", -7);
                    recall->onClick(); const auto restored = crossfeed.settings();
                    check("repeated off cannot overwrite recall and return keeps current other controls", restored.feed == original.feed
                        && restored.cutoffHz == 1100 && restored.delayMs == .6f && restored.trimDb == -7 && !recall->isEnabled());
                    direct->onClick(); crossfeed.setParameterPlain("feed", 12); recall->onClick();
                    check("manual feed edit wins over delayed recall before timer", crossfeed.settings().feed == 12 && !recall->isEnabled());
                    direct->onClick(); crossfeed.setParameterPlain("feed", 10); crossfeed.setParameterPlain("feed", 0); recall->onClick();
                    check("manual feed roundtrip zero still invalidates old recall", crossfeed.settings().feed == 0 && !recall->isEnabled());
                    crossfeed.setParameterPlain("feed", 12); direct->onClick(); neutral->onClick(); recall->onClick();
                    check("neutral cancels recall even though feed remains zero", crossfeed.settings() == CrossfeedSettings{} && !recall->isEnabled());
                    crossfeed.setParameterPlain("feed", 19); direct->onClick();
                    const auto badProfile = directory.getChildFile("comparison-invalid.xfd"); badProfile.replaceWithText("invalid");
                    const auto rejected = native->loadProfile(badProfile); recall->onClick();
                    check("invalid profile preserves comparison return", rejected.isNotEmpty() && crossfeed.settings().feed == 19);
                    direct->onClick();
                    const auto zeroProfile = directory.getChildFile("comparison-direct.xfd");
                    const bool savedDirect = native->saveProfile(zeroProfile).isEmpty();
                    const auto loadedDirect = native->loadProfile(zeroProfile); recall->onClick();
                    check("valid zero-feed profile cancels old recall", savedDirect && loadedDirect.isEmpty() && crossfeed.settings().feed == 0 && !recall->isEnabled());
                    check("crossfeed direct comparison view renders", native->screenshot(directory.getChildFile("crossfeed-direct.png")).isEmpty());
                    direct->onClick();
                    check("already-zero off does not invent a return", crossfeed.settings().feed == 0 && !recall->isEnabled());
                }
                crossfeed.setParameterPlain("feed", original.feed); crossfeed.setParameterPlain("cutoffHz", original.cutoffHz);
                crossfeed.setParameterPlain("delayMs", original.delayMs); crossfeed.setParameterPlain("trimDb", original.trimDb);
                if (direct && recall)
                {
                    CrossfeedProcessor reference;
                    reference.setParameterPlain("feed", original.feed); reference.setParameterPlain("cutoffHz", original.cutoffHz);
                    reference.setParameterPlain("delayMs", original.delayMs); reference.setParameterPlain("trimDb", original.trimDb);
                    reference.prepareToPlay(48000, 256); crossfeed.prepareToPlay(48000, 256);
                    juce::AudioBuffer<float> actual(2,256), expected(2,256); juce::MidiBuffer midi; bool exact = true;
                    for (int block = 0; block < 8; ++block)
                    {
                        if (block == 2) { direct->onClick(); reference.setParameterPlain("feed", 0); }
                        if (block == 5) { recall->onClick(); reference.setParameterPlain("feed", original.feed); }
                        for (int channel = 0; channel < 2; ++channel) for (int n = 0; n < 256; ++n)
                        {
                            const float sample = block < 4 ? .2f * std::sin(float((block*256+n)*.071+channel)) : 0;
                            actual.setSample(channel,n,sample); expected.setSample(channel,n,sample);
                        }
                        crossfeed.processBlock(actual,midi); reference.processBlock(expected,midi);
                        for (int channel = 0; channel < 2; ++channel) for (int n = 0; n < 256; ++n)
                            exact &= actual.getSample(channel,n) == expected.getSample(channel,n);
                    }
                    check("crossfeed off return preserves live histories and matches real knob ramps sample for sample", exact && crossfeed.getLatencySamples() == 0);
                }
            }
            const auto profile = directory.getChildFile("desktop-crossfeed.xfd");
            juce::MemoryBlock authored, fileBytes, recalled;
            crossfeed.getStateInformation(authored);
            check("native crossfeed save writes exact desktop and APO XFD1 state", native->saveProfile(profile).isEmpty()
                && profile.loadFileAsData(fileBytes) && fileBytes == authored && fileBytes.getSize() == 20);
            crossfeed.setParameterPlain("feed", 0); crossfeed.setParameterPlain("trimDb", 0);
            const auto loaded = native->loadProfile(profile); crossfeed.getStateInformation(recalled);
            auto* feedKnob = dynamic_cast<juce::Slider*>(findControl(*native, "feed"));
            check("native crossfeed load recalls full tuple and attached controls", loaded.isEmpty() && recalled == authored
                && feedKnob && std::abs(feedKnob->getValue() - 25) < 1e-4);
            for (const auto* kind : {"short", "trailing", "version", "nan"})
            {
                auto invalid = authored;
                if (juce::String(kind) == "short") invalid.setSize(19);
                else if (juce::String(kind) == "trailing") invalid.append("x", 1);
                else if (juce::String(kind) == "version") static_cast<uint8_t*>(invalid.getData())[3] = '2';
                else
                {
                    auto* data = static_cast<uint8_t*>(invalid.getData());
                    data[4] = data[5] = 0; data[6] = 0xc0; data[7] = 0x7f;
                }
                const auto bad = directory.getChildFile(juce::String("crossfeed-") + kind + ".xfd");
                const bool written = bad.replaceWithData(invalid.getData(), invalid.getSize());
                const auto rejected = native->loadProfile(bad); crossfeed.getStateInformation(recalled);
                check(juce::String("native crossfeed bad file preserves full tuple: ") + kind,
                    written && rejected.isNotEmpty() && recalled == authored);
            }
            juce::MemoryBlock retainedProfile;
            check("native crossfeed directory save preserves existing profile", native->saveProfile(directory).isNotEmpty()
                && profile.loadFileAsData(retainedProfile) && retainedProfile == authored);
            check("crossfeed profile controls fit native chassis", findControl(*native, "crossfeedLoad")
                && findControl(*native, "crossfeedSave") && findControl(*native, "crossfeedSave")->isVisible()
                && findControl(*native, "crossfeedSave")->getBottom() < native->getHeight());
            {
                CrossfeedProcessor reference;
                reference.setStateInformation(authored.getData(), int(authored.getSize()));
                reference.prepareToPlay(48000, 256); crossfeed.prepareToPlay(48000, 256);
                juce::AudioBuffer<float> actual(2, 256), expected(2, 256); juce::MidiBuffer midi;
                bool exact = true;
                for (int block = 0; block < 8; ++block)
                {
                    if (block == 2)
                    {
                        crossfeed.setParameterPlain("feed", 0); reference.setParameterPlain("feed", 0);
                    }
                    if (block == 3)
                    {
                        exact &= native->loadProfile(profile).isEmpty();
                        reference.setParameterPlain("feed", 25); reference.setParameterPlain("cutoffHz", 900);
                        reference.setParameterPlain("delayMs", .4f); reference.setParameterPlain("trimDb", -3);
                    }
                    for (int channel = 0; channel < 2; ++channel)
                        for (int n = 0; n < 256; ++n)
                        {
                            const float sample = block < 3 ? .2f * std::sin(float((block * 256 + n) * .071 + channel)) : 0;
                            actual.setSample(channel, n, sample); expected.setSample(channel, n, sample);
                        }
                    crossfeed.processBlock(actual, midi); reference.processBlock(expected, midi);
                    for (int channel = 0; channel < 2; ++channel)
                        for (int n = 0; n < 256; ++n) exact &= actual.getSample(channel, n) == expected.getSample(channel, n);
                }
                check("native profile recall preserves live filter history and knob-equivalent ramps", exact
                    && crossfeed.getLatencySamples() == 0 && crossfeed.preparedSampleRate() == 48000);
            }
            auto* reset = dynamic_cast<juce::Button*>(findControl(*native, "crossfeedNeutral"));
            if (reset) reset->onClick();
            check("crossfeed neutral restores real feed and trim", reset && value(crossfeed, "feed") == 0 && value(crossfeed, "trimDb") == 0);
            check("crossfeed neutral view renders disabled cross path", native->screenshot(directory.getChildFile("crossfeed-neutral.png")).isEmpty());
            crossfeed.releaseResources();
            check("unprepared crossfeed response view renders marked 48k preview", native->screenshot(directory.getChildFile("crossfeed-unprepared.png")).isEmpty());
            if (details)
            {
                const auto beforeResize = crossfeed.settings();
                bool fits = true;
                for (const auto size : {juce::Point<int>(678,350), juce::Point<int>(940,418), juce::Point<int>(1220,566)})
                {
                    NativeEditorViewport::fitOwnedEditor(*native, size, 12);
                    fits &= native->getWidth() == size.x && native->getHeight() == size.y;
                    for (const char* id : {"feed", "cutoffHz", "delayMs", "trimDb", "crossfeedDetails", "crossfeedLoad", "crossfeedSave", "crossfeedNeutral"})
                    {
                        auto* key = findControl(*native, id);
                        fits &= key && native->getLocalBounds().contains(native->getLocalArea(key, key->getLocalBounds()));
                    }
                    if (size.x == 678) fits &= native->screenshot(directory.getChildFile("crossfeed-short.png")).isEmpty();
                    details->onClick();
                    fits &= native->getWidth() == size.x && native->getHeight() == size.y;
                    if (size.x == 678) fits &= native->screenshot(directory.getChildFile("crossfeed-short-front.png")).isEmpty();
                    details->onClick();
                }
                check("crossfeed resizes without scrolling or changing the target from a small laptop through a desktop",
                    fits && crossfeed.settings() == beforeResize);
            }
            crossfeed.editorBeingDeleted(editor.get()); editor.reset(); crossfeed.setParameterPlain("feed", 7);
            std::unique_ptr<juce::AudioProcessorEditor> reopened(crossfeed.createEditorAndMakeActive());
            auto* newRecall = reopened ? dynamic_cast<juce::TextButton*>(findControl(*reopened, "crossfeedRecall")) : nullptr;
            if (newRecall) newRecall->onClick();
            check("reopened crossfeed panel has no stale recall and old listener is detached", newRecall && !newRecall->isEnabled() && crossfeed.settings().feed == 7);
            if (reopened) crossfeed.editorBeingDeleted(reopened.get());
        }
    }
    {
        ParametricEqProcessor eq; eq.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(eq.createEditorAndMakeActive());
        auto* native = dynamic_cast<ParametricEqEditor*>(editor.get());
        check("parametric EQ actual processor uses dedicated native panel", native != nullptr);
        if (native)
        {
            {
                native->detailView.onClick();
                // Real panel actions and real processed PCM, not a second UI model.
                eq.setParameterPlain("band3Hz",1000); eq.setParameterPlain("band3Q",2);
                eq.setParameterPlain("band3Gain",-6); eq.setParameterPlain("preamp",-3);
                const auto authored = eq.settings();
                auto* compare = dynamic_cast<juce::TextButton*>(findControl(*native,"band3Compare"));
                bool fit = compare != nullptr;
                for (int band = 1; band <= 5; ++band)
                {
                    auto* c = findControl(*native,"band"+juce::String(band)+"Compare");
                    fit &= c && c->isVisible() && c->getParentComponent()->getLocalBounds().contains(c->getBounds());
                }
                check("EQ five per-band comparison switches fit real chassis",fit);
                if (compare)
                {
                    const auto measure = [&]()
                    {
                        juce::AudioBuffer<float> pcm(2,256); juce::MidiBuffer midi; double in=0,out=0; bool finite=true;
                        for (int block=0;block<188;++block)
                        {
                            for(int n=0;n<256;++n)
                            {
                                const float v=.1f*float(std::sin(juce::MathConstants<double>::twoPi*1000*(block*256+n)/48000));
                                pcm.setSample(0,n,v);pcm.setSample(1,n,-v);if(block>92)in+=double(v)*v;
                            }
                            eq.processBlock(pcm,midi);
                            for(int n=0;n<256;++n){finite &= std::isfinite(pcm.getSample(0,n))&&std::isfinite(pcm.getSample(1,n));if(block>92)out+=double(pcm.getSample(0,n))*pcm.getSample(0,n);}
                        }
                        return finite&&in>0&&out>0?10*std::log10(out/in):1000.;
                    };
                    const double originalGain=measure();compare->onClick();
                    auto zero=authored;zero.bands[2].gainDb=0;
                    check("EQ per-band zero comparison retains all other actual settings and recalls recorded gain",eq.settings()==zero&&compare->isEnabled()&&compare->getButtonText().contains("6"));
                    const double zeroGain=measure();compare->onClick();const double restoredGain=measure();
                    check("EQ actual comparison PCM changes minus-nine to minus-three and restores",eq.settings()==authored&&std::abs(originalGain+9)<.01&&std::abs(zeroGain+3)<.01&&std::abs(restoredGain+9)<.01);
                    compare->onClick();
                    check("EQ recorded band comparison renders actual panel",native->screenshot(directory.getChildFile("eq-band-zero-compare.png")).isEmpty());
                    juce::MemoryBlock zeroState;eq.getStateInformation(zeroState);ParametricEqProcessor reloaded;reloaded.setStateInformation(zeroState.getData(),int(zeroState.getSize()));
                    check("EQ save during per-band comparison captures actual zero gain",reloaded.settings()==zero);
                    eq.setParameterPlain("band3Gain",2);eq.setParameterPlain("band3Gain",0);compare->onClick();
                    check("EQ external gain ABA cancels recall before timer refresh",eq.settings()==zero&&!compare->isEnabled());
                    eq.setParameterPlain("band3Gain",-4);compare->onClick();
                    const auto bad=directory.getChildFile("eq-compare-invalid.aeq");const bool written=bad.replaceWithText("invalid");const auto rejected=native->loadProfile(bad);compare->onClick();
                    check("EQ invalid profile preserves pending gain recall",written&&rejected.isNotEmpty()&&std::abs(eq.settings().bands[2].gainDb+4)<1e-4f);
                    eq.setParameterPlain("band3Gain",-8);const auto profile=directory.getChildFile("eq-compare-loaded.aeq");const bool saved=native->saveProfile(profile).isEmpty();
                    eq.setParameterPlain("band3Gain",-4);compare->onClick();const bool loaded=native->loadProfile(profile).isEmpty();compare->onClick();
                    check("EQ loaded profile invalidates old recall and auditions loaded gain",saved&&loaded&&eq.settings().bands[2].gainDb==0);
                    compare->onClick();check("EQ new comparison restores loaded gain",std::abs(eq.settings().bands[2].gainDb+8)<1e-4f);
                    compare->onClick();auto* reset=dynamic_cast<juce::Button*>(findControl(*native,"eqFlat"));if(reset)reset->onClick();const auto flatState=eq.settings();compare->onClick();
                    check("EQ FLAT invalidates all previous band recalls",reset&&eq.settings()==flatState&&!compare->isEnabled());
                    eq.setParameterPlain("band3Gain",3);compare->onClick();
                    {
                        ParametricEqEditor reopened(eq);auto* noRecall=dynamic_cast<juce::TextButton*>(findControl(reopened,"band3Compare"));if(noRecall)noRecall->onClick();
                        check("EQ new editor has no hidden restore and retains current zero",noRecall&&!noRecall->isEnabled()&&eq.settings().bands[2].gainDb==0);
                    }
                    // Explicit FLAT clears local comparison before pre-existing EQ cases.
                    if(reset)reset->onClick();
                }
            }
            check("EQ native knobs edit real bell frequency gain Q and preamp", edit(*native, "band3Hz", 1000)
                && edit(*native, "band3Gain", -6) && edit(*native, "band3Q", 2) && edit(*native, "preamp", -3)
                && std::abs(value(eq, "band3Gain") + 6) < 1e-4f && std::abs(value(eq, "preamp") + 3) < 1e-4f);
            auto* gain = dynamic_cast<juce::Slider*>(findControl(*native, "band1Gain"));
            eq.setParameterPlain("band1Gain", 2);
            check("EQ outside parameter edit updates native knob", gain && std::abs(gain->getValue() - 2) < 1e-4);
            eq.setParameterPlain("band1Gain", 0);
            juce::AudioBuffer<float> signal(2, 256); juce::MidiBuffer midi; double inEnergy = 0, outEnergy = 0;
            for (int block = 0; block < 188; ++block)
            {
                for (int n = 0; n < 256; ++n)
                {
                    const float sample = .1f * std::sin(float(juce::MathConstants<double>::twoPi * 1000 * (block * 256 + n) / 48000));
                    signal.setSample(0, n, sample); signal.setSample(1, n, -sample);
                    if (block > 92) inEnergy += double(sample) * sample;
                }
                eq.processBlock(signal, midi);
                if (block > 92) for (int n = 0; n < 256; ++n) outEnergy += double(signal.getSample(0, n)) * signal.getSample(0, n);
            }
            check("native EQ edit changes actual audio by bell plus preamp", std::abs(10 * std::log10(outEnergy / inEnergy) + 9) < .01);
            juce::MemoryBlock state; eq.getStateInformation(state); ParametricEqProcessor restored;
            restored.setStateInformation(state.getData(), int(state.getSize()));
            check("native EQ edits reload complete actual processor state", eq.stateSaveSucceeded() && restored.stateWasAccepted()
                && std::abs(value(restored, "band3Gain") + 6) < 1e-4f && std::abs(value(restored, "band3Q") - 2) < 1e-4f);
            restored.setParameterPlain("band3Q", 4); juce::MemoryBlock before, after;
            restored.getStateInformation(before); bool stable = restored.stateSaveSucceeded();
            for (int cycle = 0; cycle < 10; ++cycle)
            {
                restored.setStateInformation(before.getData(), int(before.getSize())); restored.getStateInformation(after);
                stable &= restored.stateWasAccepted() && restored.stateSaveSucceeded() && after == before;
            }
            check("EQ snapped Q4 state remains exact through ten reloads", stable);
            eq.setParameterPlain("band1Gain", 2); eq.setParameterPlain("band5Gain", -2);
            const auto profile = directory.getChildFile("desktop-export.eqp");
            juce::MemoryBlock authored; eq.getCurrentProfileState(authored);
            const auto saved = native->saveProfile(profile);
            juce::MemoryBlock fileBytes; const bool fileRead = profile.loadFileAsData(fileBytes);
            EqSettings portableProfile;
            check("native EQ save writes exact portable APO-compatible parameter state", saved.isEmpty() && fileRead
                && fileBytes == authored && fileBytes.getSize() == 60
                && ParametricEqKernel::decodeState(fileBytes.getData(), fileBytes.getSize(), portableProfile));
            eq.setParameterPlain("preamp", 0); eq.setParameterPlain("band3Gain", 4);
            check("native EQ load restores all saved parameters and attached controls", native->loadProfile(profile).isEmpty()
                && std::abs(value(eq, "preamp") + 3) < 1e-4f && std::abs(value(eq, "band3Gain") + 6) < 1e-4f
                && std::abs(value(eq, "band5Gain") + 2) < 1e-4f && std::abs(value(eq, "band3Q") - 2) < 1e-4f);
            juce::MemoryBlock recaptured; eq.getStateInformation(recaptured);
            check("native EQ profile recall preserves complete canonical state bytes", recaptured == authored);
            for (const auto& kind : {"truncated", "trailing", "unknown", "range"})
            {
                auto invalid = authored;
                if (juce::String(kind) == "truncated") invalid.setSize(59);
                else if (juce::String(kind) == "trailing") invalid.append("x", 1);
                else if (juce::String(kind) == "unknown") static_cast<uint8_t*>(invalid.getData())[3] = '2';
                else
                {
                    auto* data = static_cast<uint8_t*>(invalid.getData());
                    data[4] = data[5] = 0; data[6] = 200; data[7] = 66; // Independent LE float100 preamp.
                }
                const auto bad = directory.getChildFile(juce::String("invalid-") + kind + ".eqp");
                const bool written = bad.replaceWithData(invalid.getData(), invalid.getSize());
                const auto rejected = native->loadProfile(bad); eq.getStateInformation(recaptured);
                check(juce::String("native EQ invalid profile preserves parameters: ") + kind,
                    written && rejected.isNotEmpty() && recaptured == authored);
            }
            juce::MemoryBlock retainedFile;
            check("native EQ save to directory reports failure and retains exported profile",
                native->saveProfile(directory).isNotEmpty() && profile.loadFileAsData(retainedFile) && retainedFile == authored);
            check("native EQ profile actions remain visible in final layout", findControl(*native, "eqLoad")
                && findControl(*native, "eqSave") && findControl(*native, "eqExportApo")
                && findControl(*native, "eqExportApo")->getBottom() < native->getHeight());
            {
                ParametricEqProcessor exported;
                exported.setParameterPlain("preamp", -7);
                exported.setParameterPlain("band1Gain", 3); exported.setParameterPlain("band5Gain", 4);
                exported.setParameterPlain("band5Hz", 20000);
                exported.setParameterPlain("band3Gain", -6); exported.setParameterPlain("band3Q", 2);
                ParametricEqEditor textEditor(exported);
                for (double rate : {44100., 48000., 88200., 96000., 176400., 192000.})
                {
                    exported.prepareToPlay(rate, 256);
                    const auto text = textEditor.equalizerApoText();
                    double preamp = 0; std::array<std::array<double, 3>, 5> rows{};
                    std::array<juce::String, 5> types{}; size_t filters = 0; bool valid = true;
                    for (const auto& line : juce::StringArray::fromLines(text))
                    {
                        const auto fields = juce::StringArray::fromTokens(line, " ", "");
                        if (line.startsWith("Preamp:")) { valid &= fields.size() == 3; preamp = fields[1].getDoubleValue(); }
                        if (!line.startsWith("Filter ")) continue;
                        if (fields.size() != 12 || filters >= rows.size()) { valid = false; continue; }
                        valid &= fields[1] == juce::String(int(filters + 1)) + ":" && fields[2] == "ON"
                            && fields[4] == "Fc" && fields[6] == "Hz" && fields[7] == "Gain" && fields[9] == "dB" && fields[10] == "Q";
                        types[filters] = fields[3]; rows[filters] = {fields[5].getDoubleValue(), fields[8].getDoubleValue(), fields[11].getDoubleValue()}; ++filters;
                    }
                    valid &= filters == 5 && types[0] == "LSC" && types[4] == "HSC"
                        && types[1] == "PK" && types[2] == "PK" && types[3] == "PK"
                        && rows[4][0] == std::min(20000., rate * .45);
                    double largest = 0;
                    for (int bin = 0; valid && bin <= 128; ++bin)
                    {
                        const double hz = 20 * std::pow(1000., bin / 128.);
                        const auto z = std::exp(std::complex<double>(0, -2 * juce::MathConstants<double>::pi * hz / rate));
                        double expected = preamp;
                        for (size_t band = 0; band < 5; ++band)
                        {
                            const auto [fc, bandGain, q] = rows[band];
                            const double A = std::pow(10., bandGain / 40), w = 2 * juce::MathConstants<double>::pi * fc / rate;
                            const double c = std::cos(w), s = std::sin(w), alpha = s / (2 * q), t = 2 * std::sqrt(A) * alpha;
                            double b0, b1, b2, a0, a1, a2;
                            if (types[band] == "PK") { b0 = 1 + alpha * A; b1 = -2 * c; b2 = 1 - alpha * A; a0 = 1 + alpha / A; a1 = -2 * c; a2 = 1 - alpha / A; }
                            else if (types[band] == "LSC") { b0 = A * ((A + 1) - (A - 1) * c + t); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - t); a0 = (A + 1) + (A - 1) * c + t; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - t; }
                            else { b0 = A * ((A + 1) + (A - 1) * c + t); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - t); a0 = (A + 1) - (A - 1) * c + t; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - t; }
                            expected += 20 * std::log10(std::abs((b0 + b1 * z + b2 * z * z) / (a0 + a1 * z + a2 * z * z)));
                        }
                        const auto difference = std::abs(expected - ParametricEqProcessor::responseDb(exported.settings(), rate, hz));
                        valid &= std::isfinite(difference); largest = std::max(largest, difference);
                    }
                    check("exported APO text independent Q filter response at " + juce::String(rate, 0), valid && largest < 1e-8);
                }
                juce::MemoryBlock beforeExport, afterExport; exported.getStateInformation(beforeExport);
                const auto apoText = directory.getChildFile("exported-eq-apo.txt");
                check("native APO export writes exact UTF8 text file", textEditor.exportApoProfile(apoText).isEmpty()
                    && apoText.loadFileAsString() == textEditor.equalizerApoText());
                exported.getStateInformation(afterExport);
                check("APO export preserves canonical EQ state", beforeExport == afterExport);
                check("APO export directory rejection retains text file", textEditor.exportApoProfile(directory).isNotEmpty()
                    && apoText.loadFileAsString() == textEditor.equalizerApoText());
                exported.releaseResources();
                check("unprepared APO export declares preview reference rate", textEditor.equalizerApoText().contains("unprepared 48 kHz preview"));
            }
            {
                ParametricEqProcessor bounded;
                ParametricEqEditor boundedEditor(bounded);
                auto* headroomButton = dynamic_cast<juce::TextButton*>(findControl(boundedEditor, "eqHeadroom"));
                check("EQ headroom button is reachable and keyboard focusable", headroomButton && headroomButton->getWantsKeyboardFocus());
                if (headroomButton) headroomButton->onClick();
                check("neutral EQ headroom explicitly reserves one dB", std::abs(value(bounded, "preamp") + 1) < 1e-4f);
                bounded.setParameterPlain("band1Gain", 1.25f); bounded.setParameterPlain("band3Gain", 2.5f);
                bounded.setParameterPlain("band4Gain", -10);
                const auto originalBands = bounded.settings().bands;
                check("headroom accounts for positive boosts without cancelling cuts", boundedEditor.reserveHeadroom().isEmpty()
                    && std::abs(value(bounded, "preamp") + 4.75f) < 1e-4f && bounded.settings().bands == originalBands);
                bounded.setParameterPlain("preamp", -20);
                juce::MemoryBlock beforeHeadroom, afterHeadroom; bounded.getStateInformation(beforeHeadroom);
                check("headroom never raises existing stronger attenuation", boundedEditor.reserveHeadroom().isEmpty());
                bounded.getStateInformation(afterHeadroom);
                check("existing stronger attenuation remains byte exact", beforeHeadroom == afterHeadroom);
                for (int band = 1; band <= 5; ++band) bounded.setParameterPlain("band" + juce::String(band) + "Gain", 12);
                bounded.getStateInformation(beforeHeadroom);
                const auto rejectedHeadroom = boundedEditor.reserveHeadroom(); bounded.getStateInformation(afterHeadroom);
                check("headroom beyond range rejects atomically with actionable guidance", rejectedHeadroom.isNotEmpty()
                    && rejectedHeadroom.contains("-61.00") && beforeHeadroom == afterHeadroom);
                for (int band = 1; band <= 5; ++band) bounded.setParameterPlain("band" + juce::String(band) + "Gain", 0);
                bounded.setParameterPlain("preamp", 0); bounded.setParameterPlain("band1Gain", 12); bounded.setParameterPlain("band2Gain", 11);
                check("exact maximum supported headroom applies minus24", boundedEditor.reserveHeadroom().isEmpty()
                    && std::abs(value(bounded, "preamp") + 24) < 1e-4f);
                for (int band = 1; band <= 5; ++band) bounded.setParameterPlain("band" + juce::String(band) + "Gain", float(band));
                bounded.setParameterPlain("preamp", 0); bounded.setParameterPlain("band5Hz", 20000);
                bounded.setParameterPlain("band2Q", .3f); bounded.setParameterPlain("band3Q", 8); bounded.setParameterPlain("band4Q", 2);
                check("headroom configures nontrivial five-band target", boundedEditor.reserveHeadroom().isEmpty()
                    && std::abs(value(bounded, "preamp") + 16) < 1e-4f);
                for (double rate : {44100.,48000.,88200.,96000.,176400.,192000.})
                {
                    bounded.prepareToPlay(rate, 256);
                    double largest = -1000;
                    for (int bin = 0; bin <= 2048; ++bin)
                        largest = std::max(largest, ParametricEqProcessor::responseDb(bounded.settings(), rate, rate * .5 * bin / 2048));
                    for (const auto& band : bounded.settings().bands)
                        largest = std::max(largest, ParametricEqProcessor::responseDb(bounded.settings(), rate, std::min(double(band.frequencyHz), .45 * rate)));
                    check("headroom static response retains reserve at " + juce::String(rate, 0), std::isfinite(largest) && largest <= -1. + 1e-4);
                    juce::AudioBuffer<float> guardedAudio(2, 256); juce::MidiBuffer guardedMidi;
                    double steadyPeak = 0; bool finiteAudio = true;
                    const int blocks = int(std::ceil(rate * .75 / 256));
                    for (int block = 0; block < blocks; ++block)
                    {
                        for (int frame = 0; frame < 256; ++frame)
                        {
                            const auto sample = float(.9 * std::sin(juce::MathConstants<double>::twoPi * 1000 * (block * 256 + frame) / rate));
                            guardedAudio.setSample(0, frame, sample); guardedAudio.setSample(1, frame, -sample);
                        }
                        bounded.processBlock(guardedAudio, guardedMidi);
                        for (int channel = 0; channel < 2; ++channel) for (int frame = 0; frame < 256; ++frame)
                        {
                            const double sample = guardedAudio.getSample(channel, frame);
                            finiteAudio &= std::isfinite(sample);
                            if (block >= blocks / 2) steadyPeak = std::max(steadyPeak, std::abs(sample));
                        }
                    }
                    check("headroom actual steady stereo PCM respects sinusoidal reserve at " + juce::String(rate, 0),
                        finiteAudio && steadyPeak > .001 && steadyPeak <= .9 * std::pow(10., -1. / 20.) + 1e-4);
                }
                juce::MemoryBlock guardedState; bounded.getStateInformation(guardedState);
                ParametricEqProcessor recalledHeadroom; recalledHeadroom.setStateInformation(guardedState.getData(), int(guardedState.getSize()));
                check("headroom uses ordinary portable EQ state", recalledHeadroom.stateWasAccepted()
                    && recalledHeadroom.settings() == bounded.settings());
                check("native headroom controls and feedback render without overlap", boundedEditor.screenshot(directory.getChildFile("parametric-eq-headroom.png")).isEmpty());
            }
            check("EQ target response panel renders actual settings", native->screenshot(directory.getChildFile("parametric-eq.png")).isEmpty());
            eq.releaseResources();
            check("unprepared EQ response is explicit preview", native->screenshot(directory.getChildFile("parametric-eq-preview.png")).isEmpty());
            auto* reset = dynamic_cast<juce::Button*>(findControl(*native, "eqFlat")); if (reset) reset->onClick();
            check("EQ flat action restores all target controls", reset && value(eq, "preamp") == 0 && value(eq, "band3Gain") == 0
                && value(eq, "band3Q") == 1 && value(eq, "band5Gain") == 0 && value(eq, "band1Hz") == 80);
            const auto time = juce::Time::getCurrentTime();
            const auto plot = native->plot();
            const juce::Point<float> down(plot.getX() + float(std::log(50.0) / std::log(1000.0)) * plot.getWidth(), plot.getCentreY());
            auto event = [&](juce::Point<float> point, bool dragged)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
                1, 0, 0, 0, 0, native, native, time, down, time, 1, dragged); };
            const auto moved = down.translated(30, -5.9f * plot.getHeight() / 48.f);
            const juce::Point<float> grabOffset(-7.f, 7.f);
            native->mouseDown(event(down + grabOffset, false)); native->mouseDrag(event(moved + grabOffset, true));
            check("off-centre EQ curve drag edits actual selected bell parameters before release",
                value(eq, "band3Hz") > 1200 && value(eq, "band3Gain") > 5.8f && value(eq, "band3Gain") < 6);
            native->mouseUp(event(moved + grabOffset, true));
            if (reset) reset->onClick();
            eq.setParameterPlain("preamp", -3); eq.setParameterPlain("band3Gain", -6);
            juce::MemoryBlock beforeProbe, afterProbe; eq.getStateInformation(beforeProbe);
            native->mouseMove(event(down, false));
            auto* probe = dynamic_cast<juce::Label*>(findControl(*native, "eqResponseProbe"));
            check("EQ frequency probe includes preamp in total response at the bell centre", probe
                && probe->getText().contains("1000.0 Hz") && probe->getText().contains("-9.00 dB"));
            check("EQ response probe renders on the actual native curve", native->screenshot(directory.getChildFile("parametric-eq-probe.png")).isEmpty());
            native->mouseMove(event({70, 224}, false));
            native->mouseExit(event({10, 10}, false)); eq.getStateInformation(afterProbe);
            check("EQ hover and exit preserve exact serialized processor state", eq.stateSaveSucceeded() && beforeProbe == afterProbe
                && probe && !probe->getText().contains(" dB"));
            const auto wheelEvent = [&](juce::Point<float> point)
            {
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, juce::ModifierKeys(),
                    1, 0, 0, 0, 0, native, native, time, point, time, 1, false);
            };
            juce::MouseWheelDetails wheel{};
            wheel.deltaY = .25f;
            const auto beforeWidth = eq.settings();
            native->mouseWheelMove(wheelEvent({down.x, plot.getY() + 3.f}), wheel);
            check("EQ wheel away from band points leaves the tuning and history alone", eq.settings() == beforeWidth
                && !native->undoEq.isEnabled());
            const auto bell = down.translated(0, 6.f * plot.getHeight() / 48.f);
            native->mouseWheelMove(wheelEvent(bell), wheel);
            const auto narrowed = eq.settings();
            auto expectedWidth = beforeWidth;
            expectedWidth.bands[2].q = narrowed.bands[2].q;
            const auto* qKnob = dynamic_cast<juce::Slider*>(findControl(*native, "band3Q"));
            check("EQ wheel narrows only the hovered bell and updates its width on the screen and knob", narrowed == expectedWidth
                && narrowed.bands[2].q > beforeWidth.bands[2].q && qKnob
                && std::abs(qKnob->getValue() - narrowed.bands[2].q) < .001 && probe && probe->getText().contains("Q "));
            native->undoEq.onClick();
            check("EQ undo restores the exact tuning after a wheel adjustment", eq.settings() == beforeWidth);
            native->redoEq.onClick();
            check("EQ redo recalls the narrowed band", eq.settings() == narrowed);
            wheel.deltaY = -.25f;
            native->mouseWheelMove(wheelEvent(bell), wheel);
            check("EQ wheel in the opposite direction widens the bell", eq.settings().bands[2].q < narrowed.bands[2].q);
            if (reset) reset->onClick();
        }
    }
    {
        auto effect = std::make_unique<ParametricEqProcessor>(ParametricEqProcessor::PhaseMode::linearPhase);
        std::unique_ptr<juce::AudioProcessorEditor> owner(effect->createEditorAndMakeActive());
        auto* panel = dynamic_cast<ParametricEqEditor*>(owner.get());
        check("linear PEQ provider uses the actual native five-band panel", panel != nullptr);
        if (panel)
        {
            panel->setPreviewSampleRate(176400);
            const auto frames = LinearParametricEq::minimumLatencySamples(176400);
            check("stopped linear PEQ previews response and delay at the requested internal rate",
                panel->displayRate() == 176400 && panel->linearDetail.contains("176.4 kHz")
                && panel->linearDetail.contains(juce::String(1000.0 * frames / 176400, 2) + " ms"));
            const auto time = juce::Time::getCurrentTime();
            const auto event = [&](juce::Component* target, juce::Point<float> point, juce::Point<float> down, bool dragged)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                target, target, time, down, time, 1, dragged); };
            bool defaults = true;
            for (auto* parameter : effect->getParameters())
            {
                auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter);
                auto* knob = ranged ? dynamic_cast<juce::Slider*>(findControl(*panel, ranged->getParameterID())) : nullptr;
                defaults &= knob && knob->isDoubleClickReturnEnabled();
                if (!knob || !ranged) continue;
                knob->setValue(ranged->convertFrom0to1(.6f), juce::sendNotificationSync);
                defaults &= std::abs(value(*effect, ranged->getParameterID()) - knob->getValue()) < .01;
                knob->mouseDoubleClick(event(knob, {10, 10}, {10, 10}, false));
                defaults &= std::abs(value(*effect, ranged->getParameterID()) - ranged->convertFrom0to1(ranged->getDefaultValue())) < .001;
            }
            check("linear PEQ all fourteen actual controls update immediately and double click restores defaults", defaults);
            check("linear PEQ unprepared panel renders an explicit target preview", panel->screenshot(directory.getChildFile("linear-parametric-preview.png")).isEmpty());
            effect->prepareToPlay(48000, 256);
            const int latency = effect->getLatencySamples();
            auto* phase = findControl(*panel, "eqPhaseInfo"); auto* status = findControl(*panel, "eqLinearStatus");
            auto* save = findControl(*panel, "eqSave");
            auto* recover = dynamic_cast<juce::Button*>(findControl(*panel, "eqRestoreApplied"));
            check("linear PEQ prepared panel renders fixed phase actual delay and applied status", effect->isPrepared()
                && panel->screenshot(directory.getChildFile("linear-parametric-ready.png")).isEmpty()
                && phase && phase->getTitle().contains(juce::String::fromUTF8("线性相位")) && status
                && status->getDescription().contains(juce::String(latency)) && save && save->isEnabled()
                && recover && !recover->isVisible());
            const auto initialApplied = effect->linearAudibleSettings();
            juce::AudioBuffer<float> block(2, 256); juce::MidiBuffer midi; int64_t cursor = 0;
            const auto process = [&](double frequency = 1000.)
            {
                for (int n = 0; n < 256; ++n)
                {
                    const auto sample = float(.1 * std::sin(juce::MathConstants<double>::twoPi * frequency * double(cursor + n) / 48000.));
                    block.setSample(0, n, sample); block.setSample(1, n, -sample);
                }
                effect->processBlock(block, midi); cursor += 256;
            };
            const auto settle = [&]
            {
                const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                while (effect->linearEditPending() && std::chrono::steady_clock::now() < limit)
                { process(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
                return effect->linearRequestedIsAudible();
            };
            for (int n = 0; n < 180; ++n) process();
            const auto plot = panel->plot();
            const juce::Point<float> down(plot.getX() + float(std::log(50.) / std::log(1000.)) * plot.getWidth(), plot.getCentreY());
            const auto moved = down.translated(0, 5.9f * plot.getHeight() / 48.f);
            panel->mouseDown(event(panel, down, down, false)); panel->mouseDrag(event(panel, moved, down, true));
            const auto profile = directory.getChildFile("linear-parametric.eqp");
            check("linear PEQ curve writes the attached control before mouse release and refuses an unapplied profile",
                value(*effect, "band3Gain") < -5.8f && panel->saveProfile(profile).isNotEmpty() && !profile.exists());
            check("linear PEQ pending target and disabled save render before mouse release",
                panel->screenshot(directory.getChildFile("linear-parametric-pending.png")).isEmpty()
                && status && status->getTitle().contains(juce::String::fromUTF8("更新中")) && save && !save->isEnabled()
                && recover && !recover->isVisible());
            check("linear PEQ draws the last confirmed response separately while the target is pending",
                panel->appliedResponseKey && panel->appliedResponseKey->settings == initialApplied
                && panel->cachedResponseKey && panel->cachedResponseKey->settings == effect->settings()
                && panel->appliedResponseCurve != panel->responseCurve);
            bool audible = settle();
            const auto measure = [&](double frequency)
            {
                double energy = 0;
                for (int b = 0; b < 180; ++b)
                {
                    process(frequency);
                    if (b > 90) for (int n = 0; n < 256; ++n) energy += double(block.getSample(0, n)) * block.getSample(0, n);
                }
                return 10 * std::log10(energy / (89 * 256 * .005));
            };
            const double measured = measure(1000);
            const double target = ParametricEqProcessor::responseDb(effect->settings(), 48000, 1000);
            check("linear PEQ actual audio follows native point drag while held at unchanged delay", audible
                && effect->getLatencySamples() == latency && std::abs(measured - target) < .11);
            panel->mouseUp(event(panel, moved, down, true));
            check("linear PEQ applied target profile saves without losing immutable machine phase", panel->saveProfile(profile).isEmpty()
                && panel->screenshot(directory.getChildFile("linear-parametric-applied.png")).isEmpty() && save && save->isEnabled());
            check("linear PEQ confirmed snapshot catches up to the target after PCM uses the new filter",
                panel->observedResponsePresentation && panel->observedResponsePresentation->applied == effect->settings());
            const double beforeWidth = measure(1500);
            juce::MouseWheelDetails wheel{};
            wheel.deltaY = .5f;
            panel->mouseWheelMove(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), moved,
                juce::ModifierKeys(), 1, 0, 0, 0, 0, panel, panel, time, moved, time, 1, false), wheel);
            check("linear PEQ wheel writes Q immediately while the replacement FIR is pending", effect->settings().bands[2].q > 2
                && effect->linearEditPending());
            const bool wheelAudible = settle();
            const double narrowed = measure(1500);
            check("linear PEQ wheel reduces off-centre attenuation in actual PCM at fixed latency", wheelAudible
                && effect->getLatencySamples() == latency && narrowed > beforeWidth + 1.5
                && std::abs(narrowed - ParametricEqProcessor::responseDb(effect->settings(), 48000, 1500)) < .11);
            const auto apo = panel->equalizerApoText();
            check("linear PEQ APO export explicitly excludes FIR phase and latency", apo.contains("target magnitude parameters only")
                && apo.contains("FIR phase/latency are not exported"));
            auto* gain = dynamic_cast<juce::Slider*>(findControl(*panel, "band3Gain"));
            if (gain) gain->setValue(-3, juce::sendNotificationSync);
            audible &= settle();
            const auto loaded = panel->loadProfile(profile);
            check("linear PEQ native profile load is a prepared async target at unchanged phase and latency", loaded.isEmpty()
                && value(*effect, "band3Gain") < -5.8f && effect->linearEditPending() && effect->getLatencySamples() == latency);
            audible &= settle();
            const auto lastApplied = effect->linearAudibleSettings();
            effect->setParameterPlain("band3Hz", 20); effect->setParameterPlain("band3Gain", 12); effect->setParameterPlain("band3Q", 8);
            settle();
            check("linear PEQ refused target shows diagnostic and protects the previous profile", audible && effect->linearError().isNotEmpty()
                && panel->screenshot(directory.getChildFile("linear-parametric-refused.png")).isEmpty()
                && status && status->getTitle().contains(juce::String::fromUTF8("未应用")) && save && !save->isEnabled()
                && panel->saveProfile(profile).isNotEmpty());
            check("linear PEQ rejected target retains the previous confirmed curve", panel->appliedResponseKey
                && panel->appliedResponseKey->settings == lastApplied && panel->appliedResponseCurve != panel->responseCurve
                && !panel->probeReadout.getText().contains("Q "));
            const auto rejectedTarget = effect->settings();
            const auto appliedImpulse = effect->linearPreparedImpulse();
            const auto rejectedDraft = directory.getChildFile("linear-parametric-rejected-draft.eqp");
            juce::MemoryBlock draftBytes, preparedState;
            ParametricEqProcessor recalledDraft;
            const bool exportedDraft = panel->saveProfile(rejectedDraft, true).isEmpty()
                && rejectedDraft.loadFileAsData(draftBytes)
                && recalledDraft.applyProfileTargets(draftBytes.getData(), int(draftBytes.getSize()));
            effect->getStateInformation(preparedState);
            check("linear PEQ can export a refused target as portable parameters while the prepared session stays protected",
                exportedDraft && recalledDraft.settings() == rejectedTarget && preparedState.isEmpty()
                && !effect->stateSaveSucceeded() && effect->linearAudibleSettings() == lastApplied
                && effect->linearPreparedImpulse() == appliedImpulse && effect->getLatencySamples() == latency);
            const auto pcmBeforeRecovery = measure(1500);
            const bool canRecover = recover && recover->isVisible() && recover->isEnabled()
                && panel->responseScreenBounds().contains(recover->getBounds());
            if (canRecover) recover->onClick();
            const bool recoverySettled = settle();
            check("linear PEQ recovery restores the sounding tuning and permits saving without changing the FIR or PCM",
                canRecover && recoverySettled && effect->settings() == lastApplied && effect->getLatencySamples() == latency
                && effect->linearPreparedImpulse() == appliedImpulse && std::abs(measure(1500) - pcmBeforeRecovery) < .001
                && panel->saveProfile(directory.getChildFile("linear-parametric-restored.eqp")).isEmpty()
                && panel->screenshot(directory.getChildFile("linear-parametric-restored.png")).isEmpty()
                && recover && !recover->isVisible());
            panel->undoEq.onClick();
            const bool recoveredDraft = effect->settings() == rejectedTarget;
            check("linear PEQ recovery is one undoable change and redo restores the confirmed tuning",
                recoveredDraft && panel->redoEq.isEnabled());
            panel->redoEq.onClick();
            check("linear PEQ redo returns every control to the recovered profile", effect->settings() == lastApplied);
            effect->releaseResources();
            check("linear PEQ stopped requested draft can save and remains a target preview", panel->saveProfile(directory.getChildFile("linear-parametric-draft.eqp")).isEmpty()
                && panel->screenshot(directory.getChildFile("linear-parametric-draft.png")).isEmpty()
                && panel->observedResponsePresentation && !panel->observedResponsePresentation->applied);
        }
    }
    for (int factor : {4, 8})
    {
        ColorProcessor colour(factor); colour.setRateAndBufferSizeDetails(48000, 256); colour.prepareToPlay(48000, 256);
        const auto prefix = "colour " + juce::String(factor) + "x ";
        std::unique_ptr<juce::AudioProcessorEditor> editor(colour.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        check(prefix + "native editor is used by actual processor", native != nullptr);
        if (!native) continue;
        check(prefix + "knobs modify processor parameters", edit(*native, "drive", 9) && edit(*native, "bias", .15)
            && edit(*native, "mix", .4) && edit(*native, "trim", -2) && std::abs(value(colour, "drive") - 9) < 1e-4f
            && std::abs(value(colour, "mix") - .4f) < 1e-4f);
        juce::MemoryBlock state; colour.getStateInformation(state); ColorProcessor restored(factor);
        restored.setStateInformation(state.getData(), int(state.getSize()));
        check(prefix + "edited values survive native state reload", colour.stateSaveSucceeded() && restored.stateWasAccepted()
            && std::abs(value(restored, "bias") - .15f) < 1e-4f && std::abs(value(restored, "trim") + 2) < 1e-4f);
        colour.setParameterPlain("drive", 6);
        auto* drive = dynamic_cast<juce::Slider*>(findControl(*native, "drive"));
        check(prefix + "external parameter changes update visible knob", drive && std::abs(drive->getValue() - 6) < 1e-4);
        check(prefix + "real native panel renders", native->screenshot(directory.getChildFile("colour-" + juce::String(factor) + "x.png")).isEmpty());
        auto* dry = dynamic_cast<juce::TextButton*>(findControl(*native, "colourDry"));
        auto* back = dynamic_cast<juce::TextButton*>(findControl(*native, "colourReturn"));
        check(prefix + "local audition controls use actual processor mix", dry && back && dry->isEnabled() && !back->isEnabled());
        const auto latency = colour.getLatencySamples();
        if (dry) dry->onClick();
        check(prefix + "dry audition preserves trim drive bias and latency", value(colour, "mix") == 0
            && value(colour, "trim") == -2 && value(colour, "drive") == 6
            && std::abs(value(colour, "bias") - .15f) < 1e-5f && colour.getLatencySamples() == latency
            && back && back->isEnabled());
        bool exactDry = true; juce::MidiBuffer midi;
        const auto inputSample = [](int ch, int n) { return float(.1 * std::sin(.073 * n + ch * .2)); };
        for (int start = 0; start < 8192;)
        {
            const int count = std::min(257, 8192 - start); juce::AudioBuffer<float> samples(2, count);
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < count; ++n) samples.setSample(ch, n, inputSample(ch, start + n));
            colour.processBlock(samples, midi);
            for (int ch = 0; ch < 2; ++ch) for (int n = 0; n < count; ++n)
                if (start + n >= 4096)
                    exactDry &= std::abs(samples.getSample(ch, n)
                        - float(inputSample(ch, start + n - latency) * std::pow(10., -2. / 20.))) < 1e-7f;
            start += count;
        }
        check(prefix + "dry button yields actual delay-aligned PCM with retained trim after smoothing", exactDry);
        colour.getStateInformation(state); restored.setStateInformation(state.getData(), int(state.getSize()));
        check(prefix + "saving during dry audition keeps actual mix zero", colour.stateSaveSucceeded() && restored.stateWasAccepted()
            && value(restored, "mix") == 0 && value(restored, "trim") == -2);
        colour.setParameterPlain("drive", 9); colour.setParameterPlain("trim", -3);
        if (back) back->onClick();
        check(prefix + "return restores mix only and keeps current tone edits", std::abs(value(colour, "mix") - .4f) < 1e-5f
            && value(colour, "drive") == 9 && value(colour, "trim") == -3);
        if (dry) dry->onClick();
        colour.setParameterPlain("mix", .2f); colour.setParameterPlain("mix", 0);
        if (back) back->onClick();
        check(prefix + "manual mix ABA invalidates stale return", value(colour, "mix") == 0 && back && !back->isEnabled());
        colour.setParameterPlain("mix", .4f); if (dry) dry->onClick();
        check(prefix + "dry audition panel renders with real mix zero", native->screenshot(directory.getChildFile("colour-dry-" + juce::String(factor) + "x.png")).isEmpty());
        colour.editorBeingDeleted(editor.get()); editor.reset();
        editor.reset(colour.createEditorAndMakeActive()); native = dynamic_cast<BuiltinEditor*>(editor.get());
        back = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "colourReturn")) : nullptr;
        check(prefix + "closing and reopening preserves dry mix and clears editor-local return", value(colour, "mix") == 0
            && back && !back->isEnabled());

        auto* toneA = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "colourToneA")) : nullptr;
        auto* toneB = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "colourToneB")) : nullptr;
        auto* toneCopy = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "colourToneCopy")) : nullptr;
        const auto targets = [&] { return std::array<float,4>{value(colour,"drive"),value(colour,"bias"),value(colour,"mix"),value(colour,"trim")}; };
        const auto nearTargets = [&](const std::array<float,4>& expected)
        { const auto actual=targets(); for(size_t n=0;n<actual.size();++n) if(std::abs(actual[n]-expected[n])>1e-5f)return false; return true; };
        const std::array<float,4> first{2,-.2f,.65f,-1}, second{11,.3f,.35f,-4};
        colour.setParameterPlain("drive",first[0]); colour.setParameterPlain("bias",first[1]);
        colour.setParameterPlain("mix",first[2]); colour.setParameterPlain("trim",first[3]);
        check(prefix + "tone banks expose real A B and copy controls", toneA && toneB && toneCopy && toneA->getToggleState());
        if(toneCopy)toneCopy->onClick(); if(toneB)toneB->onClick();
        check(prefix + "copy seeds alternate tone without changing targets", nearTargets(first) && toneB && toneB->getToggleState());
        colour.setParameterPlain("drive",second[0]); colour.setParameterPlain("bias",second[1]);
        colour.setParameterPlain("mix",second[2]); colour.setParameterPlain("trim",second[3]);
        if(toneA)toneA->onClick();
        check(prefix + "A restores all four original targets and retains PDC", nearTargets(first) && colour.getLatencySamples()==latency);
        if(toneB)toneB->onClick();
        check(prefix + "B restores all four edited targets", nearTargets(second));
        dry=dynamic_cast<juce::TextButton*>(findControl(*native,"colourDry"));
        if(dry)dry->onClick(); if(toneA)toneA->onClick(); if(toneB)toneB->onClick();
        check(prefix + "switching out of temporary DRY does not erase stored wet tone", nearTargets(second));
        colour.editorBeingDeleted(editor.get()); editor.reset();
        editor.reset(colour.createEditorAndMakeActive()); native=dynamic_cast<BuiltinEditor*>(editor.get());
        toneA=native?dynamic_cast<juce::TextButton*>(findControl(*native,"colourToneA")):nullptr;
        toneB=native?dynamic_cast<juce::TextButton*>(findControl(*native,"colourToneB")):nullptr;
        check(prefix + "reopening machine retains selected B and its targets", toneB && toneB->getToggleState() && nearTargets(second));
        if(toneA)toneA->onClick();
        check(prefix + "reopening machine retains alternate A", nearTargets(first));
        if(toneB)toneB->onClick(); colour.getStateInformation(state); restored.setStateInformation(state.getData(),int(state.getSize()));
        check(prefix + "session state remains CLR1 and saves selected tone only", state.getSize()==24 && colour.stateSaveSucceeded()
            && restored.stateWasAccepted() && std::abs(value(restored,"drive")-second[0])<1e-5f
            && std::abs(value(restored,"bias")-second[1])<1e-5f && std::abs(value(restored,"mix")-second[2])<1e-5f
            && std::abs(value(restored,"trim")-second[3])<1e-5f && restored.toneComparisonSelection()==0);
        if(native)check(prefix + "full A B panel renders",native->screenshot(directory.getChildFile("colour-ab-"+juce::String(factor)+"x.png")).isEmpty());

    }
    for (const auto mode : {SpectralProcessor::AnalysisMode::standard, SpectralProcessor::AnalysisMode::shortWindow,
                           SpectralProcessor::AnalysisMode::bassLong})
    {
        auto owner = std::make_unique<SpectralProcessor>(mode); auto& effect = *owner;
        effect.setRateAndBufferSizeDetails(48000, 256); effect.prepareToPlay(48000, 256);
        const auto prefix = effect.getName() + " starting settings: ";
        juce::MemoryBlock initial, opened; effect.getStateInformation(initial);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        effect.getStateInformation(opened);
        auto* start = native ? dynamic_cast<juce::TextButton*>(findControl(*native, "spectralStart")) : nullptr;
        check(prefix + "opening preserves exact state and identifies factory without writing", native && start
            && initial == opened && native->currentSpectralStart() == 1 && start->getWantsKeyboardFocus()
            && start->isVisible() && native->getLocalBounds().contains(start->getBounds())
            && start->getButtonText().contains(juce::String::fromUTF8("原厂")));
        if (!native) continue;
        const auto latency = effect.getLatencySamples();
        for (int setting = 2; setting <= 3; ++setting)
        {
            effect.setParameterPlain("mix", .4f); effect.setParameterPlain("delta", 1);
            const auto retainedMix = value(effect, "mix"), retainedDelta = value(effect, "delta");
            effect.setParameterPlain("frequencyBias", -5); effect.setParameterPlain("focusGainDb", 10);
            check(prefix + juce::String(setting) + "explicit setting writes real controls, preserves audition and PDC",
                native->applySpectralStart(setting) && native->currentSpectralStart() == setting
                && value(effect, "maxCut") == (setting == 2 ? 2 : 4) && value(effect, "frequencyBias") == 0
                && value(effect, "focusGainDb") == 0 && value(effect, "lowHz") < value(effect, "highHz")
                && value(effect, "mix") == retainedMix && value(effect, "delta") == retainedDelta && effect.getLatencySamples() == latency);
            juce::MemoryBlock saved; effect.getStateInformation(saved);
            auto recalled = std::make_unique<SpectralProcessor>(mode);
            recalled->setStateInformation(saved.getData(), int(saved.getSize()));
            BuiltinEditor reopened(*recalled); juce::MemoryBlock reopenedState; recalled->getStateInformation(reopenedState);
            check(prefix + juce::String(setting) + "independent state recall identifies actual values without new state fields",
                recalled->stateWasAccepted() && reopened.currentSpectralStart() == setting && saved == reopenedState
                && saved.getSize() == initial.getSize());
        }
        effect.setParameterPlain("focusHz", 1001);
        native->refreshSpectralStart();
        check(prefix + "one Hz hidden manual edit is custom rather than a stale preset label",
            native->currentSpectralStart() == 0 && start && start->getButtonText().contains(juce::String::fromUTF8("手动")));
        struct BandListener final : juce::AudioProcessorParameter::Listener
        {
            SpectralProcessor& effect; bool valid = true;
            explicit BandListener(SpectralProcessor& p) : effect(p) {}
            void parameterValueChanged(int, float) override { valid &= value(effect, "lowHz") < value(effect, "highHz"); }
            void parameterGestureChanged(int, bool) override {}
        } band(effect);
        effect.setParameterPlain("highHz", 1800); effect.setParameterPlain("lowHz", 1500);
        for (auto* parameter : effect.getParameters()) parameter->addListener(&band);
        const bool bandApplied = native->applySpectralStart(3);
        for (auto* parameter : effect.getParameters()) parameter->removeListener(&band);
        check(prefix + "every host parameter notification keeps a valid frequency band", bandApplied && band.valid);
        auto* dry = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralDry"));
        auto* back = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralReturn"));
        const auto auditionMix = value(effect, "mix"), auditionDelta = value(effect, "delta");
        if (dry) dry->onClick();
        const bool appliedDry = native->applySpectralStart(2);
        check(prefix + "choosing while listening dry preserves the real return record",
            appliedDry && value(effect, "mix") == 0 && value(effect, "delta") == 0 && back && back->isEnabled());
        if (back) back->onClick();
        check(prefix + "return restores only audition routing after new tuning", value(effect, "mix") == auditionMix
            && value(effect, "delta") == auditionDelta && value(effect, "maxCut") == 2);
        check(prefix + "factory recovers original tuning while keeping audition", native->applySpectralStart(1)
            && native->currentSpectralStart() == 1 && value(effect, "mix") == auditionMix && value(effect, "delta") == auditionDelta);
        {
            const auto profile = directory.getChildFile("spectral-tuning-" + juce::String(int(mode)) + ".asr");
            effect.setParameterPlain("maxCut", 3.75f); effect.setParameterPlain("focusGainDb", 7);
            juce::MemoryBlock beforeExport, afterExport; effect.getStateInformation(beforeExport);
            const bool saved = native->saveSpectralProfile(profile).isEmpty();
            effect.getStateInformation(afterExport);
            juce::MemoryBlock exported; const bool read = profile.loadFileAsData(exported);
            SpectralProcessor recalled(mode); recalled.setStateInformation(exported.getData(), int(exported.getSize()));
            check(prefix + "tuning export is bounded canonical state and never changes live audition", saved && read
                && exported.getSize() <= 56 && beforeExport == afterExport && recalled.stateWasAccepted()
                && value(recalled, "mix") == 1 && value(recalled, "delta") == 0 && value(recalled, "maxCut") == 3.75f);
            if (dry) dry->onClick();
            effect.setParameterPlain("maxCut", 1);
            const bool loaded = native->loadSpectralProfile(profile).isEmpty();
            check(prefix + "import while dry restores tuning without changing latency or return", loaded
                && value(effect, "maxCut") == 3.75f && value(effect, "focusGainDb") == 7
                && value(effect, "mix") == 0 && value(effect, "delta") == 0 && back && back->isEnabled()
                && effect.isPrepared() && effect.getLatencySamples() == latency);
            if (back) back->onClick();
            check(prefix + "return after import restores original audition and retains imported tuning",
                value(effect, "mix") == auditionMix && value(effect, "delta") == auditionDelta && value(effect, "maxCut") == 3.75f);
            const auto protectedProfile=directory.getChildFile("spectral-protected-"+juce::String(int(mode))+".asr");
            effect.setParameterPlain("protectLowHz",1000); effect.setParameterPlain("protectHighHz",4000);
            effect.setParameterPlain("protectEnabled",1);
            const bool protectionSaved=native->saveSpectralProfile(protectedProfile).isEmpty();
            if (dry) dry->onClick();
            effect.setParameterPlain("protectEnabled",0); effect.setParameterPlain("protectHighHz",6000);
            const bool protectionLoaded=native->loadSpectralProfile(protectedProfile).isEmpty();
            check(prefix+"protected tuning file restores range while preserving dry audition and latency",protectionSaved && protectionLoaded
                && protectedProfile.getSize()==68 && value(effect,"protectEnabled")==1 && value(effect,"protectLowHz")==1000
                && value(effect,"protectHighHz")==4000 && value(effect,"mix")==0 && value(effect,"delta")==0
                && effect.getLatencySamples()==latency && back && back->isEnabled());
            if (back) back->onClick();
            check(prefix+"legacy tuning file clears added protection controls",native->loadSpectralProfile(profile).isEmpty()
                && value(effect,"protectEnabled")==0 && value(effect,"protectLowHz")==2000 && value(effect,"protectHighHz")==6000);
            juce::MemoryBlock beforeInvalid, afterInvalid; effect.getStateInformation(beforeInvalid);
            const auto invalidFile = directory.getChildFile("spectral-invalid-" + juce::String(int(mode)) + ".asr");
            auto corrupted = exported; static_cast<uint8_t*>(corrupted.getData())[0] ^= 0xff;
            const bool wroteInvalid = invalidFile.replaceWithData(corrupted.getData(), corrupted.getSize());
            const bool rejected = native->loadSpectralProfile(invalidFile).isNotEmpty();
            effect.getStateInformation(afterInvalid);
            check(prefix + "invalid tuning file changes no live parameter", wroteInvalid && rejected && beforeInvalid == afterInvalid);
            auto extra = exported; const uint8_t suffix = 1; extra.append(&suffix, 1);
            check(prefix + "trailing data is rejected before changing live parameters",
                invalidFile.replaceWithData(extra.getData(), extra.getSize()) && native->loadSpectralProfile(invalidFile).isNotEmpty());
            SpectralProcessor wrongMode(mode == SpectralProcessor::AnalysisMode::standard
                ? SpectralProcessor::AnalysisMode::shortWindow : SpectralProcessor::AnalysisMode::standard);
            juce::MemoryBlock wrongBytes; wrongMode.getStateInformation(wrongBytes);
            const bool wroteWrong = invalidFile.replaceWithData(wrongBytes.getData(), wrongBytes.getSize());
            const bool wrongRejected = native->loadSpectralProfile(invalidFile).isNotEmpty();
            effect.getStateInformation(afterInvalid);
            check(prefix + "different analysis window cannot change prepared machine geometry", wroteWrong && wrongRejected
                && beforeInvalid == afterInvalid && effect.getLatencySamples() == latency);
            juce::MemoryBlock retainedExport;
            check(prefix + "save failure preserves existing tuning file", native->saveSpectralProfile(directory).isNotEmpty()
                && profile.loadFileAsData(retainedExport) && retainedExport == exported);
            native->spectralProfileNotice = juce::String::fromUTF8("已载入调音参数 · Mix / Delta 与分析窗口保持");
        }
        check(prefix + "actual compact panel with settings key renders", native->screenshot(directory.getChildFile(
            "spectral-start-" + juce::String(int(mode)) + ".png")).isEmpty());
        auto* details = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralDetails"));
        if (details) details->onClick();
        check(prefix + "settings key also remains clear of expanded controls", details && native->getHeight() == 426
            && start && start->getBounds().getBottom() < 107);
        auto* link = dynamic_cast<juce::Slider*>(findControl(*native, "stereoLink"));
        const auto mixBeforeLink = value(effect, "mix"), deltaBeforeLink = value(effect, "delta");
        check(prefix + "spectral LINK is an attached visible percent control in the response bank", link
            && link->getParentComponent()->isVisible() && link->getTextValueSuffix() == " %"
            && native->getLocalBounds().contains(native->getLocalArea(link, link->getLocalBounds()))
            && edit(*native, "stereoLink", 35) && std::abs(value(effect, "stereoLink") - 35) < .001f);
        const auto linkedProfile = directory.getChildFile("spectral-link-" + juce::String(int(mode)) + ".asr");
        const bool linkSaved = native->saveSpectralProfile(linkedProfile).isEmpty();
        edit(*native, "stereoLink", 80);
        check(prefix + "tuning file retains stereo link without changing dry audition or latency", linkSaved
            && linkedProfile.getSize() == 72 && native->loadSpectralProfile(linkedProfile).isEmpty()
            && std::abs(value(effect, "stereoLink") - 35) < .001f && value(effect, "mix") == mixBeforeLink
            && value(effect, "delta") == deltaBeforeLink && effect.getLatencySamples() == latency);
        check(prefix + "old tuning file restores fully linked detection", native->loadSpectralProfile(directory.getChildFile("spectral-tuning-" + juce::String(int(mode)) + ".asr")).isEmpty()
            && value(effect, "stereoLink") == 100);
        check(prefix + "stereo link faceplate renders without increasing the machine height", native->getHeight() == 426
            && native->screenshot(directory.getChildFile("spectral-link-" + juce::String(int(mode)) + ".png")).isEmpty());
        effect.editorBeingDeleted(editor.get()); editor.reset(); effect.releaseResources();
    }
    {
        auto protectionOwner=std::make_unique<SpectralProcessor>(); auto& effect=*protectionOwner;
        effect.prepareToPlay(48000,256);
        BuiltinEditor editor(effect);
        auto* surface=findControl(editor,"spectralProtectionPlot");
        auto* button=dynamic_cast<juce::TextButton*>(findControl(editor,"protectEnabled"));
        check("compact spectral protection has a separate toggle and visible screen handles",surface && surface->isVisible()
            && button && button->isVisible() && editor.getLocalBounds().contains(button->getBounds())
            && !surface->getBounds().intersects(button->getBounds()) && value(effect,"delta")==0);
        effect.setParameterPlain("protectEnabled",1);
        if(surface && button)
        {
            const auto time=juce::Time::getCurrentTime();
            juce::Point<float> down(float(surface->getWidth())*float(std::log(100.)/std::log(1000.))-6.f,float(surface->getHeight()-7));
            auto event=[&](juce::Point<float> point) { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,surface,surface,time,down,time,1,point!=down); };
            const auto moved = down.translated(24, 0);
            surface->mouseDown(event(down)); surface->mouseDrag(event(moved));
            const auto actualLow=value(effect,"protectLowHz");
            const float expected=float(std::round(2000.*std::pow(1000.,24./surface->getWidth())));
            check("off-centre protection drag preserves the grab offset and changes frequency before release",std::abs(actualLow-expected)<=1
                && actualLow<value(effect,"protectHighHz") && value(effect,"delta")==0 && effect.getLatencySamples()==2048);
            surface->mouseUp(event(moved));
            surface->keyPressed(juce::KeyPress(juce::KeyPress::endKey));
            const auto high=value(effect,"protectHighHz");
            check("protection keyboard chooses and adjusts the upper boundary",surface->keyPressed(juce::KeyPress(juce::KeyPress::rightKey))
                && value(effect,"protectHighHz")>high && value(effect,"protectLowHz")==actualLow);
            check("protected compact fascia renders actual parameter range",editor.screenshot(directory.getChildFile("spectral-protection-compact.png")).isEmpty());
            auto* details=dynamic_cast<juce::TextButton*>(findControl(editor,"spectralDetails"));
            if(details) details->onClick();
            check("protected advanced fascia keeps bounds controls on its reduction screen",editor.getLocalBounds().contains(button->getBounds())
                && editor.screenshot(directory.getChildFile("spectral-protection-advanced.png")).isEmpty());
        }
    }
    {
        auto focusOwner = std::make_unique<SpectralProcessor>(); auto& effect = *focusOwner;
        effect.setRateAndBufferSizeDetails(48000, 256); effect.prepareToPlay(48000, 256);
        BuiltinEditor editor(effect);
        auto* surface = findControl(editor, "spectralFocusPlot");
        auto* details = dynamic_cast<juce::TextButton*>(findControl(editor, "spectralDetails"));
        check("focus LCD control exists, stays hidden on compact fascia", surface && !surface->isVisible() && surface->getWantsKeyboardFocus());
        if (details) details->onClick();
        check("focus LCD control occupies the shared shallow target screen", surface && surface->isVisible()
            && surface->getBounds() == editor.spectralLayout().focus && editor.getHeight() == 426);
        if (surface)
        {
            auto parameter = [&](const juce::String& id) -> juce::RangedAudioParameter*
            { for (auto* p : effect.getParameters()) if (auto* r = dynamic_cast<juce::RangedAudioParameter*>(p); r && r->getParameterID() == id) return r; return nullptr; };
            struct Gestures final : juce::AudioProcessorParameter::Listener
            {
                int active = 0, starts = 0, ends = 0; bool valid = true;
                void parameterValueChanged(int, float) override {}
                void parameterGestureChanged(int, bool begin) override
                { active += begin ? 1 : -1; starts += begin; ends += !begin; valid &= active >= 0; }
            } gestures;
            for (auto* p : effect.getParameters()) p->addListener(&gestures);
            const auto time = juce::Time::getCurrentTime();
            const auto focusArea = editor.spectralLayout().focusPlot - surface->getPosition().toFloat();
            const auto pointAt = [&](double hz, float gain)
            { return juce::Point<float>(focusArea.getX()+focusArea.getWidth()*float(std::log(hz/20.)/std::log(1000.)),
                focusArea.getCentreY()-gain*focusArea.getHeight()/24); };
            const float nodeX = pointAt(1000,0).x;
            juce::Point<float> down = pointAt(1000,0);
            auto event = [&](juce::Point<float> point, int modifiers = juce::ModifierKeys::leftButtonModifier)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, juce::ModifierKeys(modifiers),
                1, 0, 0, 0, 0, surface, surface, time, down, time, 1, point != down); };
            juce::MemoryBlock before, after; effect.getStateInformation(before);
            surface->mouseDown(event({70, 46})); surface->mouseDrag(event({200, 30})); surface->mouseUp(event({200, 30}));
            effect.getStateInformation(after);
            check("focus background press and unarmed drag preserve exact state", before == after && gestures.starts == 0);
            surface->mouseDown(event(down, juce::ModifierKeys::rightButtonModifier)); surface->mouseDrag(event(down.translated(100, -36))); surface->mouseUp(event(down));
            effect.getStateInformation(after);
            check("focus right click cannot begin or edit a tuning gesture", before == after && gestures.starts == 0);
            surface->mouseDown(event(down)); surface->mouseDrag(event(down));
            check("focus grab has no initial frequency or gain jump", value(effect, "focusHz") == 1000 && value(effect, "focusGainDb") == 0 && gestures.active == 2);
            surface->mouseDrag(event(down.translated(100, -36)));
            const auto diagonalHz = value(effect, "focusHz");
            surface->mouseDrag(event(down.translated(0, -36)));
            check("focus returning across the starting column restores frequency only",
                diagonalHz > 1000 && value(effect, "focusHz") == 1000 && value(effect, "focusGainDb") == 6);
            surface->mouseDrag(event(down.translated(100, 0)));
            check("focus returning across the starting row restores gain only",
                value(effect, "focusHz") == diagonalHz && value(effect, "focusGainDb") == 0);
            surface->mouseDrag(event(down)); effect.getStateInformation(after);
            check("returning the point to its grab position restores the original state within the same gesture",
                before == after && gestures.active == 2 && gestures.starts == 2);
            surface->mouseDrag(event(down.translated(100, -36))); surface->mouseUp(event(down.translated(100, -36)));
            const auto editedHz = value(effect, "focusHz");
            check("focus drag applies logarithmic frequency and relative six pixel per dB gain", std::abs(editedHz - 1000 * std::pow(1000., 100. / focusArea.getWidth())) < 1
                && value(effect, "focusGainDb") == 6 && gestures.active == 0 && gestures.starts == 2 && gestures.ends == 2);
            auto* gainKnob = dynamic_cast<juce::Slider*>(findControl(editor, "focusGainDb"));
            check("focus graph edit immediately updates attached real gain knob", gainKnob && std::abs(gainKnob->getValue() - 6) < 1e-4);
            juce::MouseWheelDetails wheel{}; wheel.deltaY = 120.f / 512.f;
            const auto wheelStarts = gestures.starts;
            surface->mouseWheelMove(event({nodeX, focusArea.getCentreY()}), wheel);
            check("focus Windows notch changes about quarter octave with balanced host gesture", std::abs(value(effect, "focusWidthOct") - 1.23f) < 1e-5f
                && value(effect, "focusHz") == editedHz && value(effect, "focusGainDb") == 6
                && gestures.starts == wheelStarts + 1 && gestures.starts == gestures.ends);
            wheel.isReversed = true; surface->mouseWheelMove(event({nodeX, focusArea.getCentreY()}), wheel);
            check("focus reversed wheel preserves physical direction convention", std::abs(value(effect, "focusWidthOct") - 1) < .01f);
            wheel.isReversed = false; surface->mouseWheelMove(event({nodeX, focusArea.getCentreY()}), wheel);
            check("focus keyboard adjusts actual sensitivity", surface->keyPressed(juce::KeyPress(juce::KeyPress::downKey))
                && value(effect, "focusGainDb") == 5.75f);
            const auto priorWidth = value(effect, "focusWidthOct");
            check("focus keyboard bandwidth key edits existing oct parameter", surface->keyPressed(juce::KeyPress(']', juce::ModifierKeys(), ']'))
                && value(effect, "focusWidthOct") == priorWidth + .25f);
            effect.getStateInformation(after); SpectralProcessor recalled; recalled.setStateInformation(after.getData(), int(after.getSize()));
            check("focus graph gesture uses existing SRP3 state and independent recall", effect.stateSaveSucceeded() && recalled.stateWasAccepted()
                && after.getSize() == 56 && value(recalled, "focusHz") == editedHz && value(recalled, "focusGainDb") == 5.75f
                && value(recalled, "focusWidthOct") == priorWidth + .25f);
            check("focus graph leaves range, bias, audition and local latency unchanged", value(effect, "lowHz") == 200
                && value(effect, "highHz") == 12000 && value(effect, "frequencyBias") == 0 && value(effect, "mix") == 1
                && value(effect, "delta") == 0 && effect.getLatencySamples() == 2048);
            // A fixed input is rendered through the production DSP after native UI edits.
            // Compare negative and positive detector weighting, not perceived sound quality.
            effect.setParameterPlain("focusHz", 3000); effect.setParameterPlain("depth", .05f); effect.setParameterPlain("maxCut", 12);
            auto renderEnergy = [&](float gain)
            {
                effect.setParameterPlain("focusGainDb", gain);
                effect.prepareToPlay(48000, 256);
                juce::AudioBuffer<float> audio(2, 256); juce::MidiBuffer midi; double energy = 0;
                for (int block = 0; block < 180; ++block)
                {
                    for (int n = 0; n < 256; ++n)
                    { const float v = .1f * float(std::sin(juce::MathConstants<double>::twoPi * 3000 * (block * 256 + n) / 48000)); audio.setSample(0, n, v); audio.setSample(1, n, -v); }
                    effect.processBlock(audio, midi);
                    if (block >= 120) for (int n = 0; n < 256; ++n) energy += double(audio.getSample(0, n)) * audio.getSample(0, n);
                }
                return energy;
            };
            const double protectedEnergy = renderEnergy(-6);
            // Drag the actual node upward by 72px to change -6 to +6 dB.
            down = pointAt(3000,-6);
            const auto depthBeforeDrag = value(effect, "depth");
            surface->mouseDown(event(down)); surface->mouseDrag(event(down.translated(0, -72))); surface->mouseUp(event(down));
            check("focus real graph action sets +6 sensitivity without touching actual depth", std::abs(value(effect, "focusGainDb") - 6) < 1e-5f
                && std::abs(depthBeforeDrag - .05f) < 1e-7f && value(effect, "depth") == depthBeforeDrag);
            const double sensitiveEnergy = renderEnergy(value(effect, "focusGainDb"));
            auto* focusEvidence = new juce::DynamicObject();
            focusEvidence->setProperty("gestureGainDb", double(value(effect, "focusGainDb")));
            focusEvidence->setProperty("depthBeforeDrag", double(depthBeforeDrag)); focusEvidence->setProperty("depthAfterDrag", double(value(effect, "depth")));
            focusEvidence->setProperty("negativeSensitivityEnergy", protectedEnergy); focusEvidence->setProperty("positiveSensitivityEnergy", sensitiveEnergy);
            focusEvidence->setProperty("latencyFrames", effect.getLatencySamples()); focusInteractionEvidence = juce::var(focusEvidence);
            check("focus native graph setting yields stronger actual steady PCM attenuation", std::isfinite(sensitiveEnergy)
                && sensitiveEnergy > 0 && sensitiveEnergy < protectedEnergy * .9 && effect.getLatencySamples() == 2048);
            check("focus LCD with real processed reduction renders", editor.screenshot(directory.getChildFile("spectral-focus-direct.png")).isEmpty());
            down = pointAt(3000,6);
            surface->mouseDown(event(down));
            if (details) details->onClick();
            check("focus hiding detailed fascia balances in-flight host gestures", gestures.active == 0 && gestures.valid && !surface->isVisible());
            if (details) details->onClick();
            effect.setParameterPlain("focusHz", 20000); effect.prepareToPlay(8000, 256);
            effect.getStateInformation(before); editor.screenshot(directory.getChildFile("spectral-focus-outside-nyquist.png")); effect.getStateInformation(after);
            check("focus low-rate rendering preserves an offscreen centre and exact state", before == after && value(effect, "focusHz") == 20000);
            down = {focusArea.getRight(), pointAt(3000,6).y}; surface->mouseDown(event(down)); surface->mouseDrag(event(down.translated(0, -6))); surface->mouseUp(event(down));
            check("focus vertical-only offscreen drag changes gain without changing centre", value(effect, "focusHz") == 20000 && std::abs(value(effect, "focusGainDb") - 7) < 1e-5f);
            check("focus right key leaves offscreen actual centre intact", surface->keyPressed(juce::KeyPress(juce::KeyPress::rightKey)) && value(effect, "focusHz") == 20000);
            effect.setParameterPlain("focusGainDb", 6);
            down = {focusArea.getRight(), pointAt(3000,6).y}; surface->mouseDown(event(down)); surface->mouseDrag(event(down.translated(-10, 0))); surface->mouseUp(event(down));
            check("focus explicit low-rate movement clamps to visible Nyquist", value(effect, "focusHz") <= 4000 && value(effect, "focusHz") >= 20 && gestures.active == 0);
            effect.setParameterPlain("focusHz", 1000); effect.prepareToPlay(48000, 256); down = pointAt(1000,6); surface->mouseDown(event(down));
            const auto moved = down.translated(20, -6); surface->mouseDrag(event(moved));
            const auto hzBeforeShift = value(effect, "focusHz"), gainBeforeShift = value(effect, "focusGainDb");
            const int fineModifiers = juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier;
            surface->mouseDrag(event(moved, fineModifiers));
            check("focus enabling fine drag at unchanged mouse position cannot jump", value(effect, "focusHz") == hzBeforeShift && value(effect, "focusGainDb") == gainBeforeShift);
            surface->mouseDrag(event(moved.translated(10, -6), fineModifiers));
            check("focus fine drag uses new anchor and tenfold precision", value(effect, "focusHz") > hzBeforeShift
                && std::abs(value(effect, "focusHz") - hzBeforeShift * std::pow(1000., 1. / focusArea.getWidth())) < 1
                && std::abs(value(effect, "focusGainDb") - gainBeforeShift - .1f) < .011f);
            surface->mouseDrag(event(moved, fineModifiers));
            check("focus fine drag returns to the Shift anchor on both axes",
                value(effect, "focusHz") == hzBeforeShift && value(effect, "focusGainDb") == gainBeforeShift);
            surface->mouseDrag(event(moved.translated(10, -6), fineModifiers));
            const auto hzBeforeRelease = value(effect, "focusHz"), gainBeforeRelease = value(effect, "focusGainDb");
            surface->mouseDrag(event(moved.translated(10, -6)));
            check("focus releasing Shift cannot rescale previous movement", value(effect, "focusHz") == hzBeforeRelease && value(effect, "focusGainDb") == gainBeforeRelease);
            effect.releaseResources(); editor.refreshSpectralDisplay();
            check("focus rate change ends host gestures before next movement", gestures.active == 0 && gestures.valid);
            const auto gainBeforeHome = value(effect, "focusGainDb");
            const auto hzBeforeHome = value(effect, "focusHz"), widthBeforeHome = value(effect, "focusWidthOct");
            check("focus Home neutralises sensitivity without resetting centre or width", gainBeforeHome != 0 && surface->keyPressed(juce::KeyPress(juce::KeyPress::homeKey))
                && value(effect, "focusGainDb") == 0 && value(effect, "focusHz") == hzBeforeHome && value(effect, "focusWidthOct") == widthBeforeHome);
            check("focus all completed host gestures balance", gestures.active == 0 && gestures.valid && gestures.starts == gestures.ends);
            for (auto* p : effect.getParameters()) p->removeListener(&gestures);
        }
    }
    {
        auto shortOwner = std::make_unique<SpectralProcessor>(SpectralProcessor::AnalysisMode::shortWindow);
        auto& effect = *shortOwner;
        effect.setRateAndBufferSizeDetails(48000, 256); effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        check("short-window actual processor uses shared native controls and independently expected local latency",
            native && effect.isPrepared() && effect.getLatencySamples() == 1024
            && edit(*native, "depth", .45) && std::abs(value(effect, "depth") - .45f) < 1e-4f);
        check("short-window native face renders its actual mode without device playback", native
            && native->screenshot(directory.getChildFile("spectral-short-front-panel.png")).isEmpty());
        editor.reset(); effect.releaseResources();
    }
    {
        auto effectOwner = std::make_unique<SpectralProcessor>();
        auto& effect = *effectOwner;
        effect.setRateAndBufferSizeDetails(48000, 256); effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        check("spectral actual processor uses native panel", native != nullptr);
        if (native)
        {
            auto* details = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralDetails"));
            auto* hiddenMix = dynamic_cast<juce::Slider*>(findControl(*native, "mix"));
            auto* primaryDepth = dynamic_cast<juce::Slider*>(findControl(*native, "depth"));
            auto* limit = dynamic_cast<juce::Slider*>(findControl(*native, "maxCut"));
            auto* selectivity = dynamic_cast<juce::Slider*>(findControl(*native, "selectivity"));
            check("spectral daily percentage accepts the same unit it displays and preserves invalid input", primaryDepth
                && primaryDepth->getTextFromValue(.35) == "35.0 %"
                && std::abs(primaryDepth->getValueFromText("50")-.5)<1e-5
                && std::abs(primaryDepth->getValueFromText("25 %")-.25)<1e-5
                && primaryDepth->getValueFromText("??") == primaryDepth->getValue());
            check("spectral starts with one depth dial and retained hidden attachments", details
                && limit && !limit->getParentComponent()->isVisible() && selectivity && !selectivity->getParentComponent()->isVisible()
                && native->getHeight() == 426 && primaryDepth && primaryDepth->getParentComponent()->isVisible()
                && hiddenMix && !hiddenMix->getParentComponent()->isVisible()
                && native->screenshot(directory.getChildFile("spectral-front-panel.png")).isEmpty());
            juce::MemoryBlock beforeDisclosure, afterDisclosure;
            effect.getStateInformation(beforeDisclosure);
            const auto latencyBefore = effect.getLatencySamples();
            if (details) for (int i = 0; i < 20; ++i) details->onClick();
            effect.getStateInformation(afterDisclosure);
            check("spectral repeated disclosure preserves exact processor state and latency", details
                && beforeDisclosure == afterDisclosure && effect.getLatencySamples() == latencyBefore
                && native->getHeight() == 426);
            edit(*native, "mix", .4);
            check("spectral hidden mix remains attached and is disclosed as adjusted", hiddenMix
                && std::abs(value(effect, "mix") - .4f) < 1e-6f
                && native->screenshot(directory.getChildFile("spectral-front-panel-adjusted.png")).isEmpty()
                && details && details->getButtonText().contains(juce::String::fromUTF8("已调整")));
            edit(*native, "mix", 1);
            if (details) details->onClick();
            check("spectral disclosure reveals all original controls in the same shallow chassis", details
                && native->getHeight() == 426 && hiddenMix && hiddenMix->getParentComponent()->isVisible());
            auto* bias = dynamic_cast<juce::Slider*>(findControl(*native, "frequencyBias"));
            check("native spectral frequency bias edits actual processor with explicit unit", bias && edit(*native, "frequencyBias", 3)
                && std::abs(value(effect, "frequencyBias") - 3) < 1e-6f && bias->getTextValueSuffix() == " dB/oct");
            juce::MemoryBlock biasedState; effect.getStateInformation(biasedState); auto biasedRecall = std::make_unique<SpectralProcessor>();
            biasedRecall->setStateInformation(biasedState.getData(), int(biasedState.getSize()));
            check("native frequency bias persists in independent recalled processor", effect.stateSaveSucceeded() && biasedRecall->stateWasAccepted()
                && std::abs(value(*biasedRecall, "frequencyBias") - 3) < 1e-6f);
            check("spectral bias control fits clear of sensitivity and reduction displays", bias
                && !bias->getParentComponent()->getBounds().intersects(native->spectralLayout().focus)
                && !bias->getParentComponent()->getBounds().intersects(native->spectralLayout().reduction)
                && native->screenshot(directory.getChildFile("spectral-frequency-bias.png")).isEmpty());
            check("native focus controls parse Hz oct and dB into actual processor", enterText(*native, "focusHz", "3kHz")
                && enterText(*native, "focusWidthOct", "1.5 oct") && enterText(*native, "focusGainDb", "+6 dB")
                && value(effect, "focusHz") == 3000 && value(effect, "focusWidthOct") == 1.5f && value(effect, "focusGainDb") == 6);
            bool focusFits = true;
            for (const auto* id : {"focusHz", "focusWidthOct", "focusGainDb"})
            {
                const auto* control = findControl(*native, id);
                focusFits &= control && !control->getParentComponent()->getBounds().intersects(native->spectralLayout().focus)
                    && !control->getParentComponent()->getBounds().intersects(native->spectralLayout().reduction);
            }
            check("all focus controls fit clear of separate target and live displays", focusFits
                && native->screenshot(directory.getChildFile("spectral-focus-positive.png")).isEmpty());
            juce::MemoryBlock focusState; effect.getStateInformation(focusState);
            auto focusRecall = std::make_unique<SpectralProcessor>();
            focusRecall->setStateInformation(focusState.getData(), int(focusState.getSize()));
            check("native focus edits survive recalled real SRP3 processor", effect.stateSaveSucceeded() && focusRecall->stateWasAccepted()
                && focusState.getSize() == 56 && value(*focusRecall, "focusHz") == 3000
                && value(*focusRecall, "focusWidthOct") == 1.5f && value(*focusRecall, "focusGainDb") == 6);
            PluginLibrary focusLibrary;
            auto focusGraph = std::make_unique<ProcessGraph>(); focusGraph->protection = false;
            auto focusSlot = focusLibrary.builtin("spectral-resonance");
            focusSlot->processor->setStateInformation(focusState.getData(), int(focusState.getSize()));
            focusGraph->lanes[0]->slots.push_back(std::move(focusSlot));
            juce::String focusError; const auto focusDocument = focusGraph->session(&focusError);
            auto recalledGraph = std::make_unique<ProcessGraph>();
            const bool focusLoaded = focusError.isEmpty() && recalledGraph->loadSession(focusDocument, focusLibrary).isEmpty()
                && !recalledGraph->hasMissing() && recalledGraph->prepare(48000, 256).isEmpty();
            check("native spectral focus state loads through ordinary system processing graph", focusLoaded);
            focusRecall->prepareToPlay(48000, 256);
            juce::AudioBuffer<float> original(2, 256), graphOutput(2, 256), directOutput(2, 256); juce::MidiBuffer focusMidi;
            double focusGraphError = 0;
            if (focusLoaded) for (int block = 0; block < 64; ++block)
            {
                for (int n = 0; n < 256; ++n)
                {
                    const float sample = float(.2 * std::sin(juce::MathConstants<double>::twoPi * 3000 * (block * 256 + n) / 48000.));
                    original.setSample(0, n, sample); original.setSample(1, n, -.5f * sample);
                }
                directOutput.makeCopyOf(original); focusRecall->processBlock(directOutput, focusMidi);
                recalledGraph->process(original.getArrayOfReadPointers(), 2, graphOutput.getArrayOfWritePointers(), 2, 256);
                for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
                    focusGraphError = std::max(focusGraphError, std::abs(double(graphOutput.getSample(c, n)) - directOutput.getSample(c, n)));
            }
            check("SRP3 actual graph PCM matches direct recalled processor with identical PDC", focusLoaded
                && recalledGraph->pdcLatency == 2048 && focusGraphError == 0);
            edit(*native, "focusGainDb", -6);
            check("negative sensitivity view renders", native->screenshot(directory.getChildFile("spectral-focus-negative.png")).isEmpty());
            edit(*native, "focusHz", 1000); edit(*native, "focusWidthOct", 1); edit(*native, "focusGainDb", 0);
            edit(*native, "frequencyBias", 0);
            check("spectral depth and processing band edit real parameters", edit(*native, "depth", .6) && edit(*native, "lowHz", 1500)
                && edit(*native, "highHz", 8000) && std::abs(value(effect, "depth") - .6f) < 1e-4f
                && std::abs(value(effect, "lowHz") - 1500) < .01f && std::abs(value(effect, "highHz") - 8000) < .01f);
            auto* delta = dynamic_cast<juce::Button*>(findControl(*native, "delta"));
            if (delta) delta->setToggleState(true, juce::sendNotificationSync);
            check("delta monitoring button controls DSP parameter", delta && value(effect, "delta") == 1);
            juce::MemoryBlock state; effect.getStateInformation(state);
            auto restoredOwner = std::make_unique<SpectralProcessor>();
            auto& restored = *restoredOwner;
            restored.setStateInformation(state.getData(), int(state.getSize()));
            check("spectral edited band and delta persist", effect.stateSaveSucceeded() && restored.stateWasAccepted()
                && value(restored, "delta") == 1 && std::abs(value(restored, "highHz") - 8000) < .01f);
            check("spectral prepared panel renders actual controls", native->screenshot(directory.getChildFile("spectral.png")).isEmpty());
            const auto empty = effect.reductionDisplay();
            check("spectral display waits for actual processing frames", empty.frames == 0 && empty.sampleRate == 48000);
            juce::AudioBuffer<float> signal(2, 256); juce::MidiBuffer midi;
            for (int block = 0; block < 80; ++block)
            {
                for (int n = 0; n < 256; ++n)
                {
                    const float sample = .2f * std::sin(float(juce::MathConstants<double>::twoPi * 3000 * (block * 256 + n) / 48000));
                    signal.setSample(0, n, sample); signal.setSample(1, n, -sample);
                }
                effect.processBlock(signal, midi);
            }
            const auto measured = effect.reductionDisplay();
            const size_t expectedBand = size_t(std::floor(std::log(3000.0 / 20) / std::log(1000.0) * SpectralProcessor::displayBands));
            bool bounded = true;
            for (float cut : measured.cutDb) bounded &= std::isfinite(cut) && cut >= 0 && cut <= value(effect, "maxCut");
            const auto strongest = size_t(std::max_element(measured.cutDb.begin(), measured.cutDb.end()) - measured.cutDb.begin());
            check("actual opposite-polarity resonance maps to correct logarithmic band", measured.frames == 40 && strongest == expectedBand
                && measured.cutDb[expectedBand] > 2.8f && bounded);
            check("actual spectral gain reduction panel renders", native->screenshot(directory.getChildFile("spectral-live-reduction.png")).isEmpty());
            auto* compareDry = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralDry"));
            auto* compareReturn = dynamic_cast<juce::TextButton*>(findControl(*native, "spectralReturn"));
            edit(*native, "mix", .65);
            if (compareDry) { compareDry->onClick(); compareDry->onClick(); }
            check("spectral dry comparison disables Delta and writes actual zero Mix", compareDry && compareReturn
                && value(effect, "mix") == 0 && value(effect, "delta") == 0 && compareReturn->isEnabled());
            if (details) details->onClick();
            check("spectral collapsing during dry comparison retains its return snapshot", details
                && native->getHeight() == 426 && compareReturn && compareReturn->isEnabled()
                && native->screenshot(directory.getChildFile("spectral-front-panel-dry.png")).isEmpty());
            effect.getStateInformation(state); restored.setStateInformation(state.getData(), int(state.getSize()));
            check("saving during dry comparison honestly captures audible parameter targets", effect.stateSaveSucceeded()
                && restored.stateWasAccepted() && value(restored, "mix") == 0 && value(restored, "delta") == 0);
            double dryError = 0;
            for (int block = 0; block < 20; ++block)
            {
                for (int n = 0; n < 256; ++n)
                {
                    const float sample = .2f * std::sin(float(juce::MathConstants<double>::twoPi * 3000 * ((80 + block) * 256 + n) / 48000));
                    signal.setSample(0, n, sample); signal.setSample(1, n, -sample);
                }
                effect.processBlock(signal, midi);
                if (block >= 12) for (int n = 0; n < 256; ++n)
                {
                    const float expected = .2f * std::sin(float(juce::MathConstants<double>::twoPi * 3000 * ((80 + block) * 256 + n - SpectralProcessor::fftSize) / 48000));
                    dryError = std::max(dryError, double(std::abs(signal.getSample(0, n) - expected)));
                    dryError = std::max(dryError, double(std::abs(signal.getSample(1, n) + expected)));
                }
            }
            check("native dry action produces delayed original PCM after smoothing without changing PDC", dryError < 2e-6 && effect.getLatencySamples() == 2048);
            check("spectral dry comparison view renders honest saved-setting notice", native->screenshot(directory.getChildFile("spectral-dry-comparison.png")).isEmpty());
            if (compareReturn) compareReturn->onClick();
            check("return restores previous fractional Mix and Delta despite repeated dry click", std::abs(value(effect, "mix") - .65f) < 1e-6f
                && value(effect, "delta") == 1 && compareReturn && !compareReturn->isEnabled());
            if (compareDry) compareDry->onClick();
            edit(*native, "mix", .4); edit(*native, "mix", 0);
            if (compareReturn) compareReturn->onClick();
            check("manual Mix change and return to zero invalidate old comparison snapshot", value(effect, "mix") == 0 && value(effect, "delta") == 0
                && compareReturn && !compareReturn->isEnabled());
            edit(*native, "mix", 1); if (delta) delta->setToggleState(false, juce::sendNotificationSync);
            const auto beforeNeutral = effect.reductionDisplay();
            const auto heldCut = effect.maximumObservedCutDb();
            const double timeSamples = 48000.0 * value(effect, "release") * .001;
            const double decay = std::exp(-SpectralProcessor::hopSize / timeSamples);
            const auto silentHop = [&]
            {
                for (int n = 0; n < SpectralProcessor::hopSize; n += signal.getNumSamples())
                {
                    signal.clear();
                    effect.processBlock(signal, midi);
                }
            };
            const bool zeroed = edit(*native, "depth", 0);
            silentHop();
            const auto releasing = effect.reductionDisplay();
            bool followsRelease = zeroed && value(effect, "depth") == 0 && beforeNeutral.cutDb[expectedBand] > 2.8f
                && releasing.frames == beforeNeutral.frames + 1 && heldCut == effect.maximumObservedCutDb();
            for (size_t i = 0; i < releasing.cutDb.size(); ++i)
                followsRelease &= std::abs(releasing.cutDb[i] - beforeNeutral.cutDb[i] * decay) < 2e-5;
            check("zero depth releases each displayed cut at the configured rate on the next hop", followsRelease);
            native->refreshSpectralDisplay();
            check("spectral release panel renders", native->screenshot(directory.getChildFile("spectral-releasing.png")).isEmpty());
            // Even a 12 dB cut falls below the envelope floor within 20 time constants.
            for (int hop = 0; hop < int(std::ceil(20 * timeSamples / SpectralProcessor::hopSize)); ++hop) silentHop();
            const auto neutral = effect.reductionDisplay();
            check("zero depth settles to exact zero across the display and preserves peak hold",
                neutral.frames > releasing.frames && heldCut == effect.maximumObservedCutDb()
                && std::all_of(neutral.cutDb.begin(), neutral.cutDb.end(), [](float cut) { return cut == 0; }));
            native->refreshSpectralDisplay();
            check("spectral settled panel renders", native->screenshot(directory.getChildFile("spectral-settled.png")).isEmpty());
            effect.releaseResources();
            check("released processor no longer advertises active display rate", effect.reductionDisplay().sampleRate == 0);
            effect.prepareToPlay(96000, 256);
            effect.setParameterPlain("lowHz", 20);
            effect.setParameterPlain("highHz", 12000);
            check("prepared 96k native band and actual latency render", native->screenshot(directory.getChildFile("spectral-96k-band.png")).isEmpty());
            check("reprepare clears old spectral display history and rate", effect.reductionDisplay().frames == 0 && effect.reductionDisplay().sampleRate == 96000);
            edit(*native, "highHz", 1000); edit(*native, "lowHz", 4000); effect.getStateInformation(state);
            check("crossed band cannot save misleading valid state", !effect.stateSaveSucceeded() && state.getSize() == 0);
            check("crossed band warning view renders", native->screenshot(directory.getChildFile("spectral-invalid-band.png")).isEmpty());
        }
    }
    {
        auto persistentOwner = std::make_unique<SpectralProcessor>();
        auto& persistent = *persistentOwner;
        persistent.setParameterPlain("mix", .37f);
        persistent.setParameterPlain("delta", 1);
        std::unique_ptr<juce::AudioProcessorEditor> editor(persistent.createEditorAndMakeActive());
        auto* dry = editor ? dynamic_cast<juce::TextButton*>(findControl(*editor, "spectralDry")) : nullptr;
        const bool hadDry = dry != nullptr;
        if (dry) dry->onClick();
        juce::MemoryBlock open, closed; persistent.getStateInformation(open);
        persistent.editorBeingDeleted(editor.get()); editor.reset(); persistent.getStateInformation(closed);
        check("closing spectral editor never silently restores precomparison settings", hadDry && open == closed
            && value(persistent, "mix") == 0 && value(persistent, "delta") == 0);
        editor.reset(persistent.createEditorAndMakeActive());
        auto* restore = editor ? dynamic_cast<juce::TextButton*>(findControl(*editor, "spectralReturn")) : nullptr;
        check("reopened saved dry state has no fabricated return history", restore && !restore->isEnabled());
        if (restore) restore->onClick();
        check("return without history leaves persisted dry parameters unchanged", value(persistent, "mix") == 0 && value(persistent, "delta") == 0);
        persistent.editorBeingDeleted(editor.get());
    }
    {
        ColorProcessor colour; colour.setRateAndBufferSizeDetails(48000, 256); colour.prepareToPlay(48000, 256);
        colour.setParameterPlain("trim", -3);
        std::unique_ptr<juce::AudioProcessorEditor> editor(colour.createEditorAndMakeActive());
        auto* native = dynamic_cast<BuiltinEditor*>(editor.get());
        auto* measure = dynamic_cast<juce::TextButton*>(findControl(*editor, "measureRms"));
        auto* apply = dynamic_cast<juce::TextButton*>(findControl(*editor, "applyRms"));
        check("RMS panel starts with explicit measurement and no apply", measure && apply && measure->isEnabled() && !apply->isEnabled());
        // Independent output oracle: the window and input phase come from the public
        // latency and sample timeline, not the processor's measurement accumulators.
        auto capture = [&](double amplitude, int blockSize, bool invalidInput = false)
        {
            ColorProcessor::LevelMatch result;
            const int settle = 24000 + 2 * colour.getLatencySamples(), end = settle + 48000;
            double dryEnergy = 0, wetEnergy = 0;
            juce::MidiBuffer midi;
            if (measure) measure->onClick();
            for (int start = 0; start < end; start += blockSize)
            {
                const int count = std::min(blockSize, end - start);
                juce::AudioBuffer<float> buffer(2, count);
                for (int ch = 0; ch < 2; ++ch)
                    for (int n = 0; n < count; ++n)
                        buffer.setSample(ch, n, float(amplitude * (ch ? .7 : 1.0) * std::sin(juce::MathConstants<double>::twoPi * (ch ? 571 : 997) * (start + n) / 48000.0)));
                if (invalidInput && start == 0) buffer.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
                colour.processBlock(buffer, midi);
                for (int n = 0; n < count; ++n)
                    if (start + n >= settle)
                        for (int ch = 0; ch < 2; ++ch)
                        {
                            const double dry = float(amplitude * (ch ? .7 : 1.0) * std::sin(juce::MathConstants<double>::twoPi * (ch ? 571 : 997) * (start + n - colour.getLatencySamples()) / 48000.0));
                            dryEnergy += dry * dry;
                            const double wet = buffer.getSample(ch, n); wetEnergy += wet * wet;
                        }
            }
            colour.readLevelMatch(result);
            return std::tuple(result, std::sqrt(dryEnergy / 96000), std::sqrt(wetEnergy / 96000));
        };
        const auto [known, dry, wet] = capture(.2, 257);
        check("RMS known -3 dB trim measures aligned full output", known.issue == ColorProcessor::MatchIssue::none
            && std::abs(known.correctionDb - 3) < 1e-5 && std::abs(known.dryRms - dry) < 1e-12 && std::abs(known.wetRms - wet) < 1e-12);
        check("RMS measurement leaves actual trim unchanged", value(colour, "trim") == -3);
        if (native) native->screenshot(directory.getChildFile("colour-rms-suggestion.png"));
        check("RMS completed suggestion enables explicit Apply", apply && apply->isEnabled());
        if (apply) apply->onClick();
        check("RMS Apply updates actual trim and invalidates old suggestion", std::abs(value(colour, "trim")) < 1e-5 && !colour.levelMatchIsCurrent(known) && apply && !apply->isEnabled());
        const auto [matched, d2, w2] = capture(.2, 113);
        check("RMS applied compensation remeasures unity", matched.issue == ColorProcessor::MatchIssue::none && std::abs(matched.correctionDb) < 1e-5);
        colour.setParameterPlain("drive", 6); colour.setParameterPlain("mix", .4f); colour.setParameterPlain("trim", -3);
        const auto [nonlinear, nd, nw] = capture(.3, 1024);
        check("RMS nonlinear colour matches independent sample energy", nonlinear.issue == ColorProcessor::MatchIssue::none
            && std::abs(nonlinear.dryRms - nd) < 1e-12 && std::abs(nonlinear.wetRms - nw) < 1e-12
            && std::abs(nonlinear.correctionDb - 20 * std::log10(nd / nw)) < 1e-9);
        colour.setParameterPlain("mix", 0); colour.setParameterPlain("trim", 0);
        auto [fresh, fd, fw] = capture(.2, 256);
        check("RMS fresh result is usable before ABA", colour.levelMatchIsCurrent(fresh));
        colour.setParameterPlain("bias", .1f); colour.setParameterPlain("bias", 0);
        check("RMS parameter change and return invalidates completed suggestion", !colour.levelMatchIsCurrent(fresh) && !colour.applyLevelMatch());
        colour.requestLevelMatch(); juce::MidiBuffer midi; juce::AudioBuffer<float> block(2, 256); block.clear(); colour.processBlock(block, midi);
        colour.setParameterPlain("drive", 7); colour.setParameterPlain("drive", 6); colour.processBlock(block, midi);
        ColorProcessor::LevelMatch changed;
        check("RMS parameter ABA during capture rejects result", colour.readLevelMatch(changed) && changed.issue == ColorProcessor::MatchIssue::changed);
        const auto [silent, sd, sw] = capture(0, 256);
        check("RMS silence cannot suggest gain", silent.issue == ColorProcessor::MatchIssue::silence && !colour.applyLevelMatch());
        const auto [invalid, id, iw] = capture(.2, 256, true);
        check("RMS malformed input cannot become sanitized valid measurement", invalid.issue == ColorProcessor::MatchIssue::nonfinite);
        colour.setParameterPlain("trim", -12);
        const auto [large, ld, lw] = capture(.2, 256);
        check("RMS refuses large automatic correction", large.issue == ColorProcessor::MatchIssue::correctionRange);
        colour.setParameterPlain("trim", -3);
        const auto [peak, pd, pw] = capture(.99, 256);
        check("RMS refuses insufficient predicted sample peak reserve", peak.issue == ColorProcessor::MatchIssue::headroom);
        colour.setParameterPlain("trim", -3); capture(.2, 256);
        check("RMS updated panel renders", native && native->screenshot(directory.getChildFile("colour-rms.png")).isEmpty());
        colour.releaseResources();
        check("RMS stopped processor clears old measurement", colour.levelMatchState() == ColorProcessor::MatchState::inactive && !colour.requestLevelMatch());
    }
    {
        auto probe = std::make_unique<IrAsset>(); probe->sourceRate = 48000;
        for (auto& path : probe->matrix) path.assign(2, 0);
        probe->matrix[0] = {.6f, -.2f}; probe->matrix[1][1] = .5f;
        probe->matrix[3][0] = 2;
        auto spectrum = std::make_unique<IrSpectrumSnapshot>();
        bool numerical = spectrum->build(*probe);
        if (numerical) for (size_t n = 0; n < IrSpectrumSnapshot::points; n += 47)
        {
            const auto omega = juce::MathConstants<double>::twoPi * spectrum->frequencies[n] / probe->sourceRate;
            const auto expected = std::abs(std::complex<double>(double(probe->matrix[0][0]), 0)
                + double(probe->matrix[0][1]) * std::polar(1.0, -omega));
            numerical &= std::abs(spectrum->magnitudes[0][n] - expected) < 1e-5
                && std::abs(spectrum->magnitudes[1][n] - .5) < 1e-5 && spectrum->magnitudes[2][n] == 0
                && std::abs(spectrum->magnitudes[3][n] - 2) < 1e-5;
        }
        check("IR transfer matches independent two-tap magnitude, delayed crossfeed and unity gain scale", numerical && spectrum->upperDb == 20);
        for (auto& path : probe->matrix) { path.assign(MatrixConvolver::maxIrSamples, 0); path.back() = 1; }
        const auto beginSpectrum = juce::Time::getMillisecondCounterHiRes();
        const bool full = spectrum->build(*probe);
        const auto spectrumMillis = juce::Time::getMillisecondCounterHiRes() - beginSpectrum;
        bool complete = full;
        if (complete) for (const auto& path : spectrum->magnitudes) for (float v : path) complete &= std::abs(v - 1) < 1e-5;
        check("IR spectrum retains maximum-length final tap (" + juce::String(spectrumMillis, 1) + " ms offline)", complete && spectrum->upperDb == 0);
        probe->matrix[0][0] = std::numeric_limits<float>::infinity();
        check("nonfinite IR spectrum fails without publishing a partial curve", !spectrum->build(*probe) && !spectrum->available);
        probe->matrix[0][0] = 0; probe->matrix[1].pop_back();
        check("mismatched matrix spectrum fails without inventing a zero path", !spectrum->build(*probe) && !spectrum->available);
    }
    {
        auto asset = makeSpatialIr(SpatialScene::earlyRoom);
        asset.metadata.title = "Synthetic long response / native viewer check";
        asset.metadata.provenance = "Owned synthetic viewer fixture based on earlyRoom, extended to 7500 samples with final taps .01/.02/.03/.04. Not a measured room; no gain bound claimed.";
        for (size_t path = 0; path < 4; ++path) { asset.matrix[path].resize(7500, 0); asset.matrix[path].back() = float(.01 * (path + 1)); }
        auto spatialOwner = std::make_unique<MatrixIrProcessor>();
        auto baselineOwner = std::make_unique<MatrixIrProcessor>();
        auto& spatial = *spatialOwner;
        auto& baseline = *baselineOwner;
        std::string detail;
        const bool configured = spatial.setOriginalAsset(asset, detail) && baseline.setOriginalAsset(asset, detail);
        spatial.prepareToPlay(44100, 256); baseline.prepareToPlay(44100, 256);
        check("native IR snapshot uses prepared engine format separately from original", configured && spatial.isPrepared()
            && spatial.preparedSampleRate() == 44100 && spatial.originalAsset().sourceRate == 48000 && spatial.getLatencySamples() == 392);
        juce::MemoryBlock before; spatial.getStateInformation(before);
        std::unique_ptr<juce::AudioProcessorEditor> editor(spatial.createEditorAndMakeActive());
        auto* native = dynamic_cast<MatrixIrEditor*>(editor.get());
        auto* metadata = native ? dynamic_cast<juce::TextEditor*>(findControl(*native, "irMetadata")) : nullptr;
        auto* range = native ? dynamic_cast<juce::ComboBox*>(findControl(*native, "irTimeRange")) : nullptr;
        auto* domain = native ? dynamic_cast<juce::ComboBox*>(findControl(*native, "irDisplayDomain")) : nullptr;
        auto* replace = native ? dynamic_cast<juce::Button*>(findControl(*native, "replaceIr")) : nullptr;
        check("Matrix IR opens real native read-only embedded response panel", native && metadata && metadata->isReadOnly()
            && metadata->getText().contains("Source rate: 48000") && metadata->getText().contains("Samples per path: 7500")
            && metadata->getText().contains("Content SHA-256:") && metadata->getText().contains("License:"));
        check("live IR inspection exposes range but no replacement action", range && range->isEnabled() && replace && !replace->isVisible() && !replace->isEnabled());
        auto screenshot = [&](const juce::String& name)
        {
            if (!native) return false;
            auto stream = directory.getChildFile(name).createOutputStream(); juce::PNGImageFormat png;
            return stream && png.writeImageToStream(native->createComponentSnapshot(native->getLocalBounds(), true, 1.5f), *stream);
        };
        check("generic IR opens a compact physical response engine", native && native->getHeight()==522 && screenshot("ir-machine-face.png"));
        auto* disclosure = native ? dynamic_cast<juce::Button*>(findControl(*native, "virtualSpeakerResponse")) : nullptr;
        if (disclosure && disclosure->onClick) disclosure->onClick();
        check("native original IR first40ms renders", screenshot("ir-native-first40.png"));
        if (domain) { domain->setSelectedId(2, juce::dontSendNotification); domain->onChange(); }
        check("native frequency view disables time-only range and renders actual IR transfer", domain && range && !range->isEnabled() && screenshot("ir-native-frequency.png"));
        if (domain) { domain->setSelectedId(1, juce::dontSendNotification); domain->onChange(); }
        check("returning to impulse view restores time range without changing selection", domain && range && range->isEnabled() && range->getSelectedId() == 1);
        bool same = configured && spatial.isPrepared() && baseline.isPrepared();
        juce::MidiBuffer midi;
        for (int block = 0; block < 8; ++block)
        {
            if (domain) { domain->setSelectedId(block % 2 ? 2 : 1, juce::dontSendNotification); domain->onChange(); }
            if (range) { range->setSelectedId(block % 2 ? 2 : 1, juce::dontSendNotification); range->onChange(); }
            juce::AudioBuffer<float> inspected(2, 256), reference(2, 256); inspected.clear();
            if (block == 0) { inspected.setSample(0, 0, .5f); inspected.setSample(1, 31, -.25f); }
            reference.makeCopyOf(inspected);
            spatial.processBlock(inspected, midi); baseline.processBlock(reference, midi);
            for (int channel = 0; channel < 2; ++channel) for (int n = 0; n < 256; ++n)
                same &= std::isfinite(inspected.getSample(channel, n)) && inspected.getSample(channel, n) == reference.getSample(channel, n);
        }
        check("IR viewing and range changes leave actual convolution history unchanged", same);
        if (domain) { domain->setSelectedId(1, juce::dontSendNotification); domain->onChange(); }
        if (range) { range->setSelectedId(2, juce::dontSendNotification); range->onChange(); }
        check("native full IR response renders", screenshot("ir-native-full.png"));
        juce::MemoryBlock after; spatial.getStateInformation(after);
        check("read-only native viewer cannot change canonical embedded response", spatial.stateSaveSucceeded() && after == before);
        auto* mixControl = native ? dynamic_cast<juce::Slider*>(findControl(*native, "matrixIrMix")) : nullptr;
        auto* dryControl = native ? dynamic_cast<juce::Button*>(findControl(*native, "matrixIrDry")) : nullptr;
        auto* wetControl = native ? dynamic_cast<juce::Button*>(findControl(*native, "matrixIrWet")) : nullptr;
        check("IR native mix control attaches at legacy full wet", mixControl && mixControl->isEnabled()
            && mixControl->getValue() == 100 && dryControl && wetControl);
        if (dryControl) dryControl->onClick();
        juce::MemoryBlock mixedState; spatial.getStateInformation(mixedState);
        check("IR native dry shortcut persists nondefault mix without removing asset", mixControl && mixControl->getValue() == 0
            && spatial.stateSaveSucceeded() && mixedState != before && spatial.isConfigured() && spatial.isPrepared()
            && spatial.originalAsset().sourceRate == 48000 && spatial.getLatencySamples() == 392);
        check("IR full wet return label renders without overlapping full IR button", dryControl && wetControl
            && dryControl->getButtonText().contains("100.0") && dryControl->getBounds().getRight() < wetControl->getBounds().getX()
            && screenshot("ir-native-recall100.png"));
        if (mixControl) mixControl->setValue(mixControl->valueFromTextFunction("37.5 %"), juce::sendNotificationSync);
        check("IR native mix strict percent input changes actual host parameter", mixControl && mixControl->getValue() == 37.5
            && spatial.wetMixPercent() == 37.5f);
        if (dryControl) dryControl->onClick();
        check("IR dry comparison records exact chosen mix and shows return", dryControl && dryControl->isEnabled()
            && dryControl->getButtonText().contains("37.5") && spatial.wetMixPercent() == 0
            && spatial.getLatencySamples() == 392 && spatial.originalAsset().matrix == asset.matrix);
        check("IR native remembered mix renders in original button bounds", screenshot("ir-native-recall.png")
            && dryControl && wetControl && dryControl->getBounds().getRight() < wetControl->getBounds().getX());
        if (dryControl) dryControl->onClick();
        check("IR return restores actual chosen mix instead of full wet", spatial.wetMixPercent() == 37.5f
            && mixControl && mixControl->getValue() == 37.5);
        if (dryControl) dryControl->onClick();
        spatial.setParameterPlain("mix", 40); spatial.setParameterPlain("mix", 0);
        if (dryControl) dryControl->onClick();
        check("IR notified external mix ABA rejects obsolete return before timer", spatial.wetMixPercent() == 0
            && dryControl && !dryControl->isEnabled() && dryControl->getButtonText() == juce::String::fromUTF8("原声对照"));
        spatial.setParameterPlain("mix", 37.5f);
        if (mixControl) mixControl->setValue(mixControl->valueFromTextFunction("101 %"), juce::sendNotificationSync);
        check("IR native mix out of range preserves current value", mixControl && mixControl->getValue() == 37.5
            && spatial.wetMixPercent() == 37.5f);
        if (wetControl) wetControl->onClick();
        spatial.getStateInformation(after);
        check("IR native full wet shortcut recovers exact legacy AIR state", mixControl && mixControl->getValue() == 100
            && spatial.stateSaveSucceeded() && after == before);
        if (dryControl) dryControl->onClick();
        spatial.getStateInformation(mixedState);
        auto savedDryOwner = std::make_unique<MatrixIrProcessor>();
        auto& savedDry = *savedDryOwner; savedDry.setStateInformation(mixedState.getData(), int(mixedState.getSize()));
        check("IR audition saves actual dry parameter and embedded response", savedDry.wetMixPercent() == 0
            && savedDry.isConfigured() && savedDry.originalAsset().matrix == asset.matrix);
        if (editor)
        {
            NativeEditorViewport small(editor.release(), {700, 480});
            check("native IR viewer participates in small-screen scrolling", small.getWidth() == 700 && small.getHeight() == 480
                && native && native->getWidth() == 880 && native->getHeight() == 974);
        }
        check("native IR viewport teardown unbinds processor editor", spatial.getActiveEditor() == nullptr);
        editor.reset(spatial.createEditorAndMakeActive());
        check("native IR view reopens with original snapshot type", dynamic_cast<MatrixIrEditor*>(editor.get()) != nullptr);
        auto* reopenedDry = editor ? dynamic_cast<juce::Button*>(findControl(*editor, "matrixIrDry")) : nullptr;
        check("IR reopened dry panel carries no hidden recall or automatic restore", spatial.wetMixPercent() == 0
            && reopenedDry && !reopenedDry->isEnabled() && reopenedDry->getButtonText() == juce::String::fromUTF8("原声对照"));
        if (editor) spatial.editorBeingDeleted(editor.get());
        editor.reset();
        spatial.releaseResources(); baseline.releaseResources();
    }
    {
        Builtin filter("High-pass");
        juce::MemoryBlock originalState, openedState; filter.getStateInformation(originalState);
        std::unique_ptr<juce::AudioProcessorEditor> editor(filter.createEditorAndMakeActive());
        auto* panel = dynamic_cast<BuiltinEditor*>(editor.get());
        check("High-pass graph opens as a native machine with explicit unprepared preview", panel
            && filter.responseSampleRate() == 0 && panel->highPassRate() == 0
            && panel->screenshot(directory.getChildFile("highpass-response-preview.png")).isEmpty());
        filter.getStateInformation(openedState);
        check("opening High-pass curve preserves old four-byte state and zero latency", openedState == originalState
            && originalState.getSize() == sizeof(float) && filter.getLatencySamples() == 0
            && filter.getTotalNumInputChannels() == 2 && filter.getTotalNumOutputChannels() == 2);
        if (panel)
        {
            juce::MidiBuffer midi;
            for (const double sampleRate : {8000., 48000., 384000.})
                for (const float cutoff : {20.f, 80.f, 2000.f})
                {
                    filter.amount->setValueNotifyingHost(filter.amount->convertTo0to1(cutoff));
                    filter.prepareToPlay(sampleRate, 256);
                    juce::AudioBuffer<float> impulse(2, 32768); impulse.clear();
                    impulse.setSample(0, 0, 1); impulse.setSample(1, 0, 1); filter.processBlock(impulse, midi);
                    double maximumErrorDb = 0; bool finite = true;
                    for (const double hz : {20., 80., 500., 2000., std::min(20000., sampleRate * .45)})
                    {
                        std::complex<double> observed{};
                        for (int i = 0; i < impulse.getNumSamples(); ++i)
                        {
                            const double phase = -2 * juce::MathConstants<double>::pi * hz * i / sampleRate;
                            observed += double(impulse.getSample(0, i)) * std::complex<double>(std::cos(phase), std::sin(phase));
                        }
                        const double measuredDb = 20 * std::log10(std::abs(observed));
                        const double plottedDb = panel->highPassResponseDb(hz);
                        finite &= std::isfinite(measuredDb) && std::isfinite(plottedDb);
                        maximumErrorDb = std::max(maximumErrorDb, std::abs(measuredDb - plottedDb));
                    }
                    check("High-pass exact target agrees with impulse DTFT at " + juce::String(sampleRate, 0)
                        + " Hz / cutoff " + juce::String(cutoff, 0) + " Hz; max error " + juce::String(maximumErrorDb, 8) + " dB",
                        finite && maximumErrorDb < .01 && panel->highPassRate() == sampleRate);
                }
            filter.amount->setValueNotifyingHost(filter.amount->convertTo0to1(80)); filter.prepareToPlay(48000, 256);
            struct Gesture final : juce::AudioProcessorParameter::Listener
            {
                int begins = 0, ends = 0, values = 0; bool active = false, balanced = true;
                void parameterValueChanged(int, float) override { ++values; }
                void parameterGestureChanged(int, bool start) override
                { balanced &= start != active; active = start; if (start) ++begins; else ++ends; }
            } gesture;
            filter.amount->addListener(&gesture);
            const auto down = panel->highPassPoint(); const auto now = juce::Time::getCurrentTime();
            const auto event = [&](juce::Point<float> point, bool dragged, int clicks = 1)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0, panel, panel, now, down, now, clicks, dragged); };
            panel->mouseDown(event(down, false)); panel->mouseDrag(event(down.translated(60, -40), true));
            auto* knob = dynamic_cast<juce::Slider*>(findControl(*panel, "amount"));
            check("High-pass point changes actual cutoff and attached knob while gesture is held", filter.amount->get() > 80
                && gesture.active && gesture.values && knob && std::abs(knob->getValue() - filter.amount->get()) < .01);
            panel->mouseUp(event(panel->highPassPoint(), true));
            panel->mouseDoubleClick(event(panel->highPassPoint(), false, 2));
            check("High-pass point double click restores native default with balanced host gestures", filter.amount->get() == 80
                && gesture.balanced && !gesture.active && gesture.begins == gesture.ends);
            const auto beforeMiss = filter.amount->get();
            panel->mouseDown(event({20, 20}, false)); panel->mouseDrag(event({40, 40}, true)); panel->mouseUp(event({40, 40}, true));
            check("High-pass unrelated plate clicks leave cutoff and gestures untouched", filter.amount->get() == beforeMiss && !gesture.active);
            panel->setSize(640, 450);
            check("High-pass compact hardware keeps knob and target screen separate", knob && !knob->getParentComponent()->getBounds().toFloat().intersects(panel->highPassPlot())
                && panel->getLocalBounds().toFloat().contains(panel->highPassPlot())
                && panel->screenshot(directory.getChildFile("highpass-response-compact.png")).isEmpty());
            panel->setSize(860, 450); filter.amount->setValueNotifyingHost(filter.amount->convertTo0to1(500));
            check("High-pass full hardware response renders at actual prepared rate", panel->screenshot(directory.getChildFile("highpass-response.png")).isEmpty());
            panel->mouseDown(event(panel->highPassPoint(), false));
            filter.editorBeingDeleted(editor.get()); editor.reset();
            check("closing High-pass during drag ends its host gesture", gesture.balanced && !gesture.active && gesture.begins == gesture.ends);
            filter.amount->removeListener(&gesture);
        }
        else { filter.editorBeingDeleted(editor.get()); editor.reset(); }
        filter.releaseResources(); check("High-pass release clears display rate without changing legacy state shape", filter.responseSampleRate() == 0);
    }
    PluginLibrary library;
    for (const auto* id : {"Trim", "Warmth", "High-pass"})
    {
        auto slot = library.builtin(id);
        std::unique_ptr<juce::AudioProcessorEditor> editor(slot->processor->createEditorAndMakeActive());
        check(juce::String(id) + " gain/drive/filter panel uses native controls", dynamic_cast<BuiltinEditor*>(editor.get()) != nullptr);
        if (editor)
        {
            auto* amount=dynamic_cast<juce::Slider*>(findControl(*editor,"amount"));
            check(juce::String(id)+" main control and value fit the minimum drawer without shrinking the dial",amount
                && editor->getHeight()<=288 && amount->getParentComponent()->getHeight()>=180
                && editor->getLocalBounds().contains(amount->getParentComponent()->getBounds()));
            if(auto* panel=dynamic_cast<BuiltinEditor*>(editor.get());panel && juce::String(id)=="High-pass")
            {
                const auto plot=panel->highPassPlot();
                check("compact high-pass keeps response and bottom caption on the same face without knob overlap",amount && !plot.isEmpty()
                    && plot.getY()>=26 && plot.getBottom()+36<=panel->getHeight()
                    && !amount->getParentComponent()->getBounds().toFloat().intersects(plot.expanded(6,26)));
            }
            auto* panel = dynamic_cast<BuiltinEditor*>(editor.get());
            auto* basic = dynamic_cast<Builtin*>(slot->processor.get());
            if (panel && amount && basic)
            {
                const auto name = juce::String(id);
                const auto screen = panel->basicDisplayBounds();
                // Observe repaint requests directly. A fresh snapshot alone
                // would hide an omitted value notification or idle full paint.
                struct Damage final : juce::CachedComponentImage
                {
                    juce::Rectangle<int> screen;
                    int all = 0, display = 0, other = 0;
                    bool invalidateAll() override { ++all; return false; }
                    bool invalidate(const juce::Rectangle<int>& area) override
                    {
                        if (area == screen) ++display;
                        else if (area.intersects(screen)) ++all;
                        else ++other;
                        return false;
                    }
                    void paint(juce::Graphics&) override {}
                    void releaseResources() override {}
                };
                panel->setVisible(true);
                auto* damage = new Damage();
                damage->screen = screen;
                panel->setCachedComponentImage(damage);
                damage->all = damage->display = damage->other = 0;
                for (int i = 0; i < 30; ++i) panel->timerCallback();
                check(name + " requests no idle paint and only the filter watches sample rate",
                    panel->isTimerRunning() == (name == "High-pass")
                    && !damage->all && !damage->display && !damage->other);
                if (name == "High-pass")
                {
                    const auto exposeSlice = [&]
                    {
                        juce::Image frame(juce::Image::ARGB, panel->getWidth(), panel->getHeight(), true);
                        juce::Graphics g(frame); g.reduceClipRegion(screen.withWidth(24));
                        panel->paint(g);
                    };
                    basic->prepareToPlay(44100, 256); exposeSlice(); panel->timerCallback(); panel->timerCallback();
                    basic->prepareToPlay(96000, 256); panel->timerCallback(); panel->timerCallback();
                    basic->releaseResources(); panel->timerCallback(); panel->timerCallback();
                    check("High-pass repaints exactly its display for prepare, rate change and release",
                        !screen.isEmpty() && damage->display == 3 && !damage->all && !damage->other);
                    basic->amount->setValueNotifyingHost(basic->amount->convertTo0to1(320.f));
                    check("High-pass host changes refresh the plot immediately without another rate poll",
                        damage->display == 4 && !damage->all && std::abs(amount->getValue() - 320.) < .01);
                    basic->prepareToPlay(8000, 256); exposeSlice(); basic->releaseResources();
                    panel->timerCallback(); exposeSlice(); panel->timerCallback();
                    check("High-pass repairs a partial rate transition once even if released before the next poll",
                        damage->display == 5 && !damage->all);
                    basic->amount->setValueNotifyingHost(basic->amount->convertTo0to1(80.f));
                }
                if (name == "Warmth")
                {
                    check("Warmth reference screen fits between the legend and the full-size dial",
                        panel->getWidth() == 680 && panel->getHeight() == 270 && screen.getX() >= 160
                        && screen.getWidth() >= 200 && screen.getHeight() >= 150
                        && panel->getLocalBounds().contains(screen)
                        && !screen.intersects(amount->getParentComponent()->getBounds())
                        && !bool(amount->getProperties()["auraSignalMeter"]));
                    const auto compareWave = [&](float expectedDrive)
                    {
                        const auto& input = panel->warmthInput();
                        const auto output = panel->warmthOutput();
                        juce::AudioBuffer<float> pcm(2, int(input.size()));
                        juce::MidiBuffer midi;
                        basic->prepareToPlay(48000, pcm.getNumSamples()); // Start at the settled target.
                        for (int i = 0; i < pcm.getNumSamples(); ++i)
                        {
                            const auto sample = float(std::pow(10., -12. / 20.) * std::sin(
                                juce::MathConstants<double>::twoPi * i / (pcm.getNumSamples() - 1)));
                            pcm.setSample(0, i, sample); pcm.setSample(1, i, -sample);
                        }
                        bool exact = std::abs(expectedDrive - basic->amount->get()) < .0001f
                            && std::abs(amount->getValue() - expectedDrive) < .0001;
                        for (int i = 0; i < pcm.getNumSamples(); ++i)
                            exact &= std::abs(input[size_t(i)] - pcm.getSample(0, i)) < 1.e-6f;
                        basic->processBlock(pcm, midi);
                        for (int i = 0; i < pcm.getNumSamples(); ++i)
                            exact &= std::abs(output[size_t(i)] - pcm.getSample(0, i)) < 1.e-6f
                                && std::abs(output[size_t(i)] + pcm.getSample(1, i)) < 1.e-6f;
                        basic->releaseResources();
                        return exact;
                    };
                    check("Warmth default reference cycle matches both actual DSP channels", compareWave(1.f));
                    amount->setValue(2., juce::sendNotificationSync);
                    check("Warmth knob immediately refreshes the example", damage->display == 1 && compareWave(2.f));
                    const bool typed = enterText(*panel, "amount", "3.5");
                    check("Warmth numeric entry updates the reference cycle and display",
                        typed && damage->display == 2 && compareWave(3.5f));
                    basic->amount->setValueNotifyingHost(1.f);
                    check("Warmth maximum drive agrees with the processor after a host change",
                        damage->display == 3 && compareWave(8.f));
                    const auto centre = amount->getLocalBounds().getCentre().toFloat();
                    const auto now = juce::Time::getCurrentTime();
                    amount->mouseDoubleClick({juce::Desktop::getInstance().getMainMouseSource(), centre,
                        juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                        amount, amount, now, centre, now, 2, false});
                    check("Warmth double click restores the example without a full-panel repaint",
                        damage->display == 4 && !damage->all && compareWave(1.f));
                }
                if (name == "Trim")
                {
                    const auto matchesTrim = [&](float db, const char* amplitude, int repaints)
                    {
                        return std::abs(basic->amount->get() - db) < .0001f
                            && std::abs(amount->getValue() - db) < .0001
                            && panel->trimReadout().amplitude == juce::String::fromUTF8(amplitude)
                            && damage->display == repaints && !damage->all && !panel->isTimerRunning();
                    };
                    check("Trim shows unity between the engraving and the single attached gain dial",
                        panel->getWidth() == 680 && panel->getHeight() == 270 && panel->knobs.size() == 1
                        && screen.getX() >= 160 && screen.getWidth() >= 200 && screen.getHeight() >= 150
                        && panel->getLocalBounds().contains(screen) && !screen.intersects(amount->getParentComponent()->getBounds())
                        && bool(amount->getProperties()["auraSignalMeter"]) && matchesTrim(0.f, "×1.000", 0));
                    amount->setValue(-6.02, juce::sendNotificationSync);
                    check("Trim dial repaints just the conversion display at half amplitude", matchesTrim(-6.02f, "×0.500", 1));
                    const bool entered = enterText(*panel, "amount", "-60 dB");
                    check("Trim minimum entry retains a nonzero amplitude", entered && matchesTrim(-60.f, "×0.001", 2));
                    const bool rejected = enterText(*panel, "amount", "+18.01 dB");
                    check("Trim out-of-range entry leaves the conversion unchanged", rejected && matchesTrim(-60.f, "×0.001", 2));
                    basic->amount->setValueNotifyingHost(1.f);
                    check("Trim host update immediately shows the maximum boost", matchesTrim(18.f, "×7.943", 3));
                    const auto centre = amount->getLocalBounds().getCentre().toFloat();
                    const auto now = juce::Time::getCurrentTime();
                    amount->mouseDoubleClick({juce::Desktop::getInstance().getMainMouseSource(), centre,
                        juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                        amount, amount, now, centre, now, 2, false});
                    check("Trim double click restores unity without a full-panel repaint", matchesTrim(0.f, "×1.000", 4));
                }
                panel->setCachedComponentImage(nullptr);
                if (name == "Trim")
                {
                    auto* ring = dynamic_cast<MeteredSlider*>(amount);
                    amount->setValue(-6.02, juce::sendNotificationSync);
                    panel->setSize(639, 270);
                    check("Trim hides the conversion below its minimum width while the gain remains usable",
                        panel->basicDisplayBounds().isEmpty() && amount->isVisible() && amount->isEnabled()
                        && panel->getLocalBounds().contains(amount->getParentComponent()->getBounds()));
                    panel->setSize(680, 270);
                    check("Trim restores the display and preserves the offline attenuation",
                        panel->basicDisplayBounds() == screen && panel->trimReadout().amplitude == juce::String::fromUTF8("×0.500")
                        && std::abs(amount->getValue() + 6.02) < .0001 && ring && !ring->signalAvailable());
                    check("Trim exports the attenuation face", panel->screenshot(directory.getChildFile("Trim-minus-6.02dB.png")).isEmpty());
                    amount->setValue(18., juce::sendNotificationSync);
                    check("Trim exports the boost face", panel->screenshot(directory.getChildFile("Trim-plus-18dB.png")).isEmpty());
                    amount->setValue(0., juce::sendNotificationSync);
                    panel->addToDesktop(0); panel->setVisible(true);
                    hifi::bindSignalMeters(*panel, [] { return .25f; });
                    check("Trim level ring follows the bound peak independently of the idle panel",
                        ring && ring->signalAvailable() && std::abs(ring->signalDb() + 12.0412f) < .001f
                        && !panel->isTimerRunning() && basic->amount->get() == 0.f);
                    if (ring) ring->clearSignalSource();
                    panel->setVisible(false); panel->removeFromDesktop();
                }
                if (name == "Warmth")
                {
                    for (const auto drive : {3.5f, 8.f})
                    {
                        amount->setValue(drive, juce::sendNotificationSync);
                        const auto file = "Warmth-drive-" + juce::String(drive, 1) + ".png";
                        check(file + " exports the native reference screen", panel->screenshot(directory.getChildFile(file)).isEmpty());
                    }
                    amount->setValue(1., juce::sendNotificationSync);
                }
                const auto natural = panel->getBounds();
                const auto savedAmount = basic->amount->get();
                bool fits = true;
                for (const auto size : {juce::Point<int>{640, 270}, {680, 270}, {812, 476}, {1016, 548}, {1260, 644}, {780, 304}})
                {
                    fits &= NativeEditorViewport::fitOwnedEditor(*panel, size, 12);
                    const auto display = panel->basicDisplayBounds();
                    const auto control = amount->getParentComponent()->getBounds();
                    fits &= panel->getLocalBounds().contains(display) && panel->getLocalBounds().contains(control)
                         && display.getRight() < control.getX() && display.getHeight() >= 180 && display.getWidth() >= 204
                         && control.getHeight() >= 210 && basic->amount->get() == savedAmount;
                    if (name == "High-pass") fits &= display.toFloat().contains(panel->highPassPlot())
                                                    && panel->highPassPlot().contains(panel->highPassPoint());
                    if (size.x == 1016 || size.x == 812 || size.x == 640)
                        fits &= panel->screenshot(directory.getChildFile(name + "-bay-" + juce::String(size.x) + ".png")).isEmpty();
                }
                panel->setBounds(natural);
                check(name + " fills the listening bay without changing the amount or losing its display", fits && panel->basicDisplayBounds() == screen);
            }
            // Export the actual native panel for material and clipping review.
            juce::PNGImageFormat png;
            auto stream = directory.getChildFile(juce::String(id) + "-panel.png").createOutputStream();
            check(juce::String(id) + " native panel image exports", stream
                && png.writeImageToStream(editor->createComponentSnapshot(editor->getLocalBounds(), true, 2.0f), *stream));
        }
    }
    for (const auto& preset : factoryPresets())
    {
        juce::String error; const auto session = makeFactoryPreset(preset.id, error);
        ProcessGraph graph; const auto loaded = graph.loadSession(session, library);
        const auto presetId = juce::String(preset.id);
        if (presetId == "empty-rack")
        {
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size() == 1 && graph.lanes[0]->slots.empty() && graph.master.slots.empty();
            check("empty rack recalls no effect or limiter processors", shape && !graph.protection);
            check("empty rack keeps explicit direct stereo wiring", shape && graph.hasExplicitRouting()
                && graph.routingConnections() == std::vector<ProcessGraph::RouteConnection>{{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}});
            const auto captured = graph.session(&error);
            ProcessGraph recalled;
            check("empty rack remains an ordinary editable saved graph", shape && error.isEmpty()
                && recalled.loadSession(captured, library).isEmpty()
                && juce::JSON::toString(recalled.session(&error)) == juce::JSON::toString(captured));
            continue;
        }
        if (presetId == "headphone-speakers")
        {
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size() == 1 && graph.lanes[0]->slots.size() == 1 && graph.master.slots.size() == 1;
            check("virtual speakers recalls convolution and explicit master limiter", shape);
            if (!shape) continue;
            auto* response = dynamic_cast<MatrixIrProcessor*>(graph.lanes[0]->slots[0]->processor.get());
            check("virtual speakers keeps raw measured ears and editable headroom", response && response->wetMixPercent() == 100
                && response->originalAsset().sourceRate == 44100 && response->originalAsset().matrix[0].size() == 128
                && response->originalAsset().matrix[0][16] == 19976.f / 32768
                && response->originalAsset().matrix[1][28] == 6521.f / 32768
                && graph.lanes[0]->gainDb == -6 && value(*graph.master.slots[0]->processor, "ceilingDb") == -1
                && graph.lanes[0]->slots[0]->customName().contains("Virtual Speakers"));
            const auto captured = graph.session(&error);
            ProcessGraph recalled;
            check("virtual speakers preserves editable state and citation on recall", error.isEmpty()
                && recalled.loadSession(captured, library).isEmpty()
                && juce::JSON::toString(recalled.session(&error)) == juce::JSON::toString(captured));
            check("virtual speakers saves ordinary selectable scene", directory.getChildFile(presetId + ".aura").replaceWithText(juce::JSON::toString(session)));
            if (response)
            {
                std::unique_ptr<juce::AudioProcessorEditor> editor(response->createEditorAndMakeActive());
                auto* native = dynamic_cast<MatrixIrEditor*>(editor.get());
                auto* mix = native ? dynamic_cast<juce::Slider*>(findControl(*native, "matrixIrMix")) : nullptr;
                auto* disclosure = native ? dynamic_cast<juce::Button*>(findControl(*native, "virtualSpeakerResponse")) : nullptr;
                auto* view = native ? findControl(*native, "matrixIrResponse") : nullptr;
                auto* dry = native ? dynamic_cast<juce::Button*>(findControl(*native, "matrixIrDry")) : nullptr;
                auto* wet = native ? dynamic_cast<juce::Button*>(findControl(*native, "matrixIrWet")) : nullptr;
                check("measured speaker machine opens compact physical controls", native && native->getHeight() == 522
                    && mix && mix->getSliderStyle() == juce::Slider::RotaryVerticalDrag && disclosure && disclosure->isVisible()
                    && view && !view->isVisible());
                if (mix) mix->setValue(37.5, juce::sendNotificationSync);
                if (disclosure) disclosure->onClick();
                check("speaker response disclosure retains the actual chosen mix", native && native->getHeight() == 974
                    && view && view->isVisible() && response->wetMixPercent() == 37.5 && mix && mix->getValue() == 37.5);
                if (disclosure) disclosure->onClick();
                check("return to speaker fascia keeps mix and original signed coefficients", native && native->getHeight() == 522
                    && view && !view->isVisible() && response->wetMixPercent() == 37.5
                    && response->originalAsset().matrix[0][16] == 19976.f / 32768);
                if (mix) mix->setValue(mix->valueFromTextFunction("125 %"), juce::sendNotificationSync);
                check("compact speaker numeric input rejects out-of-range text", response->wetMixPercent() == 37.5);
                if (dry) dry->onClick();
                check("speaker original audition controls real mix", response->wetMixPercent() == 0 && dry && dry->getButtonText().contains("37.5"));
                if (dry) dry->onClick();
                check("speaker audition return restores the selected value", response->wetMixPercent() == 37.5);
                if (wet) wet->onClick();
                check("speaker full effect restores unchanged canonical session", response->wetMixPercent() == 100
                    && juce::JSON::toString(graph.session(&error)) == juce::JSON::toString(captured));
                if (native)
                {
                    auto stream = directory.getChildFile("virtual-speakers-face.png").createOutputStream(); juce::PNGImageFormat png;
                    check("speaker fascia exports actual native controls and screen", stream
                        && png.writeImageToStream(native->createComponentSnapshot(native->getLocalBounds(), true, 1.5f), *stream));
                }
                response->editorBeingDeleted(editor.get()); editor.reset();
                auto changed = makeKemarStereoIr(); changed.matrix[0][16] += .001f;
                auto customOwner = std::make_unique<MatrixIrProcessor>();
                auto& custom = *customOwner;
                std::string customError;
                custom.setOriginalAsset(changed, customError);
                std::unique_ptr<juce::AudioProcessorEditor> customEditor(custom.createEditorAndMakeActive());
                auto* customView = findControl(*customEditor, "matrixIrResponse");
                check("modified HRIR opens generic response engine rather than fixed measured speaker model", customEditor->getHeight() == 522
                    && customView && !customView->isVisible() && customEditor->getTitle()==juce::String::fromUTF8("扬声器 / 房间响应"));
                custom.editorBeingDeleted(customEditor.get()); customEditor.reset();
            }
            for (double rate : {44100., 48000., 96000.})
            {
                graph.release();
                const bool prepared = graph.prepare(rate, 256).isEmpty();
                std::vector<float> left(2048, 0), right(2048, 0), outLeft(2048), outRight(2048);
                left[0] = .01f;
                const float* input[]{left.data(), right.data()}; float* output[]{outLeft.data(), outRight.data()};
                if (prepared) graph.process(input, 2, output, 2, 2048);
                double same = 0, opposite = 0;
                for (int n = 0; n < 2048; ++n)
                { same += double(outLeft[size_t(n)]) * outLeft[size_t(n)]; opposite += double(outRight[size_t(n)]) * outRight[size_t(n)]; }
                check("virtual speakers source-rate conversion and opposite-ear signal at " + juce::String(rate, 0), prepared
                    && graph.pdcLatency >= 256 + int(std::ceil(rate * .003)) && same > opposite && opposite > 1e-8);
            }
            continue;
        }
        if (presetId == "parallel-space")
        {
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size() == 2 && graph.lanes[0]->slots.size() == 1
                && graph.lanes[1]->slots.size() == 1 && graph.master.slots.size() == 1
                && !graph.lanes[0]->mute && !graph.lanes[1]->mute;
            check("parallel space recalls two audible editable branches and master limiter", shape);
            if (!shape) continue;
            auto* room = dynamic_cast<MatrixIrProcessor*>(graph.lanes[1]->slots[0]->processor.get());
            const bool wetOnly = room && room->wetMixPercent() == 100
                && room->originalAsset().matrix[0][0] == 0 && room->originalAsset().matrix[3][0] == 0;
            check("parallel space reflection branch excludes duplicated direct signal", wetOnly);
            if (!wetOnly) continue;
            const auto captured = graph.session(&error);
            auto recalled = std::make_unique<ProcessGraph>();
            check("parallel space ordinary session retains both branch gains and IR", error.isEmpty()
                && recalled->loadSession(captured, library).isEmpty()
                && juce::JSON::toString(recalled->session(&error)) == juce::JSON::toString(captured));
            check("parallel space saves selectable ordinary preset", directory.getChildFile("parallel-space.aura")
                .replaceWithText(juce::JSON::toString(session)));
            const bool prepared = graph.prepare(48000, 256).isEmpty();
            const int delay = graph.pdcLatency;
            check("parallel space dry alignment includes convolution and master lookahead", prepared && delay == 400);
            if (!prepared) continue;
            const auto& asset = room->originalAsset();
            constexpr int frames = 3072;
            std::vector<float> left(frames, 0), right(frames, 0), outLeft(frames, 0), outRight(frames, 0);
            left[0] = .1f;
            constexpr int blocks[]{1, 31, 257, 97};
            for (int offset = 0, block = 0; offset < frames; ++block)
            {
                const int count = std::min(blocks[block % 4], frames - offset);
                const float* input[]{left.data() + offset, right.data() + offset};
                float* output[]{outLeft.data() + offset, outRight.data() + offset};
                graph.process(input, 2, output, 2, count); offset += count;
            }
            double maximumError = 0, crossEnergy = 0;
            for (int n = 0; n < frames; ++n)
            {
                const int tap = n - delay;
                const bool inAsset = tap >= 0 && size_t(tap) < asset.matrix[0].size();
                const double expectedLeft = (n == delay ? .08 : 0) + (inAsset ? .02 * asset.matrix[0][size_t(tap)] : 0);
                const double expectedRight = inAsset ? .02 * asset.matrix[2][size_t(tap)] : 0;
                maximumError = std::max({maximumError, std::abs(double(outLeft[size_t(n)]) - expectedLeft),
                    std::abs(double(outRight[size_t(n)]) - expectedRight)});
                crossEnergy += double(outRight[size_t(n)]) * outRight[size_t(n)];
            }
            check("parallel space actual variable-block impulse preserves dry and adds only delayed reflections",
                maximumError < 1e-6 && crossEnergy > 1e-7 && outRight[size_t(delay)] == 0);
            continue;
        }
        if (presetId == "colour-space")
        {
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size()==1 && graph.lanes[0]->slots.size()==3 && graph.master.slots.size()==1;
            check("colour-space restores all four editable stages", shape);
            if (!shape) continue;
            auto* room = dynamic_cast<MatrixIrProcessor*>(graph.lanes[0]->slots[2]->processor.get());
            RoomSceneConfig geometry;
            check("colour-space retains intended percent mix and recallable room geometry", room && room->wetMixPercent()==20
                && recallRoomScene(room->originalAsset(),geometry) && value(*graph.lanes[0]->slots[0]->processor,"trim")==-3
                && value(*graph.lanes[0]->slots[1]->processor,"maxCut")==1.5f);
            const auto captured=graph.session(&error); ProcessGraph recalled;
            check("colour-space all stage states survive ordinary session recall", error.isEmpty()
                && recalled.loadSession(captured,library).isEmpty()
                && juce::JSON::toString(recalled.session(&error))==juce::JSON::toString(captured));
            check("colour-space saves selectable ordinary scene",directory.getChildFile("colour-space.aura").replaceWithText(juce::JSON::toString(session)));
            for (double rate : {44100.,48000.,88200.,96000.,176400.,192000.})
            {
                graph.release(); const bool prepared=graph.prepare(rate,256).isEmpty();
                int expected=0;
                for (const auto& stage : graph.lanes[0]->slots) expected+=stage->processor->getLatencySamples();
                expected+=graph.master.slots[0]->processor->getLatencySamples();
                check("colour-space declared total stage latency at "+juce::String(rate,0),prepared && expected>2048 && graph.pdcLatency==expected);
                std::array<float,256> left{},right{},outLeft{},outRight{};
                const float* input[]{left.data(),right.data()}; float* output[]{outLeft.data(),outRight.data()};
                bool finite=true;double energy=0;
                if(prepared) for(int block=0;block<96;++block)
                {
                    for(int n=0;n<256;++n) left[size_t(n)]=right[size_t(n)]=float(.01*std::sin(2*juce::MathConstants<double>::pi*997*(block*256+n)/rate));
                    graph.process(input,2,output,2,256);
                    for(int n=0;n<256;++n){finite &= std::isfinite(outLeft[size_t(n)]) && std::isfinite(outRight[size_t(n)]);energy+=double(outLeft[size_t(n)])*outLeft[size_t(n)]+double(outRight[size_t(n)])*outRight[size_t(n)];}
                }
                check("colour-space actual combined DSP returns finite nonzero audio at "+juce::String(rate,0),prepared && finite && energy>1e-5);
            }
            continue;
        }
        if (presetId == "headphone-light" || presetId == "speaker-light")
        {
            const bool headphones = presetId == "headphone-light";
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size() == 1 && graph.lanes[0]->slots.size() == 2
                && graph.master.slots.empty() && !graph.protection;
            check(presetId + " restores editable two-stage chain without limiter", shape);
            if (!shape) continue;
            const size_t eqIndex = headphones ? 0 : 1;
            check(presetId + " restores flat EQ headroom and original processor order",
                dynamic_cast<ParametricEqProcessor*>(graph.lanes[0]->slots[eqIndex]->processor.get())
                && value(*graph.lanes[0]->slots[eqIndex]->processor, "preamp") == -3
                && value(*graph.lanes[0]->slots[eqIndex]->processor, "band3Gain") == 0
                && (headphones ? dynamic_cast<CrossfeedProcessor*>(graph.lanes[0]->slots[1]->processor.get()) != nullptr
                    : graph.lanes[0]->slots[0]->processor->getName() == "Channel Alignment"));
            const auto captured = graph.session(&error); ProcessGraph recalled;
            check(presetId + " all producer states survive ordinary editable recall", error.isEmpty()
                && recalled.loadSession(captured, library).isEmpty()
                && juce::JSON::toString(recalled.session(&error)) == juce::JSON::toString(captured));
            check(presetId + " exports selectable native scene", directory.getChildFile(presetId + ".aura")
                .replaceWithText(juce::JSON::toString(session)));
            for (const double rate : {44100., 48000., 88200., 96000., 176400., 192000.})
            {
                graph.release(); const bool prepared = graph.prepare(rate, 256).isEmpty();
                check(presetId + " actual graph PDC is zero at " + juce::String(rate, 0), prepared && graph.pdcLatency == 0);
                if (!prepared) continue;
                constexpr int frames = 2048;
                std::vector<float> left(frames, 0.f), right(frames, 0.f), outLeft(frames, 0.f), outRight(frames, 0.f);
                left[0] = 2.f; // A missing limiter must not be silently replaced with peak protection.
                constexpr int blocks[]{1, 31, 257, 97};
                for (int offset = 0, block = 0; offset < frames; ++block)
                {
                    const int count = std::min(blocks[block % 4], frames - offset);
                    const float* input[]{left.data() + offset, right.data() + offset};
                    float* output[]{outLeft.data() + offset, outRight.data() + offset};
                    graph.process(input, 2, output, 2, count); offset += count;
                }
                const double direct = 2 * std::pow(10., -3. / 20.) * (headphones ? .8 : 1.);
                bool finite = true; double crossEnergy = 0, residual = 0;
                for (int n = 0; n < frames; ++n)
                {
                    finite &= std::isfinite(outLeft[size_t(n)]) && std::isfinite(outRight[size_t(n)]);
                    crossEnergy += double(outRight[size_t(n)]) * outRight[size_t(n)];
                    if (n > 0) residual = std::max(residual, std::abs(double(outLeft[size_t(n)])));
                }
                check(presetId + " variable-block impulse preserves immediate unclamped direct signal at " + juce::String(rate, 0),
                    finite && outLeft[0] > 1 && std::abs(outLeft[0] - direct) < 1e-6 && residual < 1e-7
                    && (headphones ? crossEnergy > 1e-7 && outRight[0] == 0 : crossEnergy == 0));
            }
            continue;
        }
        const bool listening = presetId == "headphone-listening" || presetId == "speaker-listening";
        if (listening)
        {
            const bool shape = error.isEmpty() && loaded.isEmpty() && !graph.hasMissing()
                && graph.lanes.size() == 1 && graph.lanes[0]->slots.size() == 2 && graph.master.slots.size() == 1;
            check(presetId + " reloads an editable serial chain with post-sum limiter", shape);
            if (!shape) continue;
            const auto eqIndex = presetId == "headphone-listening" ? 0u : 1u;
            check(presetId + " flat EQ reserves three dB and master limiter is explicit",
                value(*graph.lanes[0]->slots[eqIndex]->processor, "preamp") == -3
                && value(*graph.lanes[0]->slots[eqIndex]->processor, "band3Gain") == 0
                && value(*graph.master.slots[0]->processor, "ceilingDb") == -1 && !graph.protection);
            const auto captured = graph.session(&error);
            ProcessGraph recalled;
            check(presetId + " serial and master states survive ordinary session capture", error.isEmpty()
                && recalled.loadSession(captured, library).isEmpty()
                && juce::JSON::toString(recalled.session(&error)) == juce::JSON::toString(captured));
            check(presetId + " saves a selectable ordinary scene", directory.getChildFile(presetId + ".aura")
                .replaceWithText(juce::JSON::toString(session)));
            for (const double rate : {44100., 48000., 88200., 96000., 176400., 192000.})
            {
                graph.release();
                const int delay = (int(rate) * 3 + 999) / 1000;
                const bool prepared = graph.prepare(rate, 256).isEmpty();
                check(presetId + " declared lookahead at " + juce::String(rate, 0), prepared && graph.pdcLatency == delay);
                if (!prepared) continue;
                constexpr int frames = 2048;
                std::vector<float> left(frames, 0), right(frames, 0), outLeft(frames, 0), outRight(frames, 0);
                left[0] = .1f;
                const float* input[]{left.data(), right.data()}; float* output[]{outLeft.data(), outRight.data()};
                graph.process(input, 2, output, 2, frames);
                const float gain = float(std::pow(10., -3. / 20.));
                double crossEnergy = 0, earlyEnergy = 0, maximumError = 0;
                for (int n = 0; n < frames; ++n)
                {
                    crossEnergy += double(outRight[size_t(n)]) * outRight[size_t(n)];
                    if (n < delay) earlyEnergy += std::abs(outLeft[size_t(n)]) + std::abs(outRight[size_t(n)]);
                    if (presetId == "speaker-listening") maximumError = std::max(maximumError,
                        std::abs(double(outLeft[size_t(n)]) - (n == delay ? .1 * gain : 0.)));
                }
                check(presetId + " actual impulse route at " + juce::String(rate, 0), earlyEnergy == 0
                    && (presetId == "headphone-listening" ? crossEnergy > 1e-7 : crossEnergy == 0 && maximumError < 1e-7));
                graph.release(); graph.addLane(); // Add a loud dry branch: protection must occur after summing.
                const bool sumPrepared = graph.prepare(rate, 256).isEmpty();
                std::fill(left.begin(), left.end(), 2.f); std::fill(right.begin(), right.end(), -1.5f);
                std::fill(outLeft.begin(), outLeft.end(), 0.f); std::fill(outRight.begin(), outRight.end(), 0.f);
                if (sumPrepared) graph.process(input, 2, output, 2, frames);
                double peak = 0;
                for (int n = 0; n < frames; ++n) peak = std::max({peak,
                    std::abs(double(outLeft[size_t(n)])), std::abs(double(outRight[size_t(n)]))});
                check(presetId + " master limits actual loud parallel sum at " + juce::String(rate, 0),
                    sumPrepared && peak > .8 && peak <= std::pow(10., -1. / 20.) + 1e-6);
                graph.release(); graph.lanes.pop_back();
            }
            continue;
        }
        check(juce::String(preset.id) + " native preset reloads one editable processor", error.isEmpty() && loaded.isEmpty()
            && !graph.hasMissing() && graph.lanes.size() == 1 && graph.lanes[0]->slots.size() == 1);
        if (!loaded.isEmpty() || graph.lanes[0]->slots.size() != 1) continue;
        const auto file = directory.getChildFile(juce::String(preset.id) + ".aura");
        check(juce::String(preset.id) + " can save editable session", file.replaceWithText(juce::JSON::toString(session)));
        auto& processor = *graph.lanes[0]->slots[0]->processor;
        if (juce::String(preset.id) == "neutral") check("neutral begins at exact unity gain", value(processor, "amount") == 0 && !graph.protection);
        else if (juce::String(preset.id) == "first-listen") check("first listen reduces gain without changing neutral preset", value(processor, "amount") == -12 && !graph.protection);
        else if (juce::String(preset.id) == "precision-eq") check("EQ preset begins flat without hidden preamp", value(processor, "preamp") == 0 && value(processor, "band3Gain") == 0 && !graph.protection);
        else if (presetId == "linear-precision-eq")
        {
            const auto* eq = dynamic_cast<ParametricEqProcessor*>(&processor);
            bool flat = eq && eq->phaseMode() == ParametricEqProcessor::PhaseMode::linearPhase
                && !eq->prefersShorterFir() && value(processor, "preamp") == 0;
            for (int band = 1; band <= 5; ++band)
                flat &= value(processor, "band" + juce::String(band) + "Gain") == 0;
            check("linear EQ preset recalls the flat full-length linear processor without extra stages",
                flat && graph.master.slots.empty() && !graph.protection);
        }
        else if (juce::String(preset.id) == "adjustable-crossfeed") check("adjustable crossfeed begins at declared feed without hidden attenuation", value(processor, "feed") == 20 && value(processor, "trimDb") == 0);
        else if (juce::String(preset.id) == "soft-colour") check("colour begins with declared mix and output reserve", std::abs(value(processor, "mix") - .2f) < 1e-4f && value(processor, "trim") == -3);
        else if (juce::String(preset.id) == "gentle-resonance" || juce::String(preset.id) == "gentle-resonance-short") check(juce::String(preset.id) + " begins with declared cut and normal monitoring", value(processor, "maxCut") == 2 && value(processor, "delta") == 0);
        else
        {
            auto* spatial = dynamic_cast<MatrixIrProcessor*>(&processor);
            check(juce::String(preset.id) + " embeds original declared spatial IR", spatial && spatial->isConfigured()
                && spatial->originalAsset().sourceRate == 48000 && spatial->originalAsset().metadata.provenance.find("synthetic") != std::string::npos);
        }
        check(juce::String(preset.id) + " prepares actual DSP from preset", graph.prepare(48000, 256).isEmpty());
        if (presetId == "linear-precision-eq")
        {
            const int delay = graph.pdcLatency;
            bool neutral = delay > 0 && delay < 100000 && delay == processor.getLatencySamples();
            if (neutral)
            {
                const auto frames = static_cast<size_t>(delay) + 256;
                std::vector<float> left(frames), right(frames), outLeft(frames), outRight(frames);
                left.front() = .125f;
                right.front() = -.0625f;
                for (size_t start = 0; start < frames; start += 256)
                {
                    const float* input[]{left.data() + start, right.data() + start};
                    float* output[]{outLeft.data() + start, outRight.data() + start};
                    graph.process(input, 2, output, 2, int(std::min(size_t(256), frames - start)));
                }
                for (size_t frame = 0; frame < frames; ++frame)
                {
                    const bool impulse = frame == static_cast<size_t>(delay);
                    neutral &= std::abs(outLeft[frame] - (impulse ? left.front() : 0.f)) < 1e-7f
                        && std::abs(outRight[frame] - (impulse ? right.front() : 0.f)) < 1e-7f;
                }
            }
            check("restored flat linear EQ delays both channels by its declared PDC without changing the samples", neutral);
        }
        if (juce::String(preset.id) == "gentle-resonance-short")
            check("short resonance preset recalls the fixed short processor and 1024 frame PDC", graph.lanes[0]->slots[0]->builtin == "spectral-resonance-short" && processor.getLatencySamples() == 1024);
        if (juce::String(preset.id) == "first-listen")
        {
            std::vector<float> left(37, .1f), right(37, -.07f), outLeft(37), outRight(37);
            const float* input[]{left.data(), right.data()}; float* output[]{outLeft.data(), outRight.data()};
            graph.process(input, 2, output, 2, 37);
            const double gain = std::pow(10., -12. / 20.);
            double pcmError = 0;
            for (size_t n = 0; n < left.size(); ++n)
                pcmError = std::max({pcmError, std::abs(outLeft[n] - left[n] * gain), std::abs(outRight[n] - right[n] * gain)});
            check("first listen normal restored graph produces actual attenuated stereo PCM without PDC", pcmError < 1e-7 && graph.pdcLatency == 0);
        }
        if (juce::String(preset.id) == "adjustable-crossfeed")
        {
            auto invalid = session.clone();
            const auto emptyState = juce::MemoryBlock{}.toBase64Encoding();
            invalid["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", emptyState);
            ProcessGraph rejected;
            const auto rejectedLoad = rejected.loadSession(invalid, library);
            const bool retainedSlot = rejectedLoad.isEmpty() && rejected.lanes.size() == 1 && rejected.lanes[0]->slots.size() == 1;
            check("empty crossfeed state retains a missing slot and blocks DSP", retainedSlot && !rejected.lanes[0]->slots[0]->processor
                && rejected.prepare(48000, 256).isNotEmpty());
            juce::String preservedError; const auto preserved = rejected.session(&preservedError);
            check("bad crossfeed state remains lossless rather than replaced by neutral", preservedError.isEmpty()
                && retainedSlot && preserved["lanes"][0]["slots"][0]["state"].toString() == emptyState);
        }
        if (auto* spatial = dynamic_cast<MatrixIrProcessor*>(&processor); spatial && spatial->isPrepared())
        {
            const auto& asset = spatial->originalAsset();
            double rowLeft = 0, rowRight = 0;
            for (size_t n = 0; n < asset.matrix[0].size(); ++n)
            {
                rowLeft += std::abs(double(asset.matrix[0][n])) + std::abs(double(asset.matrix[1][n]));
                rowRight += std::abs(double(asset.matrix[2][n])) + std::abs(double(asset.matrix[3][n]));
            }
            check(juce::String(preset.id) + " authored source-rate peak bound", rowLeft <= 1.000001 && rowRight <= 1.000001 && rowLeft > .89);
            if (juce::String(preset.id) == "gentle-crossfeed")
            {
                auto response = [&](double hz)
                {
                    std::complex<double> sum{};
                    for (size_t n = 0; n < asset.matrix[1].size(); ++n)
                        sum += double(asset.matrix[1][n]) * std::polar(1.0, -juce::MathConstants<double>::twoPi * hz * double(n) / 48000.0);
                    return std::abs(sum);
                };
                check("crossfeed routes delayed low frequencies instead of full-band mono", asset.matrix[1][16] == 0 && asset.matrix[1][17] > 0
                    && std::abs(response(0) - .2) < 1e-8 && response(100) > .19 && response(10000) < .02);
            }
            const int total = int(asset.matrix[0].size()) + 256 + 73;
            std::vector<float> left(size_t(total), 0), right(size_t(total), 0), outLeft(size_t(total), 0), outRight(size_t(total), 0);
            left[0] = .5f; right[11] = -.25f;
            constexpr int sizes[]{1, 31, 257, 97};
            for (int start = 0, blockIndex = 0; start < total; ++blockIndex)
            {
                const int count = std::min(sizes[blockIndex % 4], total - start);
                const float* inputs[]{left.data() + start, right.data() + start};
                float* outputs[]{outLeft.data() + start, outRight.data() + start};
                graph.process(inputs, 2, outputs, 2, count); start += count;
            }
            double peakError = 0;
            auto coefficient = [&](int path, int n) { return n >= 0 && n < int(asset.matrix[0].size()) ? double(asset.matrix[size_t(path)][size_t(n)]) : 0.0; };
            for (int n = 0; n < total; ++n)
            {
                const double expectedLeft = .5 * coefficient(0, n - 256) - .25 * coefficient(1, n - 267);
                const double expectedRight = .5 * coefficient(2, n - 256) - .25 * coefficient(3, n - 267);
                peakError = std::max({peakError, std::abs(outLeft[size_t(n)] - expectedLeft), std::abs(outRight[size_t(n)] - expectedRight)});
            }
            check(juce::String(preset.id) + " actual graph stereo routing matches independent impulse", peakError < 1e-6 && graph.pdcLatency == 256);
            graph.release();
            check(juce::String(preset.id) + " embedded scene prepares at 96 kHz", graph.prepare(96000, 256).isEmpty() && spatial->isPrepared());
        }
    }
    for (const auto mode : {ParametricEqProcessor::PhaseMode::minimumPhase, ParametricEqProcessor::PhaseMode::linearPhase})
    {
        const juce::String tag = mode == ParametricEqProcessor::PhaseMode::linearPhase ? "linear PEQ history " : "minimum PEQ history ";
        ParametricEqProcessor eq(mode); eq.prepareToPlay(48000,256); ParametricEqEditor panel(eq);
        panel.detailView.onClick();
        auto* undo = dynamic_cast<juce::TextButton*>(findControl(panel,"eqUndo"));
        auto* redo = dynamic_cast<juce::TextButton*>(findControl(panel,"eqRedo"));
        auto* flat = dynamic_cast<juce::TextButton*>(findControl(panel,"eqFlat"));
        auto* compare = dynamic_cast<juce::TextButton*>(findControl(panel,"band3Compare"));
        auto* gain = dynamic_cast<juce::Slider*>(findControl(panel,"band3Gain"));
        auto* hz = dynamic_cast<juce::Slider*>(findControl(panel,"band3Hz"));
        auto* q = dynamic_cast<juce::Slider*>(findControl(panel,"band3Q"));
        check(tag+"actual controls exist",undo&&redo&&flat&&compare&&gain&&hz&&q);
        if (!undo||!redo||!flat||!compare||!gain||!hz||!q) continue;
        const auto initial=eq.settings(); const auto latency=eq.getLatencySamples();
        check(tag+"starts empty and buttons fit header",!undo->isEnabled()&&!redo->isEnabled()
            &&panel.getLocalBounds().contains(undo->getBounds())&&!undo->getBounds().intersects(redo->getBounds()));
        {
            juce::Slider::ScopedDragNotification gesture(*gain);
            gain->setValue(-2,juce::sendNotificationSync); gain->setValue(-6,juce::sendNotificationSync);
            check(tag+"slider applies before release and prevents mid-gesture undo",eq.settings().bands[2].gainDb==-6&&!undo->isEnabled());
        }
        const auto edited=eq.settings();undo->onClick();
        check(tag+"one gesture undoes all intermediate values",eq.settings()==initial&&redo->isEnabled()&&!undo->isEnabled());
        { juce::Slider::ScopedDragNotification noop(*gain); gain->setValue(gain->getValue(),juce::sendNotificationSync); }
        check(tag+"no-op preserves redo",redo->isEnabled());redo->onClick();
        check(tag+"redo restores exact raw parameters",eq.settings()==edited);
        {juce::Slider::ScopedDragNotification held(*gain);const auto heldState=eq.settings();undo->onClick();
            check(tag+"nonempty history cannot apply during active gesture",!undo->isEnabled()&&eq.settings()==heldState);}
        undo->onClick();
        { juce::Slider::ScopedDragNotification gesture(*q);q->setValue(1.5,juce::sendNotificationSync); }
        check(tag+"new edit clears redo",!redo->isEnabled()&&eq.settings().bands[2].q==1.5f);
        auto before=eq.settings();gain->keyPressed(juce::KeyPress(juce::KeyPress::upKey));
        check(tag+"actual slider arrow is an edit",eq.settings()!=before&&undo->isEnabled());undo->onClick();
        check(tag+"arrow undoes one step",eq.settings()==before);
        gain->showTextBox(); juce::TextEditor* inputText=nullptr;
        for(auto* child:gain->getChildren())if(auto* label=dynamic_cast<juce::Label*>(child))inputText=label->getCurrentTextEditor();
        if(inputText)inputText->setText("-5 dB",false);
        gain->hideTextBox(false);
        check(tag+"committed actual numeric field records a complete edit",inputText&&eq.settings().bands[2].gainDb==-5&&undo->isEnabled());
        undo->onClick();check(tag+"numeric field undo restores complete prior tuning",eq.settings()==before);
        juce::MouseWheelDetails wheel{};wheel.deltaY=.2f;
        const auto wheelTime=juce::Time::getCurrentTime();
        gain->mouseWheelMove(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),{10,10},juce::ModifierKeys(),
            1,0,0,0,0,gain,gain,wheelTime,{10,10},wheelTime,0,false),wheel);
        check(tag+"wheel gesture edits actual parameter",eq.settings()!=before);undo->onClick();
        check(tag+"wheel undo restores complete tuning",eq.settings()==before);
        {
            juce::Slider::ScopedDragNotification gesture(*gain);gain->setValue(-4,juce::sendNotificationSync);
        }
        before=eq.settings();
        const auto now=juce::Time::getCurrentTime();
        const auto event=[&](juce::Component* target,juce::Point<float> point,bool dragging,int clicks=1,int modifiers=juce::ModifierKeys::leftButtonModifier)
        {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(modifiers),
            1,0,0,0,0,target,target,now,point,now,clicks,dragging);};
        gain->mouseDoubleClick(event(gain,{10,10},false,2));
        check(tag+"double click still applies default immediately",eq.settings().bands[2].gainDb==0);undo->onClick();
        check(tag+"double click undo restores prior gain",eq.settings()==before);
        flat->onClick();check(tag+"FLAT restores all defaults",eq.settings()==initial);undo->onClick();
        check(tag+"FLAT is one full-parameter step",eq.settings()==before);
        ParametricEqProcessor source;source.setParameterPlain("band2Gain",-4);source.setParameterPlain("preamp",-3);
        juce::MemoryBlock profile;source.getStateInformation(profile);
        const auto file=directory.getChildFile(mode==ParametricEqProcessor::PhaseMode::linearPhase?"linear-undo.eqp":"minimum-undo.eqp");
        const bool written=file.replaceWithData(profile.getData(),profile.getSize());
        check(tag+"profile load is one step",written&&panel.loadProfile(file).isEmpty()&&eq.settings()==source.settings());undo->onClick();
        check(tag+"profile undo restores all previous values",eq.settings()==before);
        const auto invalid=directory.getChildFile(mode==ParametricEqProcessor::PhaseMode::linearPhase?"linear-undo-invalid.eqp":"minimum-undo-invalid.eqp");
        check(tag+"invalid file preserves current values and redo",invalid.replaceWithText("invalid")&&panel.loadProfile(invalid).isNotEmpty()
            &&eq.settings()==before&&redo->isEnabled());
        {juce::Slider::ScopedDragNotification gesture(*gain);gain->setValue(3,juce::sendNotificationSync);}
        before=eq.settings();check(tag+"headroom changes preamp",panel.reserveHeadroom().isEmpty()&&eq.settings().preampDb<before.preampDb);
        undo->onClick();check(tag+"headroom undo preserves all other settings",eq.settings()==before);
        compare->onClick();check(tag+"band comparison is undoable",eq.settings().bands[2].gainDb==0&&undo->isEnabled());
        undo->onClick();check(tag+"comparison undo restores gain and clears hidden recall",eq.settings()==before&&compare->getButtonText()=="0 dB");
        before=eq.settings();
        {juce::Slider::ScopedDragNotification held(*gain);gain->keyPressed(juce::KeyPress(juce::KeyPress::upKey));
            check(tag+"arrow during held drag stays in the existing gesture",eq.settings()!=before&&!undo->isEnabled());}
        undo->onClick();check(tag+"combined drag and arrow undo once",eq.settings()==before);
        eq.setParameterPlain("band3Gain",-5);eq.setParameterPlain("band3Gain",3);
        check(tag+"unbracketed foreign ABA invalidates history",!undo->isEnabled()&&!redo->isEnabled());
        {
            juce::Slider::ScopedDragNotification interrupted(*gain);gain->setValue(-2,juce::sendNotificationSync);
            std::thread writer([&]{eq.setParameterPlain("band3Hz",1500);});writer.join();
            gain->setValue(-3,juce::sendNotificationSync);
        }
        check(tag+"foreign change discards open-gesture snapshot",!undo->isEnabled()&&!redo->isEnabled()
            &&eq.settings().bands[2].frequencyHz==1500&&eq.settings().bands[2].gainDb==-3);
        {juce::Slider::ScopedDragNotification gesture(*gain);gain->setValue(-4,juce::sendNotificationSync);}
        const bool historyBeforeForeign=undo->isEnabled();
        std::thread writer([&]{eq.setParameterPlain("band3Gain",-9);});writer.join();undo->onClick();
        check(tag+"non-message-thread change cannot be overwritten by stale undo",historyBeforeForeign&&eq.settings().bands[2].gainDb==-9&&!undo->isEnabled()&&!redo->isEnabled());
        flat->onClick();const auto area=panel.plot();
        const juce::Point<float> point(area.getX()+float(std::log(50.)/std::log(1000.))*area.getWidth(),area.getCentreY());
        const auto beforeLocked = eq.settings();
        const auto diagonal = point.translated(30, -14);
        const auto drag = [&](int modifiers = juce::ModifierKeys::leftButtonModifier)
        { return event(&panel, point, true, 1, modifiers).withNewPosition(diagonal); };
        panel.mouseDown(event(&panel, point, false));
        panel.mouseDrag(drag(juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier));
        const auto lockedBand = eq.settings().bands[2];
        panel.mouseUp(drag(0));
        undo->onClick();
        check(tag+"Shift-drag changes gain without shifting the band and undo restores the full EQ",
            lockedBand.frequencyHz == beforeLocked.bands[2].frequencyHz && lockedBand.gainDb > beforeLocked.bands[2].gainDb
            && eq.settings() == beforeLocked);
        before=eq.settings();
        panel.mouseDown(event(&panel, point, false));
        panel.mouseDrag(drag());
        panel.mouseUp(drag(0));
        check(tag+"curve edits both frequency and gain",eq.settings().bands[2].frequencyHz!=before.bands[2].frequencyHz&&eq.settings().bands[2].gainDb!=before.bands[2].gainDb);
        check(tag+"keyboard undo consumed locally",panel.keyPressed(juce::KeyPress('z',juce::ModifierKeys::commandModifier,0))&&eq.settings()==before);
        check(tag+"keyboard redo restores curve",panel.keyPressed(juce::KeyPress('z',juce::ModifierKeys::commandModifier|juce::ModifierKeys::shiftModifier,0))&&eq.settings()!=before);
        const auto beforePointReset = eq.settings();
        const auto& band = beforePointReset.bands[2];
        const auto resetPoint = juce::Point<float>(
            area.getX() + float(std::log(double(band.frequencyHz) / 20.) / std::log(1000.)) * area.getWidth(),
            area.getCentreY() - band.gainDb * area.getHeight() / 48.f);
        panel.mouseDown(event(&panel,resetPoint,false)); panel.mouseUp(event(&panel,resetPoint,false));
        const bool singleClickKeptTuning = eq.settings() == beforePointReset;
        panel.mouseDown(event(&panel,resetPoint,false,2)); panel.mouseUp(event(&panel,resetPoint,false,2));
        auto neutralBand = beforePointReset;
        neutralBand.bands[2].gainDb = 0.f;
        check(tag+"double-clicking curve point resets only its gain",singleClickKeptTuning && eq.settings()==neutralBand);
        undo->onClick();
        check(tag+"curve point reset is a single undo step",eq.settings()==beforePointReset);
        eq.setParameterPlain("band3Hz",1000);eq.setParameterPlain("band3Gain",0); // Explicit external history boundary.
        for(int i=1;i<=65;++i){juce::Slider::ScopedDragNotification gesture(*hz);hz->setValue(1000+i,juce::sendNotificationSync);}
        for(int i=0;i<64;++i)undo->onClick();
        check(tag+"bounded64 edits retain exact oldest available setting",eq.settings().bands[2].frequencyHz==1001&&!undo->isEnabled());
        flat->onClick();
        if(mode==ParametricEqProcessor::PhaseMode::linearPhase)
        {
            {juce::Slider::ScopedDragNotification gesture(*gain);gain->setValue(-6,juce::sendNotificationSync);}
            juce::MemoryBlock pending;eq.getStateInformation(pending);
            check(tag+"pending target still refuses successful save",pending.getSize()==0&&!eq.stateSaveSucceeded());
            uint64_t frame=0;juce::MidiBuffer midi;juce::AudioBuffer<float> audio(2,256);
            const auto process=[&]{for(int n=0;n<256;++n,++frame){const float sample=float(.02*std::sin(2*juce::MathConstants<double>::pi*997*double(frame)/48000));for(int ch=0;ch<2;++ch)audio.setSample(ch,n,sample);}eq.processBlock(audio,midi);};
            auto deadline=juce::Time::getMillisecondCounterHiRes()+10000;
            do{process();juce::Thread::sleep(1);}while(!eq.linearRequestedIsAudible()&&juce::Time::getMillisecondCounterHiRes()<deadline);
            check(tag+"new tuning becomes audible through existing FIR",eq.linearRequestedIsAudible()&&eq.linearAudibleSettings()==eq.settings());
            undo->onClick();deadline=juce::Time::getMillisecondCounterHiRes()+10000;
            do{process();juce::Thread::sleep(1);}while(!eq.linearRequestedIsAudible()&&juce::Time::getMillisecondCounterHiRes()<deadline);
            double maximum=0;
            for(int block=0;block<160;++block)
            {
                const auto first=frame;process();
                if(block>96)for(int n=0;n<256;++n)for(int ch=0;ch<2;++ch)
                    maximum=std::max(maximum,std::abs(double(audio.getSample(ch,n))-.02*std::sin(2*juce::MathConstants<double>::pi*997*double(first+n-latency)/48000)));
            }
            eq.getCurrentProfileState(pending);
            check(tag+"undo returns heard flat response without reset or geometry change",eq.linearRequestedIsAudible()&&eq.settings()==initial
                &&eq.getLatencySamples()==latency&&eq.linearTapCount()==16383&&maximum<2e-6&&eq.stateSaveSucceeded()&&pending.getSize()==60);
        }
        check(tag+"actual panel with history controls renders",panel.screenshot(directory.getChildFile(mode==ParametricEqProcessor::PhaseMode::linearPhase?"parametric-undo-linear.png":"parametric-undo-minimum.png")).isEmpty());
    }
    for (const auto mode : {ParametricEqProcessor::PhaseMode::minimumPhase, ParametricEqProcessor::PhaseMode::linearPhase})
    {
        const bool linearMode = mode == ParametricEqProcessor::PhaseMode::linearPhase;
        const juce::String tag = linearMode ? "linear EQ A/B " : "minimum EQ A/B ";
        ParametricEqProcessor eq(mode); eq.prepareToPlay(48000, 256);
        auto panel = std::make_unique<ParametricEqEditor>(eq);
        auto button = [&](const char* id) { return dynamic_cast<juce::TextButton*>(findControl(*panel, id)); };
        auto slider = [&](const char* id) { return dynamic_cast<juce::Slider*>(findControl(*panel, id)); };
        panel->detailView.onClick();
        auto* a = button("eqCompareA"); auto* b = button("eqCompareB"); auto* copy = button("eqCopyTuning");
        auto* undo = button("eqUndo"); auto* redo = button("eqRedo"); auto* flat = button("eqFlat");
        auto* gain = slider("band3Gain"); auto* hz = slider("band3Hz"); auto* q = slider("band3Q"); auto* pre = slider("preamp");
        check(tag + "actual panel exposes both banks and Copy with existing controls", a && b && copy && undo && redo && flat && gain && hz && q && pre);
        if (!a || !b || !copy || !undo || !redo || !flat || !gain || !hz || !q || !pre) continue;
        const auto initial = eq.settings(); const auto latency = eq.getLatencySamples(); const auto taps = eq.linearTapCount();
        const juce::Rectangle<int> subtitle(302, 86, panel->getWidth() - 580, 16);
        bool fit = true;
        for (auto* control : {a, b, copy}) fit &= panel->getLocalBounds().contains(control->getBounds())
            && !control->getBounds().intersects(subtitle) && !control->getBounds().intersects(undo->getBounds());
        check(tag + "initial banks leave targets untouched and fit clear of original subtitle and Undo", fit && eq.settings() == initial
            && a->getToggleState() && !b->getToggleState() && !copy->isEnabled() && !undo->isEnabled());
        auto tune = [](juce::Slider& control, double value)
        { juce::Slider::ScopedDragNotification gesture(control); control.setValue(value, juce::sendNotificationSync); };
        tune(*hz, 1234.5); tune(*gain, -6); tune(*q, 1.7); const auto beforePreamp = eq.settings(); tune(*pre, -2.5);
        const auto tuningA = eq.settings(); copy->onClick();
        check(tag + "Copy changes no parameter and disables equal-bank copy", eq.settings() == tuningA && !copy->isEnabled());
        undo->onClick();
        check(tag + "Copy adds no Undo step", eq.settings() == beforePreamp); redo->onClick();
        b->onClick();
        check(tag + "copied bank selects identical complete target without losing tuning", eq.settings() == tuningA && b->getToggleState() && !a->getToggleState());
        tune(*hz, 2200); tune(*gain, -3); tune(*q, .8); tune(*pre, -5);
        const auto tuningB = eq.settings(); a->onClick();
        check(tag + "A recalls frequency gain Q preamp and all other targets exactly", eq.settings() == tuningA && a->getToggleState());
        undo->onClick();
        check(tag + "bank recall is one Undo step and keeps selected bank", eq.settings() == tuningB && a->getToggleState());
        redo->onClick(); check(tag + "Redo restores whole recalled target", eq.settings() == tuningA);
        b->onClick(); check(tag + "B retains its independent full tuning", eq.settings() == tuningB
            && copy->getButtonText().contains(juce::String::fromUTF8("B → A")));
        a->onClick();
        {
            juce::Slider::ScopedDragNotification gesture(*gain); const auto before = eq.settings();
            b->onClick(); copy->onClick();
            check(tag + "direct stale switch and copy callbacks cannot interrupt a knob gesture", eq.settings() == before && a->getToggleState()
                && !a->isEnabled() && !b->isEnabled() && !copy->isEnabled());
        }
        b->onClick(); check(tag + "rejected busy Copy did not overwrite inactive tuning", eq.settings() == tuningB); a->onClick();
        auto* compare = button("band3Compare"); if (compare) compare->onClick();
        const auto zero = eq.settings(); b->onClick(); a->onClick();
        check(tag + "bank switch captures visible zero gain and clears temporary per-band return", compare && eq.settings() == zero
            && compare->getButtonText() == "0 dB" && !compare->isEnabled());
        eq.setParameterPlain("preamp", -7); const auto foreign = eq.settings(); b->onClick();
        check(tag + "unbracketed foreign write preserves inactive B", eq.settings() == tuningB);
        a->onClick(); check(tag + "foreign write stays in its selected A", eq.settings() == foreign); b->onClick();
        std::thread foreignWriter([&] { eq.setParameterPlain("band3Gain", -8); }); foreignWriter.join();
        const auto threaded = eq.settings(); a->onClick(); b->onClick();
        check(tag + "off-thread write retains edited B and inactive A", eq.settings() == threaded);
        a->onClick(); check(tag + "foreign history invalidation leaves inactive A recallable", eq.settings() == foreign); b->onClick();
        flat->onClick(); tune(*pre, -6); copy->onClick(); b->onClick(); tune(*pre, -12); a->onClick();
        juce::MemoryBlock pending; eq.getStateInformation(pending);
        if (linearMode) check(tag + "pending bank target keeps prepared save blocked", pending.isEmpty() && !eq.stateSaveSucceeded());
        juce::MidiBuffer midi; juce::AudioBuffer<float> audio(2, 256);
        auto process = [&]
        {
            for (int n = 0; n < 256; ++n) { audio.setSample(0, n, .125f); audio.setSample(1, n, -.0625f); }
            eq.processBlock(audio, midi);
        };
        auto settle = [&]
        {
            const auto deadline = juce::Time::getMillisecondCounterHiRes() + 15000;
            do { process(); if (linearMode) juce::Thread::sleep(1); }
            while (linearMode && !eq.linearRequestedIsAudible() && juce::Time::getMillisecondCounterHiRes() < deadline);
            for (int block = 0; block < 200; ++block) process();
            return !linearMode || eq.linearRequestedIsAudible();
        };
        auto pcmError = [&](double db)
        {
            double maximum = 0; const double gain = std::pow(10., db / 20.);
            for (int n = 0; n < 256; ++n)
            {
                maximum = std::max(maximum, std::abs(double(audio.getSample(0, n)) - .125 * gain));
                maximum = std::max(maximum, std::abs(double(audio.getSample(1, n)) + .0625 * gain));
            }
            return maximum;
        };
        const bool heardA = settle(); const double errorA = pcmError(-6);
        check(tag + "A recall changes actual offline stereo PCM", heardA && errorA < 1e-6);
        b->onClick(); a->onClick(); b->onClick();
        const bool heardB = settle(); const double errorB = pcmError(-12);
        check(tag + "rapid switching adopts final B PCM with unchanged latency and phase", heardB && errorB < 1e-6
            && eq.getLatencySamples() == latency && eq.linearTapCount() == taps && eq.phaseMode() == mode);
        eq.getStateInformation(pending); EqSettings saved;
        ParametricEqProcessor recalled(mode); recalled.setStateInformation(pending.getData(), int(pending.getSize()));
        check(tag + "saved state restores selected B and inactive A", eq.stateSaveSucceeded() && pending.getSize() == 128
            && recalled.stateWasAccepted() && recalled.tuningComparisonSelection() == 1 && recalled.settings() == eq.settings()
            && recalled.selectTuningComparison(0) && recalled.settings().preampDb == -6);
        juce::MemoryBlock profile; eq.getCurrentProfileState(profile);
        check(tag + "portable profile remains current-only original EQP1", eq.stateSaveSucceeded()
            && profile.getSize() == ParametricEqKernel::stateSize && ParametricEqKernel::decodeState(profile.getData(), profile.getSize(), saved) && saved == eq.settings());
        const auto profileFile = directory.getChildFile(linearMode ? "eq-comparison-linear.eqp" : "eq-comparison-minimum.eqp");
        juce::MemoryBlock onDisk;
        check(tag + "actual profile export remains exact portable bytes", panel->saveProfile(profileFile).isEmpty()
            && profileFile.loadFileAsData(onDisk) && onDisk == profile);
        // Corrupt only inactive A. The selected B and both prior banks must survive.
        auto corrupt = pending; static_cast<uint8_t*>(corrupt.getData())[8 + 4 + 3] = 0x7f;
        recalled.setStateInformation(pending.getData(), int(pending.getSize()));
        recalled.setStateInformation(corrupt.getData(), int(corrupt.getSize()));
        const bool rejected = !recalled.stateWasAccepted();
        juce::MemoryBlock retained; recalled.getStateInformation(retained);
        check(tag + "malformed inactive bank rejects whole restore", rejected && retained == pending
            && recalled.tuningComparisonSelection() == 1 && recalled.settings().preampDb == -12
            && recalled.selectTuningComparison(0) && recalled.settings().preampDb == -6);
        recalled.setStateInformation(profile.getData(), int(profile.getSize()));
        check(tag + "legacy profile load resets both banks and selects A", recalled.stateWasAccepted()
            && recalled.tuningComparisonSelection() == 0 && recalled.settings() == saved
            && recalled.selectTuningComparison(1) && recalled.settings() == saved);
        recalled.getStateInformation(retained);
        ParametricEqProcessor sameTuning(mode); sameTuning.setStateInformation(retained.getData(), int(retained.getSize()));
        check(tag + "identical B still preserves selected letter", retained.getSize() == 128 && sameTuning.stateWasAccepted()
            && sameTuning.tuningComparisonSelection() == 1 && sameTuning.settings() == saved);
        a->onClick(); const bool finalA = settle();
        check(tag + "return to A restores its heard attenuation", finalA && pcmError(-6) < 1e-6);
        if (linearMode)
        {
            b->onClick(); const bool baselineReady = settle();
            check(tag + "refusal reference is the fully admitted B before invalid import", baselineReady && pcmError(-12) < 1e-6);
            const auto heard = eq.linearAudibleSettings(); const auto impulse = eq.linearPreparedImpulse();
            double dcGain = 0; for (const float tap : impulse) dcGain += tap;
            ParametricEqProcessor rejected;
            rejected.setParameterPlain("band3Hz", 20); rejected.setParameterPlain("band3Gain", 12); rejected.setParameterPlain("band3Q", 8);
            juce::MemoryBlock bad; rejected.getStateInformation(bad);
            const auto file = directory.getChildFile("eq-ab-refused.eqp"); file.replaceWithData(bad.getData(), bad.getSize());
            const auto loaded = panel->loadProfile(file); a->onClick(); b->onClick();
            const auto deadline = juce::Time::getMillisecondCounterHiRes() + 15000;
            do { process(); juce::Thread::sleep(1); }
            while (eq.linearEditPending() && juce::Time::getMillisecondCounterHiRes() < deadline);
            for (int block = 0; block < 200; ++block) process();
            eq.getStateInformation(pending);
            check(tag + "unrenderable B keeps previous admitted FIR PCM and refuses prepared save", loaded.isEmpty()
                && !eq.linearEditPending() && !eq.linearRequestedIsAudible() && eq.linearError().contains("0.10 dB")
                && eq.linearAudibleSettings() == heard && eq.linearPreparedImpulse() == impulse && eq.getLatencySamples() == latency
                && pending.isEmpty() && !eq.stateSaveSucceeded() && std::abs(double(audio.getSample(0,255)) - .125 * dcGain) < 1e-6);
            if (auto* observation = cases.getLast().getDynamicObject())
            {
                observation->setProperty("baselineReady", baselineReady);
                observation->setProperty("importError", loaded);
                observation->setProperty("pending", eq.linearEditPending());
                observation->setProperty("requestedAudible", eq.linearRequestedIsAudible());
                observation->setProperty("linearError", eq.linearError());
                observation->setProperty("audibleSettingsEqual", eq.linearAudibleSettings() == heard);
                observation->setProperty("audibleImpulseEqual", eq.linearPreparedImpulse() == impulse);
                observation->setProperty("latencyKept", eq.getLatencySamples() == latency);
                observation->setProperty("savedBytes", int(pending.getSize()));
                observation->setProperty("stateSaveSucceeded", eq.stateSaveSucceeded());
                observation->setProperty("actualPcm", double(audio.getSample(0,255)));
                observation->setProperty("expectedPcm", .125 * dcGain);
            }
            check(tag + "profile import resets comparison to two copies of imported targets", eq.tuningComparisonSelection() == 1
                && !eq.tuningComparisonDiffers());
            undo->onClick();
            check(tag + "Undo recovers prior targets after refused import while keeping selected B", settle() && pcmError(-12) < 1e-6
                && eq.tuningComparisonSelection() == 1 && eq.tuningComparisonDiffers());
        }
        check(tag + "actual hardware panel with A/B and original controls renders", panel->screenshot(directory.getChildFile(
            linearMode ? "eq-comparison-linear.png" : "eq-comparison-minimum.png")).isEmpty());
        const auto beforeClose = eq.settings(); const int selectedBeforeClose = eq.tuningComparisonSelection(); panel.reset();
        ParametricEqEditor reopened(eq);
        auto* reopenedA = dynamic_cast<juce::TextButton*>(findControl(reopened, "eqCompareA"));
        auto* reopenedB = dynamic_cast<juce::TextButton*>(findControl(reopened, "eqCompareB"));
        auto* reopenedCopy = dynamic_cast<juce::TextButton*>(findControl(reopened, "eqCopyTuning"));
        check(tag + "folding retains selected letter and current targets", reopenedA && reopenedB && reopenedCopy
            && eq.settings() == beforeClose && (selectedBeforeClose == 0 ? reopenedA : reopenedB)->getToggleState());
        if (reopenedA && reopenedB)
        {
            (selectedBeforeClose == 0 ? reopenedB : reopenedA)->onClick();
            const auto inactive = eq.settings();
            (selectedBeforeClose == 0 ? reopenedA : reopenedB)->onClick();
            check(tag + "reopened editor recalls other owner tuning then returns exactly", inactive != beforeClose
                && eq.settings() == beforeClose && eq.tuningComparisonSelection() == selectedBeforeClose);
        }
    }

    {
        CompressorProcessor effect;
        effect.prepareToPlay(48000, 256);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* panel = dynamic_cast<BuiltinEditor*>(editor.get());
        check("Compressor real processor opens native eight-control panel without fabricated reduction", panel
            && effect.getParameters().size() == 8 && effect.isPrepared() && !effect.hasOutputObservation()
            && effect.gainReductionDb() == 0 && effect.getLatencySamples() == 0);
        if (panel)
        {
            check("Compressor unrelated comparison buttons cannot cover target curve", !panel->dryCompare.isVisible()
                && !panel->returnCompare.isVisible() && !panel->delta.isVisible());
            constexpr const char* ids[]{"thresholdDb", "ratio", "attackMs", "releaseMs", "kneeDb", "makeupDb", "mix", "detectorHighpassHz"};
            constexpr double defaults[]{-18, 2, 10, 150, 6, 0, 1, 0};
            constexpr double targets[]{-24, 4, 20, 250, 12, 3, .5, 120};
            for (size_t n = 0; n < std::size(ids); ++n)
            {
                auto* slider = dynamic_cast<juce::Slider*>(findControl(*panel, ids[n]));
                check(juce::String("Compressor native control exists: ") + ids[n], slider != nullptr);
                if (!slider) continue;
                const auto time = juce::Time::getCurrentTime();
                const juce::Point<float> down(float(slider->getWidth()) / 2, 60);
                const auto event = [&](juce::Point<float> position, bool dragged, int clicks = 1)
                { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
                    juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                    slider, slider, time, down, time, clicks, dragged); };
                slider->setValue(targets[n], juce::sendNotificationSync);
                check(juce::String("Compressor attached target changes immediately: ") + ids[n],
                    std::abs(value(effect, ids[n]) - targets[n]) < .001);
                slider->mouseDown(event(down, false));
                slider->mouseDrag(event(down.translated(0, -30), true));
                check(juce::String("Compressor native drag changes target before release: ") + ids[n],
                    slider->getValue() > targets[n] && std::abs(value(effect, ids[n]) - slider->getValue()) < .001);
                slider->mouseUp(event(down.translated(0, -30), true));
                slider->mouseDoubleClick(event(down, false, 2));
                check(juce::String("Compressor actual double click restores default: ") + ids[n],
                    slider->isDoubleClickReturnEnabled() && std::abs(value(effect, ids[n]) - defaults[n]) < .001);
            }
            auto* release = dynamic_cast<juce::Slider*>(findControl(*panel, "releaseMs"));
            auto* makeup = dynamic_cast<juce::Slider*>(findControl(*panel, "makeupDb"));
            check("Compressor timing tooltip has no inherited limiter lookahead claim", release
                && release->getTooltip().contains("63.2%") && !release->getTooltip().contains("3 ms"));
            check("Compressor makeup tooltip explains wet-only manual compensation", makeup
                && makeup->getTooltip().contains(juce::String::fromUTF8("仅湿声")));
        }
        effect.setParameterPlain("thresholdDb", -30); effect.setParameterPlain("ratio", 4);
        juce::AudioBuffer<float> audio(2, 256); juce::MidiBuffer midi;
        const auto fill = [&] { for (int n = 0; n < 256; ++n) { audio.setSample(0, n, .5f); audio.setSample(1, n, -.125f); } };
        fill(); effect.processBlock(audio, midi);
        check("Compressor actual PCM publishes wet detector reduction with linked stereo", effect.hasOutputObservation()
            && effect.gainReductionDb() > 0 && audio.getSample(0, 255) < .5f
            && audio.getSample(0, 255) == -4 * audio.getSample(1, 255));
        juce::MemoryBlock state; effect.getStateInformation(state);
        CompressorProcessor restored; restored.setStateInformation(state.getData(), int(state.getSize()));
        juce::MemoryBlock saved; restored.getStateInformation(saved);
        check("Compressor CMP1 processor targets round trip without serializing live envelope", state.getSize() == 32
            && effect.stateSaveSucceeded() && restored.stateWasAccepted() && saved == state && !restored.hasOutputObservation());
        CompressorProcessor reference; reference.setStateInformation(state.getData(), int(state.getSize()));
        reference.prepareToPlay(48000, 256);
        fill(); reference.processBlock(audio, midi); // Identical previous input history.
        effect.setStateInformation(state.getData(), int(state.getSize()));
        fill(); effect.processBlock(audio, midi); juce::AudioBuffer<float> expected(audio);
        fill(); reference.processBlock(audio, midi);
        double error = 0; for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
            error = std::max(error, std::abs(double(audio.getSample(c,n)) - expected.getSample(c,n)));
        check("Compressor live state recall preserves running envelope PCM", effect.stateWasAccepted() && error == 0);
        auto invalid = state; static_cast<char*>(invalid.getData())[0] = 'X';
        effect.setStateInformation(invalid.getData(), int(invalid.getSize())); effect.getStateInformation(saved);
        check("Compressor corrupt processor restore preserves every target", !effect.stateWasAccepted() && saved == state);
        effect.setParameterPlain("detectorHighpassHz", 120);
        juce::MemoryBlock filteredState; effect.getStateInformation(filteredState);
        restored.setStateInformation(filteredState.getData(), int(filteredState.getSize()));
        restored.getStateInformation(saved);
        check("Compressor detector HPF CMP2 round trip preserves eighth target", filteredState.getSize() == 36
            && restored.stateWasAccepted() && restored.settings().detectorHighpassHz == 120 && saved == filteredState);
        restored.setStateInformation(state.getData(), int(state.getSize()));
        restored.getStateInformation(saved);
        check("Compressor legacy CMP1 restore disables prior detector HPF and preserves bytes", restored.stateWasAccepted()
            && restored.settings().detectorHighpassHz == 0 && saved == state);
        auto* detector = panel ? dynamic_cast<juce::Slider*>(findControl(*panel, "detectorHighpassHz")) : nullptr;
        check("Compressor detector readout and help distinguish programme from detector", detector
            && detector->getTextFromValue(0) == "OFF" && detector->getTextFromValue(120) == "120 Hz"
            && detector->getTooltip().contains(juce::String::fromUTF8("不删除节目低频")));
        check("Compressor detector invalid or out-of-range native text retains current value", detector
            && detector->getValueFromText("invalid") == 120 && detector->getValueFromText("301 Hz") == 120
            && detector->getValueFromText("-1 Hz") == 120 && detector->getValueFromText("0.12kHz") == 120);
        if (detector) detector->setValue(detector->getValueFromText("OFF"), juce::sendNotificationSync);
        check("Compressor detector native OFF entry applies immediately", detector && effect.settings().detectorHighpassHz == 0);
        effect.setParameterPlain("detectorHighpassHz", 120);
        check("Compressor detector panel renders active HPF and existing target plot", panel
            && panel->screenshot(directory.getChildFile("compressor-detector-hpf.png")).isEmpty());
        effect.setParameterPlain("detectorHighpassHz", 0);
        check("Compressor rejects invalid plain parameter without changing valid state", !effect.setParameterPlain("ratio", 0)
            && !effect.setParameterPlain("mix", std::numeric_limits<float>::quiet_NaN()) && effect.settings().ratio == 4);
        check("Compressor actual native controls meter and target plot render", panel
            && panel->screenshot(directory.getChildFile("compressor-native.png")).isEmpty());
        effect.reset(); check("Compressor reset clears observation but retains preparation", effect.isPrepared()
            && !effect.hasOutputObservation() && effect.gainReductionDb() == 0);
        effect.releaseResources(); fill(); effect.processBlock(audio, midi);
        check("Compressor unprepared processor fails silent without a fabricated meter", !effect.isPrepared()
            && !effect.hasOutputObservation() && audio.getMagnitude(0,256) == 0);
    }
    {
        PluginLibrary compressorLibrary;
        const auto* descriptor = PluginLibrary::findBuiltin("stereo-compressor");
        check("Compressor catalog declares actual inclusive sample-rate eligibility", descriptor
            && descriptor->sampleRates.eligibility(8000) == PluginLibrary::SampleRateEligibility::allowed
            && descriptor->sampleRates.eligibility(384000) == PluginLibrary::SampleRateEligibility::allowed
            && descriptor->sampleRates.eligibility(384001) == PluginLibrary::SampleRateEligibility::rejected);
        for (const bool parallel : {false, true})
        {
            ProcessGraph graph; graph.protection = false;
            if (parallel) graph.addLane();
            auto slot = compressorLibrary.builtin("stereo-compressor");
            auto* compressor = slot ? dynamic_cast<CompressorProcessor*>(slot->processor.get()) : nullptr;
            check("Compressor catalog instantiates original processor", compressor != nullptr);
            if (!compressor) continue;
            compressor->setParameterPlain("thresholdDb", -30); compressor->setParameterPlain("ratio", 4);
            graph.lanes[0]->slots.push_back(std::move(slot));
            juce::String error; const auto scene = graph.session(&error); ProcessGraph recalled;
            check("Compressor serial or parallel session restores every slot target", error.isEmpty()
                && recalled.loadSession(scene, compressorLibrary).isEmpty() && !recalled.hasMissing()
                && juce::JSON::toString(recalled.session()) == juce::JSON::toString(scene));
            const bool prepared = graph.prepare(48000, 256).isEmpty();
            check("Compressor zero PDC does not misrepresent recursive input history", prepared && graph.pdcLatency == 0
                && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::unknown);
            CompressorProcessor direct; direct.setParameterPlain("thresholdDb", -30); direct.setParameterPlain("ratio", 4);
            direct.prepareToPlay(48000, 256); juce::MidiBuffer midi;
            double maximumError = 0;
            if (prepared) for (int block = 0; block < 32; ++block)
            {
                std::array<float,256> left{},right{},outLeft{},outRight{};
                juce::AudioBuffer<float> expected(2,256);
                for (int n=0;n<256;++n) { left[size_t(n)] = float(.4*std::sin(.13*(block*256+n))); right[size_t(n)] = -.25f*left[size_t(n)]; expected.setSample(0,n,left[size_t(n)]); expected.setSample(1,n,right[size_t(n)]); }
                direct.processBlock(expected,midi);
                const float* input[]{left.data(),right.data()}; float* output[]{outLeft.data(),outRight.data()};
                graph.process(input,2,output,2,256);
                for (int n=0;n<256;++n) maximumError=std::max({maximumError,
                    std::abs(double(outLeft[size_t(n)])-expected.getSample(0,n)-(parallel?left[size_t(n)]:0)),
                    std::abs(double(outRight[size_t(n)])-expected.getSample(1,n)-(parallel?right[size_t(n)]:0))});
            }
            check(juce::String("Compressor actual graph PCM matches direct processor: ") + (parallel?"parallel dry send":"serial"), prepared && maximumError < 1e-6);
            graph.release();
            if (!parallel)
            {
                check("Compressor global 8x runs actual processor at 384 kHz", graph.setOversamplingFactor(8).isEmpty()
                    && graph.prepare(48000,256).isEmpty() && compressor->preparedSampleRate() == 384000
                    && graph.preparedInputHistory().kind == PreparedInputHistory::Kind::unknown);
                graph.release();
                auto damaged = scene.clone(); juce::MemoryBlock bad; bad.setSize(4,true);
                damaged["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state",bad.toBase64Encoding());
                ProcessGraph missing;
                check("Compressor damaged session preserves missing state instead of silently defaulting", missing.loadSession(damaged,compressorLibrary).isEmpty()
                    && missing.hasMissing() && missing.session()["lanes"][0]["slots"][0]["state"].toString() == bad.toBase64Encoding());
            }
        }
        ProcessGraph quiet; quiet.protection=false; quiet.master.gainDb=-33;
        auto slot=compressorLibrary.builtin("stereo-compressor");
        if (auto* compressor=dynamic_cast<CompressorProcessor*>(slot->processor.get())) compressor->setParameterPlain("thresholdDb",-72);
        quiet.lanes[0]->slots.push_back(std::move(slot)); juce::String error; const auto scene=quiet.session(&error);
        check("Compressor exports quiet editable real scene without starting hardware", error.isEmpty()
            && directory.getChildFile("compressor-scene.aura").replaceWithText(juce::JSON::toString(scene)));
    }

    {
        CompressorProcessor effect; effect.setParameterPlain("ratio",1); effect.setParameterPlain("makeupDb",12);
        effect.prepareToPlay(48000,256); juce::AudioBuffer<float> audio(2,256); juce::MidiBuffer midi;
        const auto fill=[&](float x) { for(int c=0;c<2;++c) for(int n=0;n<256;++n) audio.setSample(c,n,x); };
        CompressorProcessor unprepared; fill(.125f); unprepared.processBlock(audio,midi);
        check("Compressor containment unprepared processing latches silent failure",unprepared.processingFailed()
            && !unprepared.hasOutputObservation() && audio.getMagnitude(0,256)==0);
        fill(.125f); effect.processBlock(audio,midi);
        check("Compressor containment valid programme remains observed without fault", !effect.processingFailed()
            && effect.hasOutputObservation() && audio.getSample(0,0)>.125f);
        fill(.125f); audio.setSample(1,255,std::numeric_limits<float>::max()/2);
        effect.processBlock(audio,midi);
        check("Compressor containment finite output overflow latches entire block failure", effect.processingFailed()
            && !effect.hasOutputObservation() && audio.getMagnitude(0,256)==0);
        fill(.125f); effect.processBlock(audio,midi);
        check("Compressor containment valid later PCM cannot silently heal fault", effect.processingFailed()
            && !effect.hasOutputObservation() && audio.getMagnitude(0,256)==0);
        effect.reset(); juce::MemoryBlock state; effect.getStateInformation(state);
        effect.setStateInformation(state.getData(),int(state.getSize()));
        check("Compressor containment reset and target restore preserve fault", effect.processingFailed() && effect.stateWasAccepted());
        effect.releaseResources(); effect.prepareToPlay(0,256);
        check("Compressor containment release and rejected preparation preserve fault", effect.processingFailed() && !effect.isPrepared());
        effect.prepareToPlay(48000,256); fill(.125f); effect.processBlock(audio,midi);
        check("Compressor containment successful fresh preparation rearms healthy PCM", !effect.processingFailed()
            && effect.hasOutputObservation() && audio.getMagnitude(0,256)>0);
        fill(.125f); audio.setSample(0,255,std::numeric_limits<float>::quiet_NaN()); effect.processBlock(audio,midi);
        check("Compressor containment nonfinite input also latches after full block zero", effect.processingFailed() && audio.getMagnitude(0,256)==0);
        for(const bool master:{false,true})
        {
            PluginLibrary library; ProcessGraph graph; graph.protection=false;
            auto slot=library.builtin("stereo-compressor");
            if(auto* processor=dynamic_cast<CompressorProcessor*>(slot->processor.get()))
            { processor->setParameterPlain("ratio",1);processor->setParameterPlain("makeupDb",12); }
            (master?graph.master.slots:graph.lanes[0]->slots).push_back(std::move(slot));
            const bool prepared=graph.prepare(48000,256).isEmpty();
            std::array<float,256> left{},right{},outLeft{},outRight{}; left.back()=std::numeric_limits<float>::infinity();
            const float* input[]{left.data(),right.data()};float* output[]{outLeft.data(),outRight.data()};
            const bool clean=!graph.hasPluginFailure();
            if(prepared) graph.process(input,2,output,2,256);
            check("Compressor containment retains existing nonfinite input sanitation",prepared&&clean&&!graph.hasPluginFailure());
            left.back()=std::numeric_limits<float>::max()/2;
            if(prepared) graph.process(input,2,output,2,256);
            check(juce::String("Compressor containment graph exposes actual ")+(master?"MASTER":"lane")+" fault", prepared && clean
                && graph.hasPluginFailure() && graph.pluginFailure()=="Stereo compressor audio processing failed.");
            graph.release();
            check("Compressor containment released graph keeps diagnostic until fresh prepare", graph.hasPluginFailure()
                && graph.prepare(48000,256).isEmpty() && !graph.hasPluginFailure() && graph.pluginFailure().isEmpty());
        }
    }

    {
        DynamicEqProcessor effect;juce::MidiBuffer midi;
        effect.prepareToPlay(48000,256);juce::AudioBuffer<float> block(2,256);
        for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)block.setSample(ch,n,n%7==0?-0.f:float(.2*std::sin(n*.13+ch)));
        juce::AudioBuffer<float> dry;dry.makeCopyOf(block);effect.processBlock(block,midi);
        bool exact=true;for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)
            exact&=std::bit_cast<std::uint32_t>(block.getSample(ch,n))==std::bit_cast<std::uint32_t>(dry.getSample(ch,n));
        check("dynamic EQ default actual processor is bit-exact dry with zero reported delay",effect.isPrepared()&&exact&&effect.getLatencySamples()==0);
        effect.setParameterPlain("rangeDb",12);effect.setParameterPlain("thresholdDb",-60);effect.setParameterPlain("attackMs",.1f);
        for(int part=0;part<100;++part)
        {
            for(int n=0;n<256;++n)for(int ch=0;ch<2;++ch)block.setSample(ch,n,float(.5*std::sin(2*juce::MathConstants<double>::pi*(part*256+n)/48)));
            effect.processBlock(block,midi);
        }
        check("dynamic EQ actual processor publishes linked attenuation and real peak",effect.sourceReductionDb()>11.9f
            &&effect.hasOutputPeakObservation()&&std::isfinite(effect.estimatedOutputPeak())&&!effect.processingFailed());
        juce::MemoryBlock saved;effect.getStateInformation(saved);const auto settings=effect.settings();
        check("dynamic EQ state has owned DEQ1 magic and fixed size",effect.stateSaveSucceeded()&&saved.getSize()==32
            &&std::memcmp(saved.getData(),"DEQ1",4)==0);
        DynamicEqProcessor restored;restored.setStateInformation(saved.getData(),int(saved.getSize()));
        check("dynamic EQ restores every target with fresh unprepared history",restored.stateWasAccepted()&&restored.settings()==settings&&!restored.isPrepared());
        auto bad=saved;static_cast<unsigned char*>(bad.getData())[0]='X';restored.setStateInformation(bad.getData(),int(bad.getSize()));
        check("dynamic EQ malformed state preserves all previous targets atomically",!restored.stateWasAccepted()&&restored.settings()==settings);
        restored.setStateInformation(saved.getData(),int(saved.getSize())-1);
        check("dynamic EQ truncated state cannot partly apply",!restored.stateWasAccepted()&&restored.settings()==settings);
        bad=saved;const std::uint32_t nanBits=0x7fc00000u;std::memcpy(static_cast<unsigned char*>(bad.getData())+12,&nanBits,4);
        restored.setStateInformation(bad.getData(),int(bad.getSize()));
        check("dynamic EQ nonfinite state rejects before changing valid fields",!restored.stateWasAccepted()&&restored.settings()==settings);
        std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());
        auto* native=dynamic_cast<DynamicEqEditor*>(editor.get());
        check("dynamic EQ opens native response instrument",native&&native->getWidth()==960&&native->getHeight()==624);
        if(native)
        {
            bool controls=true;for(const auto* id:{"frequencyHz","q","thresholdDb","ratio","rangeDb","attackMs","releaseMs"})
            {
                auto* knob=dynamic_cast<juce::Slider*>(findControl(*native,id));
                controls&=knob&&knob->isDoubleClickReturnEnabled()&&knob->getWantsKeyboardFocus();
            }
            auto* range=dynamic_cast<MeteredSlider*>(findControl(*native,"rangeDb"));
            check("dynamic EQ hardware dials keep default reset numeric access and real meter binding",controls&&range&&bool(range->getProperties()["auraSignalMeter"]));
            auto* frequency=dynamic_cast<juce::Slider*>(findControl(*native,"frequencyHz"));
            if(frequency)frequency->setValue(1800,juce::sendNotificationSync);
            check("dynamic EQ frequency knob writes immediately without release",frequency&&effect.settings().frequencyHz==1800);
            const auto handle = [&]
            {
                const auto shape = effect.settings();
                const auto minimum = std::min(-24.f, std::min(shape.outputTrimDb, effect.appliedOutputTrimDb()) - 24.f);
                const auto p = native->plot();
                return juce::Point<float>{
                    p.getX() + float(std::log(double(shape.frequencyHz) / 20.) / std::log(1000.)) * p.getWidth(),
                    p.getY() + ((shape.outputTrimDb - shape.rangeDb) / minimum) * p.getHeight()};
            };
            auto point = handle();
            const auto time=juce::Time::getCurrentTime();
            const auto event=[&](juce::Point<float> position,bool dragged,int clicks=1)
            {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),position,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),1,0,0,0,0,native,native,time,point,time,clicks,dragged);};
            const juce::Point<float> blank{90.f, 180.f};
            const auto beforeBlank = effect.settings();
            native->mouseDown(event(blank,false));
            native->mouseDrag(event(blank.translated(20,10),true));
            native->mouseUp(event(blank.translated(20,10),true));
            juce::MouseWheelDetails wheel{};wheel.deltaY=.1f;
            native->mouseWheelMove(event(blank,false),wheel);
            native->mouseDoubleClick(event(blank,false,2));
            check("dynamic EQ graph background accepts navigation without altering sound",effect.settings()==beforeBlank);
            native->mouseDown(event(point,false));const auto beforeDrag=effect.settings();
            native->mouseDrag(event(point.translated(60,20),true));
            check("dynamic EQ curve writes frequency and range while still dragging",effect.settings().frequencyHz>beforeDrag.frequencyHz
                &&effect.settings().rangeDb>beforeDrag.rangeDb);
            native->mouseUp(event(point.translated(60,20),true));
            const auto beforeGrab = effect.settings();
            point = handle();
            const auto edge = point.translated(6, 4);
            native->mouseDown(event(edge,false));
            const bool stableGrab = effect.settings() == beforeGrab;
            native->mouseDrag(event(edge.translated(8, 2),true));
            check("dynamic EQ off-centre grab preserves the target until it moves",
                stableGrab && effect.settings().frequencyHz > beforeGrab.frequencyHz
                && effect.settings().rangeDb > beforeGrab.rangeDb);
            native->mouseUp(event(edge.translated(8,2),true));
            point = handle();
            const auto qBefore=effect.settings().q;
            native->mouseWheelMove(event(point,false),wheel);check("dynamic EQ curve wheel controls real width",effect.settings().q>qBefore);
            block.clear();effect.processBlock(block,midi);
            check("dynamic EQ live GUI shape request enters real bounded morph",effect.shapeTransitioning()&&!effect.processingFailed());
            check("dynamic EQ actual hardware face render",native->screenshot(directory.getChildFile("dynamic-eq-active.png")).isEmpty());
            point = handle();
            native->mouseDoubleClick(event(point,false,2));
            check("dynamic EQ curve double click restores shape defaults",effect.settings().frequencyHz==1000
                &&effect.settings().q==1&&effect.settings().rangeDb==0);
            check("dynamic EQ curve analytic centre matches fixed-pole kernel gain",std::abs(DynamicEqEditor::responseDb(48000,1000,1,12,1000)+12)<1e-9);
            {
                NativeEditorViewport viewport(editor.release(), {1004, 420});
                const auto settingsBeforeResize = effect.settings();
                const auto wholeFace = [&](int width, int height)
                {
                    viewport.setSize(width, height);
                    const auto bounds = native->getLocalBounds();
                    const auto response = native->plot().getSmallestIntegerContainer();
                    if (bounds != viewport.getLocalBounds() || !bounds.contains(response) || response.getHeight() < 100) return false;
                    std::vector<juce::Rectangle<int>> seen{response};
                    for (const auto* id : {"frequencyHz", "q", "rangeDb", "thresholdDb", "ratio", "attackMs", "releaseMs",
                                           "outputTrimDb", "dynamicEqReset", "dynamicEqOutputPeak", "dynamicEqDetectorMode"})
                    {
                        auto* control = findControl(*native, id);
                        if (!control || !control->isVisible() || !control->getWantsKeyboardFocus()) return false;
                        const auto area = control->getBounds();
                        if (!bounds.contains(area) || area.getWidth() < 76 || area.getHeight() < 30) return false;
                        for (const auto other : seen) if (other.intersects(area)) return false;
                        seen.push_back(area);
                    }
                    return effect.settings() == settingsBeforeResize;
                };
                check("dynamic EQ compact view fits all eight knobs detector peak reset and graph", wholeFace(740, 360));
                check("dynamic EQ compact instrument render", native->screenshot(directory.getChildFile("dynamic-eq-compact.png")).isEmpty());
                point = handle();
                native->mouseMove(event(point, false));
                native->mouseDown(event(point, false));
                native->mouseDrag(event(point.translated(-40, 18), true));
                const bool compactLive = effect.settings().frequencyHz < 1000 && effect.settings().rangeDb > 0;
                native->mouseUp(event(point.translated(-40, 18), true));
                native->mouseDoubleClick(event(handle(), false, 2));
                check("dynamic EQ compact handle uses the visible frequency scale and restores defaults",
                      compactLive && effect.settings() == settingsBeforeResize);
                check("dynamic EQ large view resizes the full response without touching sound", wholeFace(1360, 692));
                check("dynamic EQ primary numerical controls fit minimum embedded first view", wholeFace(1004, 420));
                auto output=directory.getChildFile("dynamic-eq-first-view.png").createOutputStream();juce::PNGImageFormat png;
                check("dynamic EQ production native viewport first-view render",output&&png.writeImageToStream(viewport.createComponentSnapshot(viewport.getLocalBounds()),*output));
            }
        }
        else if(editor)effect.editorBeingDeleted(editor.get());
        for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)block.setSample(ch,n,.2f);
        block.setSample(0,255,std::numeric_limits<float>::quiet_NaN());effect.processBlock(block,midi);
        check("dynamic EQ wrapper exposes first fault and clears full block",effect.processingFailed()&&block.getMagnitude(0,256)==0);
        for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)block.setSample(ch,n,.2f);effect.processBlock(block,midi);
        check("dynamic EQ latched wrapper cannot leak later dry audio",effect.processingFailed()&&block.getMagnitude(0,256)==0);
        effect.reset();block.clear();effect.processBlock(block,midi);
        check("dynamic EQ explicit reset restores prepared processing",!effect.processingFailed()&&effect.isPrepared());
        {
            DynamicEqProcessor lowRate; lowRate.prepareToPlay(8000,256);
            std::unique_ptr<juce::AudioProcessorEditor> lowEditor(lowRate.createEditorAndMakeActive());
            auto* frequency=lowEditor?dynamic_cast<juce::Slider*>(findControl(*lowEditor,"frequencyHz")):nullptr;
            if(frequency)frequency->setValue(20000,juce::sendNotificationSync);
            block.clear();lowRate.processBlock(block,midi);
            check("dynamic EQ prepared low-rate frequency dial cannot request an invalid shape",frequency
                &&frequency->getMaximum()==3599&&lowRate.settings().frequencyHz==3599&&!lowRate.processingFailed());
            check("dynamic EQ out-of-rate numeric input preserves current frequency",frequency
                &&frequency->valueFromTextFunction("20 kHz")==frequency->getValue());
            if(lowEditor)lowRate.editorBeingDeleted(lowEditor.get());
        }
        PluginLibrary library;ProcessGraph graph;graph.protection=false;auto slot=library.builtin("dynamic-eq");
        auto* graphEffect=slot?dynamic_cast<DynamicEqProcessor*>(slot->processor.get()):nullptr;
        check("dynamic EQ registered builtin has real typed processor",graphEffect!=nullptr);
        if(graphEffect)
        {
            graphEffect->setStateInformation(saved.getData(),int(saved.getSize()));graph.lanes[0]->slots.push_back(std::move(slot));
            juce::String error;const auto document=graph.session(&error);ProcessGraph reloaded;
            const auto loadError=reloaded.loadSession(document,library);
            auto* recalled=reloaded.lanes[0]->slots.empty()?nullptr:dynamic_cast<DynamicEqProcessor*>(reloaded.lanes[0]->slots[0]->processor.get());
            check("dynamic EQ graph session restores actual saved targets",error.isEmpty()&&loadError.isEmpty()&&!reloaded.hasMissing()
                &&recalled&&recalled->settings()==settings&&reloaded.prepare(48000,256).isEmpty());
            reloaded.release();graphEffect->setParameterPlain("frequencyHz",20000);
            check("dynamic EQ graph refuses unrepresentable shape at low sample rate",graph.prepare(8000,256).isNotEmpty()
                &&graphEffect->settings().frequencyHz==20000&&!graphEffect->isPrepared());
        }
    }

    {
        DynamicEqProcessor raw,trimmed;
        for(auto* effect:{&raw,&trimmed})
        {effect->setParameterPlain("q",8);effect->setParameterPlain("thresholdDb",-60);effect->setParameterPlain("rangeDb",24);
         effect->setParameterPlain("attackMs",.1f);effect->setParameterPlain("releaseMs",10);}
        trimmed.setParameterPlain("outputTrimDb",-3);
        raw.prepareToPlay(48000,256);trimmed.prepareToPlay(48000,256);
        juce::AudioBuffer<float> before(2,256),after(2,256);juce::MidiBuffer midi;
        double maximumError=0,rawPeak=0,trimPeak=0;bool sameReduction=true;
        const double gain=std::pow(10.,-3./20);
        for(int part=0;part<563;++part)
        {
            for(int n=0;n<256;++n)
            {
                const double time=double(part*256+n)/48000;
                const double gate=juce::jlimit(0.,1.,(time-.2)/.01)*juce::jlimit(0.,1.,(2.5-time)/.01);
                const float sample=float(.95*gate*(int(std::floor((time-.2)/.05))%2==0?1:-1));
                before.setSample(0,n,sample);before.setSample(1,n,-sample);
            }
            after.makeCopyOf(before);raw.processBlock(before,midi);trimmed.processBlock(after,midi);
            sameReduction&=raw.sourceReductionDb()==trimmed.sourceReductionDb();
            for(int ch=0;ch<2;++ch)for(int n=0;n<256;++n)
            {
                rawPeak=std::max(rawPeak,std::abs(double(before.getSample(ch,n))));
                trimPeak=std::max(trimPeak,std::abs(double(after.getSample(ch,n))));
                maximumError=std::max(maximumError,std::abs(double(after.getSample(ch,n))-double(before.getSample(ch,n))*gain));
            }
        }
        check("dynamic EQ explicit output attenuation leaves detector and GR identical",sameReduction&&!raw.processingFailed()&&!trimmed.processingFailed());
        check("dynamic EQ explicit trim is constant waveform scaling not limiter or normalization",maximumError<1e-7&&rawPeak>1&&trimPeak<1);
        juce::MemoryBlock legacy,extended;raw.getStateInformation(legacy);trimmed.getStateInformation(extended);
        check("dynamic EQ zero trim retains exact legacy state shape",legacy.getSize()==32&&std::memcmp(legacy.getData(),"DEQ1",4)==0);
        check("dynamic EQ nonzero trim has explicit extended state",extended.getSize()==36&&std::memcmp(extended.getData(),"DEQ2",4)==0);
        DynamicEqProcessor restored;restored.setStateInformation(extended.getData(),int(extended.getSize()));
        check("dynamic EQ extended state preserves independent output level",restored.stateWasAccepted()&&restored.settings()==trimmed.settings());
        const auto all=restored.settings();auto corrupt=extended;const std::uint32_t nanBits=0x7fc00000u;
        std::memcpy(static_cast<unsigned char*>(corrupt.getData())+32,&nanBits,4);restored.setStateInformation(corrupt.getData(),int(corrupt.getSize()));
        check("dynamic EQ invalid last trim field rejects without partial older controls",!restored.stateWasAccepted()&&restored.settings()==all);
        restored.setStateInformation(legacy.getData(),int(legacy.getSize()));
        check("dynamic EQ legacy restore clears a stale nonzero output target",restored.stateWasAccepted()&&restored.settings().outputTrimDb==0);
        std::unique_ptr<juce::AudioProcessorEditor> editor(raw.createEditorAndMakeActive());auto* native=dynamic_cast<DynamicEqEditor*>(editor.get());
        if(native)
        {
            check("dynamic EQ headroom controls fit the small embedded hardware bay",
                  NativeEditorViewport::fitOwnedEditor(*native, {844, 420}, 14)
                  && native->getWidth() == 844 && native->getHeight() == 420);
            auto* level=dynamic_cast<MeteredSlider*>(findControl(*native,"outputTrimDb"));
            auto* peak=dynamic_cast<juce::Button*>(findControl(*native,"dynamicEqOutputPeak"));
            check("dynamic EQ explicit output dial has first-view numeric reset and meter",level&&level->getBottom()<=420
                &&level->isDoubleClickReturnEnabled()&&bool(level->getProperties()["auraSignalMeter"]));
            check("dynamic EQ measured peak LCD is accessible and actually available",peak&&peak->getWantsKeyboardFocus()&&peak->isEnabled());
            check("dynamic EQ peak risk and headroom controls render",native->screenshot(directory.getChildFile("dynamic-eq-headroom-risk.png")).isEmpty());
            if(level)level->setValue(-3,juce::sendNotificationSync);
            check("dynamic EQ output dial changes its real target before release",raw.settings().outputTrimDb==-3);
            before.clear();raw.processBlock(before,midi);
            check("dynamic EQ manual output move ramps rather than jumping",raw.appliedOutputTrimDb()<0&&raw.appliedOutputTrimDb()>-3);
            for(int n=0;n<4;++n){before.clear();raw.processBlock(before,midi);}
            check("dynamic EQ output ramp reaches exact requested target",raw.appliedOutputTrimDb()==-3);
            native->addToDesktop(0);
            native->setVisible(true);
            const auto choosePeakAction = [&](int item)
            {
                if (!peak) return false;
                peak->onClick();
                auto* menu = juce::Component::getCurrentlyModalComponent();
                if (!menu || menu->getName() != "menu") return false;
                menu->exitModalState(item);
                MSG message{};
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
                {
                    if (message.message == WM_QUIT) { PostQuitMessage(int(message.wParam)); break; }
                    TranslateMessage(&message); DispatchMessageW(&message);
                }
                return true;
            };
            check("dynamic EQ peak menu cancellation leaves the existing output trim",choosePeakAction(0)&&raw.settings().outputTrimDb==-3);
            check("dynamic EQ peak reset requests no audio level mutation",choosePeakAction(1)&&raw.peakHoldClearPending()&&raw.settings().outputTrimDb==-3);
            before.clear();raw.processBlock(before,midi);check("dynamic EQ peak clear is completed by actual processing",!raw.peakHoldClearPending());
            auto* reset=dynamic_cast<juce::Button*>(findControl(*native,"dynamicEqReset"));if(reset)reset->onClick();
            check("dynamic EQ processing reset preserves explicitly reserved output headroom",reset&&raw.settings().outputTrimDb==-3&&raw.settings().rangeDb==0);
            check("dynamic EQ displayed total centre curve includes independent output attenuation",std::abs(DynamicEqEditor::responseDb(48000,1000,1,12,1000,-3)+15)<1e-9);
            if(level)level->setValue(level->getDoubleClickReturnValue(),juce::sendNotificationSync);
            check("dynamic EQ output dial default remains explicitly available",level&&raw.settings().outputTrimDb==0);
            raw.setStateInformation(legacy.getData(), int(legacy.getSize()));
            raw.prepareToPlay(48000, 256);
            before.clear(); raw.processBlock(before, midi);
            const auto liveSettings = raw.settings();
            const double gainBound = DynamicEqKernel::samplePeakGainBound(48000, liveSettings.frequencyHz, liveSettings.q);
            const bool applied = choosePeakAction(2);
            const auto requested = raw.settings().outputTrimDb;
            auto expected = liveSettings;
            expected.outputTrimDb = requested;
            check("dynamic EQ fixed headroom action changes only output trim and bounds full-scale samples",
                applied && requested < -7 && requested > -9 && raw.settings() == expected
                && gainBound * std::pow(10., requested / 20.) <= std::pow(10., -.05));
            raw.setParameterPlain("outputTrimDb", -12);
            check("dynamic EQ headroom action cannot raise already reserved output trim",
                choosePeakAction(2) && raw.settings().outputTrimDb == -12);
            native->removeFromDesktop();
        }
        if(editor)raw.editorBeingDeleted(editor.get());
    }

    runDynamicEqDetectorChecks(check,findControl,directory);
    runIntuitiveChecks(check,directory);
    runTransparentToneChecks(check,directory);
    {
        // Keep this fresh regression's frame out of the existing giant suite.
        struct IsolatedCurveGestures
        {
           #if defined(_MSC_VER)
            __declspec(noinline)
           #elif defined(__GNUC__) || defined(__clang__)
            __attribute__((noinline))
           #endif
            static void run(const std::function<void()>& body) { body(); }
        };
        IsolatedCurveGestures::run([&]
        {
            const GraphicEqCurve flat{{{20,0},{20000,0}},0};std::string error;
            auto effect=std::make_unique<GraphicEqProcessor>();const bool configured=effect->setCurve(flat,error);
            auto owned=std::make_unique<GraphicEqEditor>(*effect);auto& panel=*owned;panel.stopTimer();
            const auto time=juce::Time::getCurrentTime();
            const auto event=[&](juce::Point<float> position,juce::Point<float> down,bool dragged=false,int clicks=1,
                int modifiers=juce::ModifierKeys::leftButtonModifier)
            { return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),position,juce::ModifierKeys(modifiers),
                1,0,0,0,0,&panel,&panel,time,down,time,clicks,dragged); };
            const auto click=[&](juce::Point<float> point,int clicks=1)
            { panel.mouseDown(event(point,point,false,clicks));panel.mouseUp(event(point,point,false,clicks)); };
            const auto doubleClick=[&](juce::Point<float> point)
            {
                // Component::internalMouseUp dispatches the double only after
                // the second complete down/up, not instead of those releases.
                click(point);click(point,2);panel.mouseDoubleClick(event(point,point,false,2));
            };
            auto down=panel.pointPosition({1000,0}),drag=panel.pointPosition({1000,5});
            panel.mouseDown(event(down,down));panel.mouseDrag(event(drag,down,true));panel.mouseUp(event(drag,down,true));
            panel.mouseDoubleClick(event(drag,down,false,2));
            check("curve empty-area READONLY input preserves exact curve and existing host contract",configured && panel.draftCurve()==flat
                && effect->curve()==flat && panel.undoStates.empty() && !panel.graphDragging && !panel.axesFrozen
                && NativeEditorViewport::minimumOwnedEditorSize(panel).isOrigin() && panel.getHeight()==508);
            int submissions=0;panel.setCurveCommitAction([&](auto,auto){++submissions;});
        const auto firstSlot = panel.addPoint.getBounds();
        const auto hover = panel.pointPosition(flat.points.front());
        panel.mouseMove(event(hover,hover));
        const bool discovered = panel.hoveredPoint == 0 && panel.draftCurve() == flat;
        panel.mouseExit(event(hover,hover));
        check("a fresh EQ exposes real point editing and hides inactive history and commit controls",
              discovered && panel.hoveredPoint < 0 && panel.addPoint.isVisible() && panel.deletePoint.isVisible()
              && panel.headroom.isVisible() && !panel.resetCurve.isVisible() && !panel.applyCurve.isVisible()
              && !panel.undoCurve.isVisible() && !panel.redoCurve.isVisible() && submissions == 0);
            down=panel.pointPosition({1000,0});drag=panel.pointPosition({1000,5});
            panel.mouseDown(event(down,down));
            check("curve empty press arms one graph gesture without selecting a remote endpoint",panel.graphDragging && panel.axesFrozen
                && panel.selectedPoint==-1 && panel.gestureStart.has_value() && panel.draftCurve()==flat && panel.undoStates.empty());
            panel.mouseDrag(event(down.translated(0,-3),down,true));
            check("curve empty movement below creation threshold retains the original draft",panel.draftCurve()==flat && panel.selectedPoint==-1);
            panel.mouseDrag(event(drag,down,true));const auto firstCreated=panel.draftCurve();
            {
                const auto plot = panel.plotBounds().getSmallestIntegerContainer();
                auto stream = directory.getChildFile("curve-drag-readout.png").createOutputStream();
                check("curve editor renders the active point readout inside the plot during a drag",
                    stream && juce::PNGImageFormat().writeImageToStream(panel.createComponentSnapshot(plot), *stream));
            }
            panel.mouseDrag(event(panel.pointPosition({1000,6}),down,true));const auto created=panel.draftCurve();
            panel.mouseUp(event(drag,down,true));
            check("curve empty drag creates only one new point and preserves both original endpoints",firstCreated.points.size()==3
                && created.points.size()==3 && created.points.front()==flat.points.front() && created.points.back()==flat.points.back()
                && std::abs(created.points[1].frequencyHz-1000)<.01 && std::abs(created.points[1].gainDb-6)<.001
                && panel.undoStates.size()==1 && !panel.graphDragging && !panel.axesFrozen && submissions==0 && effect->curve()==flat);
            check("the first edit reveals only available curve actions without moving the point keys",
              panel.undoCurve.isVisible() && !panel.redoCurve.isVisible() && panel.canApplyDraft()
              && panel.resetCurve.isVisible() && panel.addPoint.getBounds()==firstSlot);
        panel.undoCurve.onClick();const auto redoCount=panel.redoStates.size();
        check("returning to the saved curve leaves one direct redo without inactive commit keys",
              panel.redoCurve.isVisible() && !panel.undoCurve.isVisible() && !panel.resetCurve.isVisible()
              && !panel.applyCurve.isVisible() && panel.addPoint.getBounds()==firstSlot);
            click(panel.pointPosition({3000,4}));
            check("curve one undo restores flat two points and empty click preserves its redo",panel.draftCurve()==flat
                && panel.undoStates.empty() && redoCount==1 && panel.redoStates.size()==redoCount && !panel.axesFrozen && !panel.graphDragging);
            panel.redoCurve.onClick();
            check("curve redo restores the exact complete empty-drag target",panel.draftCurve()==created && panel.undoStates.size()==1
                && panel.redoStates.empty() && effect->curve()==flat);
            panel.resetCurve.onClick();panel.clearHistory();panel.insertPoint(1000,0);panel.clearHistory();
            const auto three=panel.draftCurve();const auto centre=panel.pointPosition(three.points[1]);
            click(centre.translated(13,0));const bool nearHit=panel.selectedPoint==1;
            panel.mouseDown(event(centre.translated(15,0),centre.translated(15,0)));
            const bool outside=panel.selectedPoint==-1 && panel.graphDragging;panel.mouseUp(event(centre.translated(15,0),centre.translated(15,0)));
            check("curve hit admission uses bounded logical pixels rather than nearest-anywhere",nearHit && outside
                && panel.draftCurve()==three && panel.undoStates.empty());
            const auto grab = centre.translated(8, 5);
            panel.mouseDown(event(grab,grab));drag=panel.pointPosition({1200,3}).translated(8, 5);
            panel.mouseDrag(event(drag,grab,true));panel.mouseUp(event(drag,grab,true));
            const auto moved=panel.draftCurve();
            check("curve near-hit drag moves that existing point as one undo without adding a point",moved.points.size()==3
                && moved.points.front()==three.points.front() && moved.points.back()==three.points.back()
                && std::abs(moved.points[1].frequencyHz - 1200) < 1
                && std::abs(moved.points[1].gainDb - 3) < .01 && panel.undoStates.size()==1);
            panel.clearHistory();const auto resetHz=moved.points[1].frequencyHz;doubleClick(panel.pointPosition(moved.points[1]));
            const bool reset=panel.draftCurve().points.size()==3 && panel.draftCurve().points[1].frequencyHz==resetHz
                && panel.draftCurve().points[1].gainDb==0 && panel.undoStates.size()==1;
            panel.undoCurve.onClick();
            check("curve actual second-release double resets a hit and one undo restores its gain",reset && panel.draftCurve()==moved);
            panel.clearHistory();
            const auto exact = moved.points[1];
            const auto exactGrab = panel.pointPosition(exact).translated(4,2);
            const auto diagonal = exactGrab.translated(24, -12);
            panel.mouseDown(event(exactGrab, exactGrab));
            panel.mouseDrag(event(diagonal, exactGrab, true, 1, juce::ModifierKeys::leftButtonModifier | juce::ModifierKeys::shiftModifier));
            const auto locked = panel.draftCurve().points[1];
            panel.mouseUp(event(diagonal, exactGrab, true));
            panel.undoCurve.onClick();
            check("Shift-drag adjusts curve gain at the exact original frequency and one undo restores the point",
                locked.frequencyHz == exact.frequencyHz && locked.gainDb > exact.gainDb && panel.draftCurve() == moved);
            const auto vertical = exactGrab.translated(0,-12);
            panel.mouseDown(event(exactGrab,exactGrab));panel.mouseDrag(event(vertical,exactGrab,true));
            panel.mouseUp(event(vertical,exactGrab,true));
            const bool onlyGain = panel.draftCurve().points[1].frequencyHz == exact.frequencyHz
                && panel.draftCurve().points[1].gainDb > exact.gainDb && panel.undoStates.size() == 1;
            panel.undoCurve.onClick();
            const auto horizontal = exactGrab.translated(12,0);
            panel.mouseDown(event(exactGrab,exactGrab));panel.mouseDrag(event(horizontal,exactGrab,true));
            panel.mouseUp(event(horizontal,exactGrab,true));
            check("curve one-axis moves preserve the other parameter exactly",onlyGain
                && panel.draftCurve().points[1].frequencyHz > exact.frequencyHz
                && panel.draftCurve().points[1].gainDb == exact.gainDb);
            panel.undoCurve.onClick();panel.clearHistory();
            const auto edge = panel.pointPosition(moved.points.back()).translated(6,0);
            const auto edgeDrag = edge.translated(0,-16);
            panel.mouseDown(event(edge,edge));panel.mouseDrag(event(edgeDrag,edge,true));panel.mouseUp(event(edgeDrag,edge,true));
            const auto raised = panel.draftCurve();
            const bool edgeMoved = raised.points.size() == moved.points.size() && raised.points.back().frequencyHz == 20000.
                && raised.points.back().gainDb > 0. && raised.points[1] == exact && panel.undoStates.size() == 1;
            doubleClick(panel.pointPosition(raised.points.back()).translated(6,0));
            check("curve rightmost handle can be moved and reset from outside its plot edge",edgeMoved && panel.draftCurve() == moved
                && panel.undoStates.size() == 2);
            panel.resetCurve.onClick();panel.clearHistory();doubleClick(panel.pointPosition({2500,-4}));
            const bool inserted=panel.draftCurve().points.size()==3 && panel.draftCurve().points.front()==flat.points.front()
                && panel.draftCurve().points.back()==flat.points.back() && panel.undoStates.size()==1;
            panel.undoCurve.onClick();
            check("curve actual empty double inserts once and remains one undo",inserted && panel.draftCurve()==flat);
            panel.clearHistory();panel.insertPoint(1000,0);panel.insertPoint(2000,0);panel.clearHistory();const auto neighbours=panel.draftCurve();
            down=panel.pointPosition(neighbours.points[1]);drag=panel.pointPosition({20000,4});
            panel.mouseDown(event(down,down));panel.mouseDrag(event(drag,down,true));panel.mouseUp(event(drag,down,true));
            std::string validError;
            check("curve existing point drag retains strict neighbour ordering without rewriting neighbours",panel.draftCurve().points.size()==4
                && panel.draftCurve().points[1].frequencyHz<2000 && panel.draftCurve().points[1].frequencyHz>20
                && panel.draftCurve().points[0]==neighbours.points[0] && panel.draftCurve().points[2]==neighbours.points[2]
                && panel.draftCurve().points[3]==neighbours.points[3] && GraphicEqDesign::validate(panel.draftCurve(),validError));
            panel.resetCurve.onClick();panel.clearHistory();panel.showSource.onClick();
            down=panel.pointPosition({1000,0});drag=panel.pointPosition({1000,5});
            panel.mouseDown(event(down,down));panel.mouseDrag(event(drag,down,true));panel.mouseUp(event(drag,down,true));panel.mouseDoubleClick(event(drag,drag,false,2));
            const bool sourceGuard=panel.sourceShown && panel.draftCurve()==flat && panel.undoStates.empty() && !panel.graphDragging;
            panel.showSource.onClick();
            panel.mouseDown(event(down,down,false,1,juce::ModifierKeys::rightButtonModifier));
            panel.mouseDrag(event(drag,down,true,1,juce::ModifierKeys::rightButtonModifier));panel.mouseUp(event(drag,down,true,1,juce::ModifierKeys::rightButtonModifier));
            panel.mouseDoubleClick(event(drag,drag,false,2,juce::ModifierKeys::rightButtonModifier));
            check("curve text view and nonleft gestures cannot insert a point",sourceGuard && panel.draftCurve()==flat
                && panel.undoStates.empty() && !panel.graphDragging && !panel.axesFrozen);
            panel.insertPoint(1000,5);
            const auto beforeRightReset = panel.draftCurve();
            const auto rightReset = panel.pointPosition(beforeRightReset.points[1]);
            panel.mouseDoubleClick(event(rightReset,rightReset,false,2,juce::ModifierKeys::rightButtonModifier));
            check("curve nonleft double-click cannot reset an existing point",panel.draftCurve()==beforeRightReset);
            panel.undoCurve.onClick();
            panel.insertPoint(1000,-3);panel.applyCurve.onClick();const auto pending=panel.draftCurve();
            panel.mouseDown(event(down,down));panel.mouseDrag(event(drag,down,true));panel.mouseUp(event(drag,down,true));panel.mouseDoubleClick(event(drag,drag,false,2));
            check("curve pending stopped APPLY blocks empty creation and double actions",panel.commitPending && submissions==1
                && panel.draftCurve()==pending && !panel.graphDragging && !panel.axesFrozen && effect->curve()==flat);
            panel.detailView.onClick();
            check("pending Apply locks the graph projection as well as its controls",
                !panel.isDetailView() && !panel.detailView.isEnabled() && panel.draftCurve()==pending);
            panel.finishCurveCommit("Synthetic regression refusal");
            const auto point = panel.selectedCurvePoint();
            const auto phaseMode = panel.draftPhase();
            const auto initialUndos = panel.undoStates.size(), initialRedos = panel.redoStates.size();
            const auto wet = effect->wetMixPercent(), trim = effect->outputTrimDb();
            const auto unchanged = [&] {
                return submissions==1 && effect->curve()==flat && panel.draftCurve()==pending && panel.selectedCurvePoint()==point
                    && panel.draftPhase()==phaseMode && panel.undoStates.size()==initialUndos && panel.redoStates.size()==initialRedos
                    && effect->wetMixPercent()==wet && effect->outputTrimDb()==trim && panel.canApplyDraft()
                    && panel.commitError=="Synthetic regression refusal";
            };
            panel.setVisible(true);
            juce::String hitFailure;
            const auto distinctTargets = [&] {
                hitFailure.clear();
                const auto bounds = panel.panelLayout();
                juce::RectangleList<int> occupied;
                for (auto* control : panel.getChildren())
                {
                    if (!control->isVisible() || control == &panel.viewport) continue;
                    const auto rect = control->getBounds();
                    auto* hit = panel.getComponentAt(rect.getCentre());
                    if (rect.isEmpty() || !panel.getLocalBounds().contains(rect) || rect.intersects(bounds.graph)
                        || rect.intersects(bounds.status) || occupied.intersectsRectangle(rect)
                        || (hit != control && !control->isParentOf(hit)))
                    {
                        hitFailure = control->getComponentID()+" "+rect.toString()+" hit "+(hit ? hit->getComponentID() : "none");
                        return false;
                    }
                    occupied.add(rect);
                }
                return true;
            };
            for(const auto size:{juce::Point<int>{740,360},juce::Point<int>{780,360},juce::Point<int>{960,360},juce::Point<int>{960,400},juce::Point<int>{980,426},juce::Point<int>{1020,508}})
            {
                const bool fitted=NativeEditorViewport::fitOwnedEditor(panel,size,12);
                const auto simplePlot=panel.plotBounds();
                const auto dimension=juce::String(size.x)+"x"+juce::String(size.y);
                check("everyday EQ gives the plot the full width while retaining direct point and apply controls at "+dimension,
                    fitted && unchanged() && !panel.isDetailView() && panel.detailView.isVisible() && panel.detailView.isEnabled()
                    && panel.frequency.isVisible() && panel.gain.isVisible() && panel.preamp.isVisible() && panel.headroom.isVisible()
                    && panel.addPoint.isVisible() && panel.deletePoint.isVisible() && panel.applyCurve.isVisible()
                    && !panel.mix.isVisible() && !panel.trim.isVisible() && !panel.phase.isVisible()
                    && simplePlot.getWidth()>=size.x-122 && distinctTargets());
                if(hitFailure.isNotEmpty())cases.getLast().getDynamicObject()->setProperty("target",hitFailure);
                panel.detailView.onClick();
                const auto layout=panel.panelLayout();
                check("detail EQ exposes all three technical controls without altering the failed draft at "+dimension,
                    unchanged() && panel.isDetailView() && panel.mix.isVisible() && panel.trim.isVisible() && panel.phase.isVisible()
                    && simplePlot.getWidth()-panel.plotBounds().getWidth()>=300 && distinctTargets());
                if(hitFailure.isNotEmpty())cases.getLast().getDynamicObject()->setProperty("target",hitFailure);
                bool fit=fitted && panel.getWidth()==size.x && panel.getHeight()==size.y
                    && NativeEditorViewport::minimumOwnedEditorSize(panel)==juce::Point<int>(740,360)
                    && panel.getLocalBounds().toFloat().contains(panel.plotBounds()) && layout.graph.toFloat().contains(panel.plotBounds())
                    && !layout.status.isEmpty() && panel.getLocalBounds().toFloat().contains(layout.status.toFloat())
                    && !layout.status.toFloat().intersects(panel.plotBounds());
                for(auto* control:std::initializer_list<juce::Component*>{&panel.mix,&panel.trim,&panel.frequency,&panel.gain,&panel.preamp,
                    &panel.addPoint,&panel.deletePoint,&panel.applyCurve,&panel.resetCurve,&panel.phase,&panel.undoCurve,&panel.redoCurve,&panel.headroom,&panel.curveTools})
                    if(control->isVisible())fit &= !control->getBounds().isEmpty() && panel.getLocalBounds().contains(control->getBounds())
                        && !control->getBounds().toFloat().intersects(panel.plotBounds()) && !control->getBounds().toFloat().intersects(layout.status.toFloat());
                int numeric=0;
                for(auto* slider:std::initializer_list<juce::Slider*>{&panel.mix,&panel.trim,&panel.frequency,&panel.gain,&panel.preamp})
                    for(auto* child:slider->getChildren())if(auto* label=dynamic_cast<juce::Label*>(child);label && label->isVisible())
                    { ++numeric;fit &= slider->getLocalBounds().contains(label->getBounds()) && panel.getLocalBounds().contains(panel.getLocalArea(label,label->getLocalBounds())); }
                check("curve owned compact layout exposes graph controls Apply and actual status at "+juce::String(size.x)+"x"+juce::String(size.y),fit && numeric==5
                    && panel.applyCurve.isVisible() && !panel.applyCurve.getBounds().intersects(panel.resetCurve.getBounds())
                    && !panel.headroom.getBounds().intersects(panel.trim.getBounds())
                    && !panel.headroom.getBounds().intersects(panel.phase.getBounds())
                    && panel.frequency.getBottom()<=panel.getHeight() && panel.gain.getBottom()<=panel.getHeight() && panel.preamp.getBottom()<=panel.getHeight());
                if(size.x==740)
                {
                    auto image=directory.getChildFile("graphic-eq-small-detail.png").createOutputStream();
                    check("curve compact precision face fits its native rack",image && juce::PNGImageFormat().writeImageToStream(
                        panel.createComponentSnapshot(panel.getLocalBounds(),true,1.5f),*image));
                }
                panel.showSource.onClick();
                const auto back=panel.showSource.getBounds();
                check("curve text offers one direct unobscured return control at "+dimension,
                    panel.sourceShown && panel.showSource.isVisible() && !panel.detailView.isVisible()
                    && panel.getComponentAt(back.getCentre())==&panel.showSource
                    && layout.graph.contains(panel.viewport.getBounds()) && distinctTargets());
                if(hitFailure.isNotEmpty())cases.getLast().getDynamicObject()->setProperty("target",hitFailure);
                panel.showSource.onClick();
                panel.detailView.onClick();
                check("closing source and detail restores full plot and the same selection at "+dimension,
                    !panel.sourceShown && !panel.isDetailView() && panel.plotBounds()==simplePlot && unchanged());
            }
            for(const bool maximum:{false,true})
            {
                GraphicEqCurve seed=flat;
                if(maximum)
                {
                    seed.points.clear();for(size_t n=0;n<GraphicEqDesign::maxPoints;++n)
                        seed.points.push_back({20*std::pow(1000.,double(n)/double(GraphicEqDesign::maxPoints-1)),0});
                    seed.points.back().frequencyHz=20000;
                }
                auto collisionEffect=std::make_unique<GraphicEqProcessor>();std::string failure;const bool loaded=collisionEffect->setCurve(seed,failure);
                auto collision=std::make_unique<GraphicEqEditor>(*collisionEffect);collision->stopTimer();collision->setCurveCommitAction([](auto,auto){});
                const auto plot=collision->plotBounds();const juce::Point<float> press{plot.getX(),plot.getY()+plot.getHeight()*.15f};
                const auto send=[&](juce::Point<float> point,bool dragged)
                {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
                    1,0,0,0,0,collision.get(),collision.get(),time,press,time,1,dragged);};
                collision->mouseDown(send(press,false));collision->mouseDrag(send(press.translated(0,8),true));
                const bool ended=!collision->graphDragging && !collision->axesFrozen;
                collision->mouseDrag(send(press.translated(50,25),true));collision->mouseUp(send(press.translated(50,25),true));
                check(maximum?"curve maximum-point empty drag ends without adopting a remote point":"curve exact-Hz empty insertion collision ends without dragging the old endpoint",
                    loaded && ended && collision->draftCurve()==seed && collision->undoStates.empty() && collisionEffect->curve()==seed);
            }
            auto liveEffect=std::make_unique<GraphicEqProcessor>();std::string liveError;const bool liveLoaded=liveEffect->setCurve(flat,liveError);
            liveEffect->prepareToPlay(48000,256);auto live=std::make_unique<GraphicEqEditor>(*liveEffect);live->stopTimer();live->setLiveCurveEditing(true);
            const auto generation=liveEffect->requestedCurveGeneration();const auto latency=liveEffect->getLatencySamples();
            const auto liveDown=live->pointPosition({1000,0}),liveDrag=live->pointPosition({1000,3});
            const auto liveEvent=[&](juce::Point<float> point,bool dragged)
            {return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
                1,0,0,0,0,live.get(),live.get(),time,liveDown,time,1,dragged);};
            live->mouseDown(liveEvent(liveDown,false));const auto beforeInsert=liveEffect->requestedCurveGeneration();live->mouseDrag(liveEvent(liveDrag,true));
            const auto firstGeneration=liveEffect->requestedCurveGeneration();live->mouseUp(liveEvent(liveDrag,true));
            check("curve live first empty insertion submits exactly one requested target and one history step",liveLoaded && live->liveEditing
                && beforeInsert==generation && firstGeneration==generation+1 && liveEffect->requestedCurveGeneration()==firstGeneration
                && live->draftCurve().points.size()==3 && live->draftCurve().points.front()==flat.points.front()
                && live->draftCurve().points.back()==flat.points.back() && live->undoStates.size()==1 && liveEffect->curve()==flat
                && liveEffect->getLatencySamples()==latency && !live->phase.isEnabled() && !live->applyCurve.isVisible());
            auto firstUse = std::make_unique<GraphicEqProcessor>();
            const bool flatWithMiddle = firstUse->setCurve(three,error);
            GraphicEqEditor firstPanel(*firstUse);firstPanel.stopTimer();firstPanel.setCurveCommitAction([](auto,auto){});
            check("fresh flat curve starts with its 1 kHz control selected",flatWithMiddle && firstPanel.selectedCurvePoint() == 1
                && firstPanel.frequency.getValue() == 1000.0 && firstPanel.gain.getValue() == 0.0);
            bool liveFit=live->getHeight()==508;
            for(const auto size:{juce::Point<int>{740,360},juce::Point<int>{780,360},juce::Point<int>{960,360},juce::Point<int>{980,426},juce::Point<int>{1020,508}})
            {
                live->setDetailView(false);
                liveFit &= NativeEditorViewport::fitOwnedEditor(*live,size,12);
                liveFit &= !live->applyCurve.isVisible() && live->detailView.isVisible() && !live->phase.isVisible()
                    && !live->mix.isVisible() && !live->trim.isVisible() && live->frequency.isVisible()
                    && live->gain.isVisible() && live->preamp.isVisible() && live->plotBounds().getWidth()>=size.x-122;
                live->detailView.onClick();
                const auto layout=live->panelLayout();
                for(auto* control:std::initializer_list<juce::Component*>{&live->mix,&live->trim,&live->frequency,&live->gain,&live->preamp,&live->phase,&live->undoCurve,&live->redoCurve})
                    liveFit &= control->isVisible() && live->getLocalBounds().contains(control->getBounds())
                        && !control->getBounds().toFloat().intersects(layout.status.toFloat());
                liveFit &= live->getLocalBounds().toFloat().contains(live->plotBounds()) && live->getLocalBounds().toFloat().contains(layout.status.toFloat())
                    && !live->phase.isEnabled() && !live->applyCurve.isVisible();
            }
            check("curve live owned compact layouts retain numeric controls status and fixed-phase restrictions",liveFit);
        });
    }

    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed);
    result->setProperty("audioStreamsStarted", false); result->setProperty("focusInteraction", focusInteractionEvidence);
    result->setProperty("transientHeadroom", juce::var(transientHeadroomEvidence));
    result->setProperty("eqRendering", juce::var(eqRenderingEvidence));
    result->setProperty("curveGesture", curveGestureEvidence);
    result->setProperty("curveDragPaint", juce::var(curveDragPaintEvidence));
    result->setProperty("cases", juce::var(cases)); return juce::var(result);
}
}
