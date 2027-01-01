#pragma once
#include "ui/BuiltinEditor.h"
#include "audio/SpectralProcessor.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace aura
{
inline juce::var spectralPaintChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    const auto find = [](auto&& self, juce::Component& component, const juce::String& id) -> juce::Component*
    {
        if (component.getComponentID() == id) return &component;
        for (auto* child : component.getChildren()) if (auto* found = self(self, *child, id)) return found;
        return nullptr;
    };
    struct CacheProbe final : juce::CachedComponentImage
    {
        int all = 0, partial = 0;
        void paint(juce::Graphics&) override {}
        bool invalidateAll() override { ++all; return false; }
        bool invalidate(const juce::Rectangle<int>&) override { ++partial; return false; }
        void releaseResources() override {}
        void clear() { all = partial = 0; }
        int count() const { return all + partial; }
    };
    SpectralProcessor effect;
    auto owner = std::make_unique<BuiltinEditor>(effect); auto& panel = *owner;
    panel.stopTimer(); panel.setVisible(true); panel.spectralTimeForChecks = 1000.; panel.timerCallback();
    const auto render = [&]
    {
        juce::Image image(juce::Image::ARGB, panel.getWidth(), panel.getHeight(), true);
        { juce::Graphics graphics(image); panel.paintEntireComponent(graphics, true); }
        return image;
    };
    const auto samePixels = [](const juce::Image& a, const juce::Image& b)
    {
        if (a.getBounds() != b.getBounds()) return false;
        const juce::Image::BitmapData left(a, juce::Image::BitmapData::readOnly), right(b, juce::Image::BitmapData::readOnly);
        if (left.pixelStride != right.pixelStride) return false;
        for (int y = 0; y < a.getHeight(); ++y)
            if (std::memcmp(left.getLinePointer(y), right.getLinePointer(y), size_t(a.getWidth() * left.pixelStride))) return false;
        return true;
    };
    const auto initial = render(); const auto initialFascia = panel.fascia.cachedImage();
    auto* protection = find(find, panel, "spectralProtectionPlot");
    auto* focus = find(find, panel, "spectralFocusPlot");
    check("actual Spectral editor exposes its original protection and focus components", protection && focus && panel.fascia.cachedImage().isValid());
    if (!protection || !focus)
    {
        auto* result = new juce::DynamicObject; result->setProperty("checks", checks); result->setProperty("count", checks.size());
        result->setProperty("failed", failed); return juce::var(result);
    }
    juce::MemoryBlock beforeIdle, afterIdle; effect.getStateInformation(beforeIdle);
    auto* parentProbe = new CacheProbe; auto* protectionProbe = new CacheProbe;
    panel.setCachedComponentImage(parentProbe); protection->setCachedComponentImage(protectionProbe);
    parentProbe->clear(); protectionProbe->clear(); panel.repaint(); protection->repaint();
    check("parent and Protection invalidation observers both detect an explicit repaint", parentProbe->count() == 1 && protectionProbe->count() == 1);
    parentProbe->clear(); protectionProbe->clear();
    const auto idleStarted = juce::Time::getHighResolutionTicks();
    for (int i = 0; i < 100; ++i) panel.timerCallback();
    const double idleWallMs = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - idleStarted) * 1000.;
    const int parentIdle = parentProbe->count(), protectionIdle = protectionProbe->count();
    check("100 unchanged stopped Spectral timer ticks do not invalidate the parent", parentIdle == 0);
    check("100 unchanged stopped Spectral timer ticks do not invalidate Protection", protectionIdle == 0);
    // Counting caches replace rendering. Remove them before every image check.
    protection->setCachedComponentImage(nullptr); panel.setCachedComponentImage(nullptr);
    effect.getStateInformation(afterIdle);
    check("idle polling preserves processor bytes and the existing fascia Image identity", beforeIdle == afterIdle && initialFascia == panel.fascia.cachedImage()
        && samePixels(initial, render()) && !effect.isPrepared());

    auto observation = panel.spectralObservation(); observation.sampleRate = 48000; observation.frames = 1;
    observation.maximum = 2; observation.cutDb[7] = 1;
    panel.spectralUpdatedAt = 1000;
    const auto fresh = panel.spectralPaintState(observation, 1499.);
    const auto stale = panel.spectralPaintState(observation, 1500.);
    check("the 499 to 500 ms boundary dirties reduction once and retains observed availability", fresh.current && !stale.current
        && stale.available && stale.observed && panel.spectralPaintDamage(fresh, stale) == BuiltinEditor::spectralReduction
        && panel.spectralPaintDamage(stale, panel.spectralPaintState(observation, 1800.)) == BuiltinEditor::spectralNone);
    auto changedCut = observation; changedCut.cutDb[7] += .5f;
    check("cut values changing under the same frame number still dirty reduction", panel.spectralPaintDamage(fresh,
        panel.spectralPaintState(changedCut, 1499.)) == BuiltinEditor::spectralReduction);
    auto nextFrame = observation; ++nextFrame.frames;
    check("a new frame with identical visible observations needs no paint", panel.spectralPaintDamage(fresh,
        panel.spectralPaintState(nextFrame, 1499.)) == BuiltinEditor::spectralNone);
    panel.spectralUpdatedAt = 1800;
    const auto resumed = panel.spectralPaintState(nextFrame, 1801.);
    check("resuming observations after stale dirties reduction once", resumed.current
        && panel.spectralPaintDamage(stale, resumed) == BuiltinEditor::spectralReduction);
    auto unavailable = nextFrame; unavailable.sampleRate = 0;
    const auto retained = panel.spectralPaintState(unavailable, 1801.);
    check("retained frame observations remain distinct from an unavailable sample rate", retained.observed && !retained.available && !retained.current
        && (panel.spectralPaintDamage(resumed, retained) & BuiltinEditor::spectralBand));
    panel.spectralUpdatedAt = 1000;
    auto newMaximum = observation; newMaximum.maximum += 1;
    check("maximum reduction alone remains visible damage", panel.spectralPaintDamage(fresh,
        panel.spectralPaintState(newMaximum, 1499.)) & BuiltinEditor::spectralReduction);
    auto disclosed = fresh; disclosed.advanced = !disclosed.advanced;
    auto changedParameter = fresh; changedParameter.parameters[16] += .1f;
    auto changedGeometry = fresh; changedGeometry.bounds.setWidth(changedGeometry.bounds.getWidth() + 1);
    check("all original parameters disclosure and geometry retain full damage", panel.spectralPaintDamage(fresh, disclosed) == BuiltinEditor::spectralFull
        && panel.spectralPaintDamage(fresh, changedParameter) == BuiltinEditor::spectralFull
        && panel.spectralPaintDamage(fresh, changedGeometry) == BuiltinEditor::spectralFull);

    // One bounded device-free processor supplies real published display data.
    const auto process = [&](int count)
    {
        juce::AudioBuffer<float> block(2, 512); juce::MidiBuffer midi;
        for (int n = 0; n < count; ++n)
        {
            for (int i = 0; i < block.getNumSamples(); ++i)
                block.setSample(0, i, .2f * std::sin(float(i + n * 512) * .131f));
            block.copyFrom(1, 0, block, 0, 0, block.getNumSamples()); effect.processBlock(block, midi);
        }
    };
    effect.prepareToPlay(48000, 512); process(16); panel.spectralTimeForChecks = 2000.; panel.refreshSpectralDisplay();
    const auto published = panel.spectralObservation();
    check("finite offline blocks supply actual prepared Spectral observations", effect.isPrepared() && published.frames > 0 && published.sampleRate == 48000);
    const auto composedFrom = render(); const auto visibleBefore = panel.spectralPaintState(published, 2000.);
    panel.spectralTimeForChecks = 2500.; const auto visibleAfter = panel.spectralPaintState(published, 2500.);
    const auto damage = panel.spectralPaintDamage(visibleBefore, visibleAfter); const auto regions = panel.spectralDamageRegions(damage);
    auto composed = composedFrom.createCopy();
    for (const auto& area : regions)
    { juce::Graphics graphics(composed); graphics.reduceClipRegion(area); panel.paintEntireComponent(graphics, true); }
    const auto forced = render();
    check("stale-only local damage composes the same pixels as a forced complete paint", damage == BuiltinEditor::spectralReduction
        && samePixels(composed, forced) && panel.fascia.cachedImage() == initialFascia);
    std::array<double, 5> paintMs{};
    for (auto& ms : paintMs)
    { const auto at = juce::Time::getHighResolutionTicks(); const auto image = render();
      ms = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - at) * 1000.; juce::ignoreUnused(image); }
    std::sort(paintMs.begin(), paintMs.end());

    const auto parameter = [&](const char* id) -> juce::RangedAudioParameter*
    {
        for (auto* item : effect.getParameters()) if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(item);
            ranged && ranged->getParameterID() == id) return ranged;
        return nullptr;
    };
    struct GestureProbe final : juce::AudioProcessorParameter::Listener
    {
        int starts = 0, ends = 0;
        void parameterValueChanged(int, float) override {}
        void parameterGestureChanged(int, bool starting) override { starting ? ++starts : ++ends; }
    } focusGesture, protectionGesture;
    const auto event = [](juce::Component* target, juce::Point<float> point, int clicks = 1)
    { const auto now = juce::Time::getCurrentTime(); return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
        juce::ModifierKeys::leftButtonModifier, 1, 0, 0, 0, 0, target, target, now, point, now, clicks, false); };
    panel.spectralDetails.onClick();
    check("same-size explicit disclosure invalidates fascia without changing the chassis size", panel.spectralAdvanced && !panel.fascia.cachedImage().isValid()
        && panel.getWidth() == 1080 && panel.getHeight() == 426);
    auto* frequency = parameter("focusHz"); auto* enabled = parameter("protectEnabled"); auto* low = parameter("protectLowHz");
    frequency->addListener(&focusGesture); low->addListener(&protectionGesture);
    const auto layout = panel.spectralLayout(); const auto focusArea = layout.focusPlot - focus->getPosition().toFloat();
    const auto focusPoint = juce::Point<float>(focusArea.getX() + focusArea.getWidth()
        * float(std::log(double(frequency->convertFrom0to1(frequency->getValue())) / 20.) / std::log(20000. / 20.)), focusArea.getCentreY());
    focus->mouseDown(event(focus, focusPoint)); effect.prepareToPlay(96000, 512); panel.timerCallback();
    const bool focusEnded = focusGesture.starts == 1 && focusGesture.ends == 1
        && !panel.spectralPaintState(panel.spectralObservation(), 2500.).focusDragging;
    focus->mouseUp(event(focus, focusPoint));
    check("a sample-rate change ends the original focus gesture exactly once", focusEnded && focusGesture.ends == 1);
    effect.prepareToPlay(48000, 512); enabled->setValueNotifyingHost(1);
    const auto protectionPoint = juce::Point<float>(protection->getWidth()
        * float(std::log(double(low->convertFrom0to1(low->getValue())) / 20.) / std::log(20000. / 20.)), float(protection->getHeight() - 7));
    protection->mouseDown(event(protection, protectionPoint)); effect.prepareToPlay(96000, 512); panel.timerCallback();
    const bool protectionEnded = protectionGesture.starts == 1 && protectionGesture.ends == 1
        && !panel.spectralPaintState(panel.spectralObservation(), 2500.).protectionDragging;
    protection->mouseUp(event(protection, protectionPoint));
    check("a sample-rate change ends Protection even when the displayed Nyquist cap is unchanged", protectionEnded && protectionGesture.ends == 1);
    auto* high = parameter("protectHighHz");
    low->setValueNotifyingHost(low->convertTo0to1(700.f));
    high->setValueNotifyingHost(high->convertTo0to1(1300.f));
    const auto movedLow = juce::Point<float>(protection->getWidth() * float(std::log(700. / 20.) / std::log(20000. / 20.)),
        float(protection->getHeight() - 7));
    protection->mouseDown(event(protection, movedLow, 2));
    check("double-click restores both protection limits and leaves the effect enabled",
        low->getValue() == low->getDefaultValue() && high->getValue() == high->getDefaultValue()
        && enabled->getValue() == 1.f && protectionGesture.starts == 2 && protectionGesture.ends == 2);
    frequency->removeListener(&focusGesture); low->removeListener(&protectionGesture); effect.releaseResources();
    directory.createDirectory();
    const auto imageFile = directory.getChildFile("spectral-paint-stale.png"); auto stream = imageFile.createOutputStream();
    bool imageSaved = false;
    if (stream) { stream->setPosition(0); stream->truncate(); juce::PNGImageFormat png; imageSaved = png.writeImageToStream(forced, *stream); }
    check("the software comparison image is saved after counting caches are removed", imageSaved);
    auto* result = new juce::DynamicObject; result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("idleParentInvalidations", parentIdle); result->setProperty("idleProtectionInvalidations", protectionIdle);
    result->setProperty("idle100TickWallMs", idleWallMs); result->setProperty("forcedFullPaintMedianMs", paintMs[2]);
    result->setProperty("scope", "Original stopped Spectral timer and component invalidations, deterministic 500ms GUI clock, actual finite offline display publication, software pixel equivalence and component gesture callbacks. No audio device, PCM file, OS input, native FPS or input-latency qualification. Counting caches removed before raster checks.");
    return juce::var(result);
}
}
