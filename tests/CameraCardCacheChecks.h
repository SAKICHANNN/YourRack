#pragma once
#include "ui/CameraAwareCardCache.h"
#include "ui/HifiLookAndFeel.h"
#include "ui/SignalCabinet.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <cstring>
#include <chrono>

namespace aura
{
inline juce::var cameraCardCacheChecks(const juce::File& directory)
{
    juce::Array<juce::var> checks, observations, settledDiagnostics; juce::var production; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    struct Tile final : juce::Component
    {
        juce::AudioParameterFloat parameter{"value", "Value", 0.f, 1.f, .25f};
        juce::Slider slider;
        std::unique_ptr<juce::SliderParameterAttachment> attachment;
        int paints = 0;
        Tile()
        {
            setSize(228, 234); setVisible(true); setAlpha(.73f);
            slider.setSliderStyle(juce::Slider::LinearHorizontal); slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 90, 24);
            addAndMakeVisible(slider); slider.setBounds(12, 140, 204, 48);
            attachment = std::make_unique<juce::SliderParameterAttachment>(parameter, slider);
        }
        void paint(juce::Graphics& g) override
        {
            ++paints; hifi::machineShell(g, getLocalBounds(), hifi::MachineFinish::pewter, 234);
            hifi::screenLabel(g, "CACHE / LIVE CHILD", {20, 28, 188, 22}, 12);
            g.setColour(hifi::copper); g.fillRect(20.f, 76.f, 180.f * parameter.get(), 12.f);
        }
    };
    const auto same = [](const juce::Image& a, const juce::Image& b)
    {
        if (a.getBounds() != b.getBounds()) return false;
        const juce::Image::BitmapData left(a, juce::Image::BitmapData::readOnly), right(b, juce::Image::BitmapData::readOnly);
        if (left.pixelStride != right.pixelStride) return false;
        for (int y = 0; y < a.getHeight(); ++y)
            if (std::memcmp(left.getLinePointer(y), right.getLinePointer(y), size_t(a.getWidth() * left.pixelStride))) return false;
        return true;
    };
    const auto differences = [](const juce::Image& a, const juce::Image& b, juce::Image* mask = nullptr)
    {
        auto* result = new juce::DynamicObject; juce::Array<juce::var> first; int count = 0, maximum = 0;
        juce::Rectangle<int> extent;
        const juce::Image::BitmapData left(a, juce::Image::BitmapData::readOnly), right(b, juce::Image::BitmapData::readOnly);
        for (int y = 0; y < a.getHeight(); ++y) for (int x = 0; x < a.getWidth(); ++x)
        {
            const auto* p = left.getPixelPointer(x, y); const auto* q = right.getPixelPointer(x, y);
            if (!std::memcmp(p, q, size_t(left.pixelStride))) continue;
            ++count; extent = extent.isEmpty() ? juce::Rectangle<int>(x, y, 1, 1) : extent.getUnion({x, y, 1, 1});
            for (int c = 0; c < left.pixelStride; ++c) maximum = juce::jmax(maximum, std::abs(int(p[c]) - int(q[c])));
            if (mask) mask->setPixelAt(x, y, juce::Colours::red);
            if (first.size() < 16)
            {
                auto* row = new juce::DynamicObject; row->setProperty("x", x); row->setProperty("y", y);
                row->setProperty("leftColour", left.getPixelColour(x, y).toString()); row->setProperty("rightColour", right.getPixelColour(x, y).toString());
                juce::String lhs, rhs;
                for (int c = 0; c < left.pixelStride; ++c)
                { lhs += juce::String::toHexString(int(p[c])).paddedLeft('0', 2); rhs += juce::String::toHexString(int(q[c])).paddedLeft('0', 2); }
                row->setProperty("leftRawPixelBytes", lhs); row->setProperty("rightRawPixelBytes", rhs); first.add(juce::var(row));
            }
        }
        result->setProperty("differentPixels", count); result->setProperty("bounds", extent.toString());
        result->setProperty("maxRawByteDelta", maximum); result->setProperty("firstDifferences", first); return juce::var(result);
    };
    {
        Tile visible, adjacent, ordinary;
        const auto rackCamera = [] { return CameraAwareCardCache::Camera{}; };
        auto* source = new CameraAwareCardCache(visible, rackCamera);
        auto* prepared = new CameraAwareCardCache(adjacent, rackCamera);
        auto* normal = new CameraAwareCardCache(ordinary, rackCamera);
        visible.setCachedComponentImage(source); adjacent.setCachedComponentImage(prepared); ordinary.setCachedComponentImage(normal);
        const auto render = [&](CameraAwareCardCache& cache, float scale)
        {
            juce::Image result(juce::Image::ARGB, int(228 * scale), int(234 * scale), true, juce::SoftwareImageType{});
            juce::Graphics graphics(result);
            graphics.addTransform(juce::AffineTransform::scale(scale));
            cache.paint(graphics);
            return result;
        };
        render(*source, 1.f);
        const bool primed = prepared->primeRackRasterLike(*source) && prepared->isRackPrepared()
            && !prepared->primeRackRasterLike(*source) && adjacent.paints == 1;
        const auto preparedPixels = render(*prepared, 1.f), normalPixels = render(*normal, 1.f);
        check("adjacent rack raster is reused once at identical density and pixels", primed
            && !prepared->isRackPrepared() && adjacent.paints == 1 && same(preparedPixels, normalPixels));
        prepared->releaseResources();
        const bool primedAgain = prepared->primeRackRasterLike(*source);
        const auto updatedPixels = render(*prepared, 1.5f), updatedNormal = render(*normal, 1.5f);
        check("adjacent rack raster is repainted at a changed physical density", primedAgain
            && adjacent.paints == 3 && !prepared->isRackPrepared() && same(updatedPixels, updatedNormal));
    }
    for (float dpi : {1.f, 1.5f, 2.f})
    {
        const auto name = juce::String(dpi, 1) + "x: ";
        CameraAwareCardCache::Camera state{false, .75f}; Tile adaptive, standard;
        auto* cache = new CameraAwareCardCache(adaptive, [&] { return state; }); adaptive.setCachedComponentImage(cache);
        standard.setBufferedToImage(true); auto* reference = standard.getCachedComponentImage();
        const auto render = [&](juce::CachedComponentImage& selected, float device, float* observedPhysical = nullptr)
        {
            const float physical = state.scale * device;
            juce::Image output(juce::Image::ARGB, juce::jmax(1, juce::roundToInt(228 * physical)),
                juce::jmax(1, juce::roundToInt(234 * physical)), true);
            { juce::Graphics g(output); g.addTransform(juce::AffineTransform::scale(physical));
              if (observedPhysical) *observedPhysical = g.getInternalContext().getPhysicalPixelScaleFactor(); selected.paint(g); }
            return output;
        };
        const auto warm = render(*cache, dpi); const auto referenceWarm = render(*reference, dpi);
        check(name + "warm transparent card RGBA matches JUCE standard cache", same(warm, referenceWarm));
        const auto warmRaster = cache->image; const int firstAdaptive = adaptive.paints, firstStandard = standard.paints;
        juce::Image last;
        state.animating = true;
        for (int i = 1; i <= 10; ++i)
        {
            state.scale = .75f + .05f * i;
            if (i == 5) { state.animating = false; state.animating = true; } // Retarget has no intervening paint.
            last = render(*cache, dpi); render(*reference, dpi);
        }
        const int adaptiveZoom = adaptive.paints - firstAdaptive, standardZoom = standard.paints - firstStandard;
        check(name + "JUCE density-following positive control redraws every sampled warm zoom frame", standardZoom == 10);
        check(name + "warm camera zoom and continuous retarget reuse the existing raster density", adaptiveZoom == 0 && cache->image == warmRaster);
        adaptive.parameter.setValueNotifyingHost(.8f); standard.parameter.setValueNotifyingHost(.8f);
        const int beforeChild = adaptive.paints; const auto live = render(*cache, dpi);
        check(name + "real attached child parameter changes update during zoom without reallocating raster",
            adaptive.paints == beforeChild + 1 && cache->image == warmRaster && !same(last, live)
            && std::abs(adaptive.slider.getValue() - .8) < 1.e-5);
        const int beforePartial = adaptive.paints;
        const bool partial = cache->invalidate({0, 0, 40, 40}); render(*cache, dpi);
        const bool all = cache->invalidateAll(); render(*cache, dpi);
        check(name + "partial and complete invalidation both repaint live content and propagate to peer",
            partial && all && adaptive.paints == beforePartial + 2 && cache->image == warmRaster);
        state.animating = false; float finalDensity = 0; const auto settled = render(*cache, dpi, &finalDensity);
        reference->invalidateAll(); const auto exact = render(*reference, dpi);
        Tile freshStandard; freshStandard.parameter.setValueNotifyingHost(.8f); freshStandard.setBufferedToImage(true);
        const auto freshExact = render(*freshStandard.getCachedComponentImage(), dpi);
        // The reused standard image is retained as a diagnostic, not the final
        // oracle: B proved its fractional bottom edge carries previous alpha.
        const bool pixelsExact = same(settled, freshExact), reusedPixelsExact = same(settled, exact);
        const bool identityChanged = cache->image != warmRaster, densityExact = cache->rasterScale == finalDensity;
        auto* detail = new juce::DynamicObject;
        detail->setProperty("dpi", dpi); detail->setProperty("sameReusedStandardPixels", reusedPixelsExact);
        detail->setProperty("imageIdentityChanged", identityChanged); detail->setProperty("rasterScaleExact", densityExact);
        detail->setProperty("rasterScale", cache->rasterScale); detail->setProperty("incomingPhysicalScale", finalDensity);
        detail->setProperty("cameraScale", state.scale); detail->setProperty("deviceScale", cache->deviceScale);
        detail->setProperty("localBounds", adaptive.getLocalBounds().toString()); detail->setProperty("cachePixelBounds", cache->image.getBounds().toString());
        detail->setProperty("outputBounds", settled.getBounds().toString()); detail->setProperty("sameFreshStandardPixels", same(settled, freshExact));
        juce::Image mask(juce::Image::ARGB, settled.getWidth(), settled.getHeight(), true);
        detail->setProperty("adaptiveVsReused", differences(settled, exact, &mask));
        detail->setProperty("adaptiveVsFresh", differences(settled, freshExact)); detail->setProperty("reusedVsFresh", differences(exact, freshExact));
        if (!pixelsExact || !reusedPixelsExact || !identityChanged || !densityExact)
        {
            directory.createDirectory();
            const auto save = [&](const char* stem, const juce::Image& image)
            { auto stream = directory.getChildFile(juce::String(stem) + "-" + juce::String(dpi, 1) + "x.png").createOutputStream();
              if (!stream) return false; stream->setPosition(0); stream->truncate(); juce::PNGImageFormat png; return png.writeImageToStream(image, *stream); };
            detail->setProperty("failureImagesSaved", save("settled-adaptive", settled) && save("standard-reused", exact)
                && save("standard-fresh", freshExact) && save("settled-diff", mask));
        }
        settledDiagnostics.add(juce::var(detail));
        check(name + "settled final physical density restores exact standard RGBA including alpha",
            pixelsExact && identityChanged && densityExact);
        cache->invalidateAll(); const auto fullInvalidated = render(*cache, dpi);
        check(name + "transparent full invalidation at final fractional density still matches fresh standard RGBA",
            same(fullInvalidated, freshExact));
        const auto settledRaster = cache->image; const int beforeStable = adaptive.paints;
        render(*cache, dpi); render(*cache, dpi);
        check(name + "stationary pan-equivalent paints retain the settled card image", adaptive.paints == beforeStable && cache->image == settledRaster);
        state.animating = true; state.scale = .95f; render(*cache, dpi);
        const int beforeCancel = adaptive.paints; state.animating = false;
        const auto cancelled = render(*cache, dpi); reference->releaseResources(); const auto cancelledReference = render(*reference, dpi);
        check(name + "cancelled zoom restores the current exact density once", adaptive.paints == beforeCancel + 1 && same(cancelled, cancelledReference));
        const auto beforeFineScale = cache->image; const int beforeFinePaint = adaptive.paints;
        state.scale += .0001f; float fineDensity = 0; const auto fine = render(*cache, dpi, &fineDensity);
        reference->releaseResources(); const auto fineReference = render(*reference, dpi);
        check(name + "a changed final density redraws exactly even with unchanged integer pixel bounds",
            adaptive.paints == beforeFinePaint + 1 && cache->image == beforeFineScale
            && cache->rasterScale == fineDensity && same(fine, fineReference));
        state.animating = true; const auto beforeDpiRaster = cache->image; const int beforeDpi = adaptive.paints;
        float changedDensity = 0; render(*cache, dpi * 1.25f, &changedDensity);
        check(name + "DPI changes bypass the interaction pin and rebuild at real physical density",
            adaptive.paints == beforeDpi + 1 && cache->image != beforeDpiRaster && cache->rasterScale == changedDensity);
        const auto released = cache->image; const int beforeRelease = adaptive.paints;
        cache->releaseResources(); render(*cache, dpi * 1.25f);
        check(name + "released resources are recreated even while camera animation remains active",
            adaptive.paints == beforeRelease + 1 && cache->image.isValid() && cache->image != released);
        auto* row = new juce::DynamicObject; row->setProperty("fixture", "attached-child material component");
        row->setProperty("dpi", dpi); row->setProperty("warmZoomSamples", 10);
        row->setProperty("standardCardPaints", standardZoom); row->setProperty("cameraAwareCardPaints", adaptiveZoom);
        observations.add(juce::var(row));
    }
    SignalCabinet cabinet; cabinet.setSize(1080, 640); cabinet.setVisible(true);
    SignalCabinet::Endpoint input, machine, output;
    input.id = "INPUT"; input.name = "Input"; input.kind = PatchGraph::Kind::source; input.position = {36, 48};
    machine.id = "CACHE"; machine.name = "Actual cached Card"; machine.position = {290, 48}; machine.lane = -1; machine.slot = 0;
    output.id = "OUTPUT"; output.name = "Output"; output.kind = PatchGraph::Kind::sink; output.position = {550, 48};
    input.positioned = machine.positioned = output.positioned = true;
    input.confirmed = machine.confirmed = output.confirmed = true; machine.editable = true;
    cabinet.configure({input, machine, output}, {{"INPUT", "CACHE", 0, 0, 0}, {"INPUT", "CACHE", 1, 1, 0},
        {"CACHE", "OUTPUT", 0, 0, 0}, {"CACHE", "OUTPUT", 1, 1, 0}}, true, false);
    cabinet.setNodeOverview(false); cabinet.stopNodeCamera(); cabinet.setNodeCameraPosition({});
    auto* card = cabinet.card("CACHE");
    auto* actual = card ? dynamic_cast<CameraAwareCardCache*>(card->getCachedComponentImage()) : nullptr;
    check("production SignalCabinet Card installs the camera-aware public cache", actual != nullptr);
    {
        SignalCabinet bank; bank.setSize(1080, 640); bank.setVisible(true);
        auto next = machine; next.id = "CACHE2"; next.name = juce::String::fromUTF8("温暖 · 声场"); next.slot = 1; next.position = {540, 48};
        bank.configure({input, machine, next, output}, {{"INPUT", "CACHE", 0, 0, 0}, {"INPUT", "CACHE", 1, 1, 0},
            {"CACHE", "CACHE2", 0, 0, 0}, {"CACHE", "CACHE2", 1, 1, 0},
            {"CACHE2", "OUTPUT", 0, 0, 0}, {"CACHE2", "OUTPUT", 1, 1, 0}}, true, false);
        bank.setNodeOverview(false); bank.stopNodeCamera(); bank.setNodeCameraPosition({});
        auto* first = bank.card("CACHE");
        auto* second = bank.card("CACHE2");
        auto* left = first ? dynamic_cast<CameraAwareCardCache*>(first->getCachedComponentImage()) : nullptr;
        auto* right = second ? dynamic_cast<CameraAwareCardCache*>(second->getCachedComponentImage()) : nullptr;
        check("two independent processor faces use actual card rasters", left && right);
        if (left && right)
        {
            const auto render = [](CameraAwareCardCache& cache, float density)
            {
                const auto pixels = cache.owner.getLocalBounds() * density;
                juce::Image target(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, juce::NativeImageType{});
                { juce::Graphics g(target); g.addTransform(juce::AffineTransform::scale(density)); cache.paint(g); }
                return cache.image;
            };
            const auto reference = [&](CameraAwareCardCache& real, float density)
            {
                CameraAwareCardCache raw(real.owner, [] { return CameraAwareCardCache::Camera{}; });
                return render(raw, density);
            };
            int reused = 0, i = 0;
            for (float scale : {1.f, 1.25f, 1.5f, 1.75f, 2.f, 1.35f, 1.03125f, 1.0314f, .8125f})
            {
                const auto index = size_t(i++ % 3);
                first->state.finish = second->state.finish = static_cast<hifi::MachineFinish>(index);
                left->releaseResources(); right->releaseResources();
                const auto a = render(*left, scale);
                const auto plate = bank.nodeBases[index].image;
                const auto b = render(*right, scale);
                const auto name = "processor pair at " + juce::String(scale, 5) + " ";
                const bool shared = plate.isValid() && plate == bank.nodeBases[index].image;
                reused += int(shared);
                check(name + "independent surfaces and different live legends", a != b && a != plate && b != plate && !same(a,b));
                const auto refA = reference(*left, scale), refB = reference(*right, scale);
                check(name + "both exact full RGBA including the fractional last row", same(a,refA) && same(b,refB));
                if (!same(b, refB)) settledDiagnostics.add(differences(b, refB));
                second->updateSignalMeter(.0625f * i, true, uint64_t(i));
                right->invalidate(second->signalMeterDamage());
                const auto changed = render(*right, scale);
                check(name + "meter damage cannot contaminate a neighbour or its next complete repaint",
                    same(a,refA) && same(changed,reference(*right, scale)));
                right->invalidateAll();
                check(name + "full redraw after damage is exact", same(render(*right, scale), reference(*right, scale)));
            }
            // Same dimensions and finish, different roles and changing mixer
            // input counts. The brushed face can be shared, the legends cannot.
            const auto originalSkin = hifi::currentSkin();
            const auto setSkin = [&](hifi::Skin skin)
            {
                if (!hifi::setSkin(skin)) return false;
                first->state.kind = second->state.kind = PatchGraph::Kind::mixer;
                first->state.finish = second->state.finish = hifi::MachineFinish::champagne;
                first->state.inputPorts = second->state.inputPorts = 8;
                first->nodeUnusedInputs = 2; second->nodeUnusedInputs = 5;
                first->state.name = "Aux A"; second->state.name = "Aux B";
                left->releaseResources(); right->releaseResources();
                const auto lhs = render(*left, 1.25f), rhs = render(*right, 1.25f);
                const auto matching = same(lhs, reference(*left, 1.25f)) && same(rhs, reference(*right, 1.25f));
                second->state.name = "Drums"; second->nodeUnusedInputs = 0;
                right->releaseResources();
                const auto updated = render(*right, 1.25f);
                return matching && !same(updated, rhs) && same(updated, reference(*right, 1.25f))
                    && same(lhs, reference(*left, 1.25f));
            };
            for (auto skin : {hifi::Skin::analog, hifi::Skin::titanium, hifi::Skin::modern})
                check(juce::String(hifi::skinToken(skin)) + " keeps sum labels, live names and input counts local", setSkin(skin));
            check("restore the original skin after surface comparisons", hifi::setSkin(originalSkin));
            auto* row = new juce::DynamicObject; row->setProperty("fixture", "physical processor surfaces");
            row->setProperty("pairs", i); row->setProperty("reused", reused); observations.add(juce::var(row));
        }
    }
    if (actual)
    {
        auto image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f); const auto original = actual->image;
        const float warmDensity = actual->rasterScale;
        check("production visible Card positive control actually warms a raster", original.isValid() && image.isValid() && card->isVisible());
        const auto centre = cabinet.cameraCentre(); const auto anchor = (cabinet.nodeCameraPosition() + centre) / cabinet.nodeScale;
        cabinet.requestNodeCamera(1.25f, anchor, centre, true);
        for (int elapsed : {20, 70, 120})
        { cabinet.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - elapsed; cabinet.timerCallback();
          image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f); }
        const bool warmed = cabinet.isTimerRunning() && actual->image == original && actual->camera().animating;
        cabinet.requestNodeCamera(1.4f, anchor, centre, true);
        image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f);
        check("actual camera timer and continuous retarget retain the production Card raster", warmed && actual->image == original);
        cabinet.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - 200.; cabinet.timerCallback();
        image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f);
        check("actual camera completion stops pinning and creates the final sharp Card raster",
            !cabinet.isTimerRunning() && !actual->camera().animating && actual->image != original);
        const float finalCardDensity = actual->rasterScale;
        struct PaintProbe final : juce::ComponentListener
        {
            int own = 0;
            void componentPainted(juce::Component&, const juce::ComponentPaintDiagnostics& diagnostics) override
            { own += !diagnostics.paintDuration.isEmpty(); }
        } panProbe;
        card->addComponentListener(&panProbe); card->repaint();
        image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f);
        const bool panPositiveControl = panProbe.own > 0; panProbe.own = 0;
        const auto beforePan = actual->image;
        const auto panLayouts = cabinet.nodeLayoutCount(); const auto worldBounds = card->getBounds();
        const auto panWorld = cabinet.position("CACHE"); const auto routes = cabinet.patchPanel.connections();
        const auto fixedInput = cabinet.card("INPUT")->getBounds(), fixedOutput = cabinet.card("OUTPUT")->getBounds();
        const auto originalCentre = cabinet.viewport.getLocalPoint(card, card->getLocalBounds().getCentre().toFloat());
        const auto originalPan = cabinet.nodeCameraPosition();
        cabinet.setNodeCameraPosition({-23.25f, -18.625f});
        image = cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f);
        const auto movedCentre = cabinet.viewport.getLocalPoint(card, card->getLocalBounds().getCentre().toFloat());
        check("actual signed fractional camera pan projects the Card without repainting its warm raster", panPositiveControl
            && actual->image == beforePan && panProbe.own == 0 && !actual->camera().animating
            && (movedCentre - originalCentre).getDistanceFrom(originalPan - cabinet.nodeCameraPosition()) < .05f
            && cabinet.nodeCameraPosition() == juce::Point<float>(-23.25f, -18.625f) && cabinet.viewport.getViewPosition().isOrigin()
            && card->getBounds() == worldBounds && cabinet.position("CACHE") == panWorld && cabinet.nodeLayoutCount() == panLayouts
            && cabinet.card("INPUT")->getBounds() == fixedInput && cabinet.card("OUTPUT")->getBounds() == fixedOutput
            && cabinet.patchPanel.connections() == routes);
        card->removeComponentListener(&panProbe);
        cabinet.setMixerView(true);
        const bool mixerUnpinned = !actual->camera().animating && actual->camera().scale == 1.f;
        juce::Image mixer(juce::Image::ARGB, 700, 700, true);
        { juce::Graphics g(mixer); g.addTransform(juce::AffineTransform::scale(1.5f)); actual->paint(g); }
        const auto mixerRaster = actual->image;
        { juce::Graphics g(mixer); g.addTransform(juce::AffineTransform::scale(2.f)); actual->paint(g); }
        check("production Mixer Card follows physical density without camera pinning", mixerUnpinned && actual->image != mixerRaster);
        auto* detail = new juce::DynamicObject; detail->setProperty("fixture", "actual SignalCabinet Card");
        detail->setProperty("warmRasterDensity", warmDensity); detail->setProperty("finalRasterDensity", finalCardDensity);
        detail->setProperty("warmImageRetainedDuringCamera", warmed); detail->setProperty("mixerUnpinned", mixerUnpinned);
        production = juce::var(detail);
    }
    juce::Array<juce::var> refinementObservations;
    for (float dpi : {1.f, 1.5f, 2.f})
    {
        const auto name = juce::String(dpi, 1) + "x refinement: ";
        Tile tile, fresh; CameraAwareCardCache::Camera camera{false, .75f}; int acknowledgements = 0;
        auto* cache = new CameraAwareCardCache(tile, [&] { return camera; }, [&] { ++acknowledgements; });
        tile.setCachedComponentImage(cache); fresh.setBufferedToImage(true);
        const auto render = [&](juce::CachedComponentImage& selected, float device)
        {
            const auto physical = camera.scale * device;
            juce::Image output(juce::Image::ARGB, juce::jmax(1, juce::roundToInt(228 * physical)),
                juce::jmax(1, juce::roundToInt(234 * physical)), true);
            { juce::Graphics g(output); g.addTransform(juce::AffineTransform::scale(physical)); selected.paint(g); }
            return output;
        };
        render(*cache, dpi); const auto warm = cache->image;
        camera.scale = 1.25f; cache->deferFinalDensity();
        const auto before = render(*cache, dpi); const auto paints = tile.paints;
        tile.parameter.setValueNotifyingHost(.8f); fresh.parameter.setValueNotifyingHost(.8f);
        const auto changed = render(*cache, dpi);
        check(name + "queued final density keeps real attached parameter damage live at the warm density",
            !camera.animating && tile.paints == paints + 1 && cache->image == warm && !same(before, changed) && acknowledgements == 0);
        cache->releaseFinalDensity(); const auto final = render(*cache, dpi); const auto exact = render(*fresh.getCachedComponentImage(), dpi);
        render(*cache, dpi);
        check(name + "only actual exact-density painting acknowledges once and retains strict fresh RGBA",
            acknowledgements == 1 && !cache->awaitingFinalPaint && !cache->densityDeferred
            && cache->rasterScale == camera.scale * dpi && same(final, exact));
        cache->deferFinalDensity(); camera.scale = 1.4f; const auto prior = cache->image;
        render(*cache, dpi * 1.25f); const bool dpiRestored = cache->image != prior && cache->rasterScale == camera.scale * (dpi * 1.25f);
        const auto beforeRelease = cache->image; cache->releaseResources(); render(*cache, dpi * 1.25f);
        check(name + "queued density cannot freeze a DPI or released-resource rebuild",
            dpiRestored && cache->image.isValid() && cache->image != beforeRelease && acknowledgements == 1);
    }
    {
        SignalCabinet multi; multi.setSize(1440, 640); multi.setVisible(true);
        auto a = machine, b = machine, c = machine;
        a.id = "REFINE-A"; b.id = "REFINE-B"; c.id = "REFINE-C";
        a.position = {30, 40}; b.position = {280, 40}; c.position = {530, 40};
        multi.configure({input, a, b, c, output}, {}, true, false);
        multi.setNodeOverview(false); multi.stopNodeCamera(); multi.setNodeCameraPosition({});
        auto snapshot = [&] { return multi.createComponentSnapshot(multi.getLocalBounds(), true, 1.f); };
        snapshot();
        struct CacheWrites final : juce::ComponentListener
        {
            int writes = 0;
            void componentPainted(juce::Component&, const juce::ComponentPaintDiagnostics& d) override { writes += d.wroteToCache; }
        } writes;
        for (const auto& id : {a.id, b.id, c.id}) multi.card(id)->addComponentListener(&writes);
        const auto allCaches = [&](auto predicate)
        { for (const auto& id : {a.id, b.id, c.id})
            { auto* cache = multi.refinementCache(multi.card(id)); if (!cache || !predicate(*cache)) return false; } return true; };
        const auto finishZoom = [&](float scale)
        {
            multi.requestNodeCamera(scale, {0.f, 0.f}, {0.f, 0.f}, true);
            multi.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - 120.; multi.timerCallback(); snapshot();
            multi.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - 200.; multi.timerCallback();
        };
        check("multi-card positive control warms three actual visible production caches",
            allCaches([](const auto& cache) { return cache.image.isValid(); })
            && multi.refinementVisible(*multi.card(a.id)) && multi.refinementVisible(*multi.card(b.id)) && multi.refinementVisible(*multi.card(c.id)));
        finishZoom(1.25f);
        auto* first = multi.refiningCard.getComponent(); const auto layouts = multi.nodeLayoutCount();
        const bool cameraStoppedBeforeRefinement = !multi.nodeCameraAnimating();
        multi.advanceCardRefinement(); multi.advanceCardRefinement();
        check("camera stops at 180ms but timer callbacks before paint cannot release a second final-density Card",
            cameraStoppedBeforeRefinement && first != nullptr && multi.refiningCard.getComponent() == first
            && multi.pendingCardRefinements.size() == 2 && multi.cardRefinementTimer.isTimerRunning());
        juce::Array<juce::var> perPaint;
        bool onePerPaint = true;
        for (int i = 0; i < 3; ++i)
        {
            if (i != 0) multi.advanceCardRefinement();
            writes.writes = 0; snapshot(); perPaint.add(writes.writes); onePerPaint &= writes.writes == 1;
        }
        check("three real production Cards perform one final-density cache write per acknowledged paint",
            onePerPaint && multi.nodeLayoutCount() == layouts && multi.refiningCard == nullptr
            && multi.pendingCardRefinements.empty() && !multi.cardRefinementTimer.isTimerRunning() && multi.refinementDeadline == 0);
        const auto exactCard = [&](SignalCabinet::Card& card)
        {
            SignalCabinet::Card reference(multi, card.state); reference.setVisible(true); reference.setSize(card.getWidth(), card.getHeight());
            reference.setCachedComponentImage(nullptr); reference.setBufferedToImage(true);
            const auto render = [&](juce::CachedComponentImage& cache)
            {
                juce::Image image(juce::Image::ARGB, juce::roundToInt(card.getWidth() * multi.nodeScale),
                    juce::roundToInt(card.getHeight() * multi.nodeScale), true);
                { juce::Graphics g(image); g.addTransform(juce::AffineTransform::scale(multi.nodeScale)); cache.paint(g); }
                return image;
            };
            return same(render(*card.getCachedComponentImage()), render(*reference.getCachedComponentImage()));
        };
        check("every drained production Card restores exact fresh standard-cache RGBA",
            exactCard(*multi.card(a.id)) && exactCard(*multi.card(b.id)) && exactCard(*multi.card(c.id))
            && allCaches([&](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint && cache.densityCameraScale == multi.nodeScale; }));
        finishZoom(1.1f);
        auto* unpainted = multi.refiningCard.getComponent();
        auto* unpaintedCache = multi.refinementCache(unpainted);
        const auto unpaintedRaster = unpaintedCache ? unpaintedCache->image : juce::Image();
        const bool missingAckPrimed = unpaintedCache && unpaintedCache->awaitingFinalPaint && multi.pendingCardRefinements.size() == 2;
        // No first-Card paint occurs. Advance the one-shot deadline explicitly;
        // this exercises production scheduling without a flaky wall-time wait.
        multi.refinementAckDeadline = juce::Time::getMillisecondCounterHiRes() - 1.; multi.advanceCardRefinement();
        const bool skippedOnlyFirst = missingAckPrimed && multi.refiningCard != nullptr && multi.refiningCard.getComponent() != unpainted
            && multi.pendingCardRefinements.size() == 1 && !unpaintedCache->densityDeferred && !unpaintedCache->awaitingFinalPaint
            && unpaintedCache->image == unpaintedRaster && unpaintedCache->densityCameraScale != multi.nodeScale;
        int laterCardsPainted = 0; bool laterCardsExact = true;
        for (int i = 0; i < 2; ++i)
        {
            if (i != 0) multi.advanceCardRefinement();
            if (auto* next = multi.refiningCard.getComponent())
            { laterCardsExact &= exactCard(*next); ++laterCardsPainted; }
        }
        const bool laterCardsDrained = multi.refiningCard == nullptr && multi.pendingCardRefinements.empty()
            && !multi.cardRefinementTimer.isTimerRunning() && multi.refinementDeadline == 0;
        const bool skippedStayedWarm = unpaintedCache && unpaintedCache->image == unpaintedRaster
            && unpaintedCache->densityCameraScale != multi.nodeScale;
        const bool skippedHealed = unpainted && exactCard(*unpainted) && unpaintedCache->densityCameraScale == multi.nodeScale;
        check("unpainted production Card ACK timeout skips only that Card, advances later Cards and self-heals on its next paint",
            skippedOnlyFirst && laterCardsPainted == 2 && laterCardsExact && laterCardsDrained && skippedStayedWarm && skippedHealed);
        finishZoom(.85f); snapshot();
        const auto deadline = multi.refinementDeadline; const auto queued = multi.pendingCardRefinements.size();
        multi.setNodeCameraPosition({-15.f, -11.f});
        check("pure signed pan preserves the pending refinement batch without machine layout or deadline restart",
            queued == 2 && multi.pendingCardRefinements.size() == queued && multi.refinementDeadline == deadline && multi.nodeLayoutCount() == layouts);
        multi.requestNodeCamera(1.15f, {0.f, 0.f}, {0.f, 0.f}, true);
        check("continuous zoom retarget cancels the old batch without changing camera animation semantics",
            multi.nodeCameraAnimating() && !multi.cardRefinementTimer.isTimerRunning() && multi.pendingCardRefinements.empty()
            && allCaches([](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint; }));
        multi.cameraStartedAt = juce::Time::getMillisecondCounterHiRes() - 90.; multi.timerCallback(); snapshot();
        multi.stopNodeCamera();
        check("manual camera cancellation refines the presented scale while leaving the camera stopped",
            !multi.nodeCameraAnimating() && multi.refiningCard != nullptr && multi.pendingCardRefinements.size() == 2);
        multi.setNodeCameraPosition({50000.f, 50000.f});
        check("panning queued Cards out of view clears density holds and leaves no idle refinement timer",
            multi.refiningCard == nullptr && multi.pendingCardRefinements.empty() && !multi.cardRefinementTimer.isTimerRunning()
            && allCaches([](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint; }));
        multi.setNodeCameraPosition({}); snapshot(); finishZoom(1.25f);
        multi.refinementDeadline = juce::Time::getMillisecondCounterHiRes() - 1.; multi.advanceCardRefinement();
        const bool fallbackStopped = multi.refiningCard == nullptr && multi.pendingCardRefinements.empty() && !multi.cardRefinementTimer.isTimerRunning();
        snapshot();
        check("missing-paint acknowledgement has a finite sharpness fallback with no permanent hold or polling",
            fallbackStopped && allCaches([&](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint && cache.densityCameraScale == multi.nodeScale; }));
        finishZoom(.9f); const bool mixerHadWork = multi.refiningCard != nullptr; multi.setMixerView(true);
        check("Mixer transition clears every Node-only refinement hold and timer",
            mixerHadWork && !multi.nodeCameraAnimating() && !multi.cardRefinementTimer.isTimerRunning() && multi.pendingCardRefinements.empty()
            && allCaches([](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint && !cache.camera().animating && cache.camera().scale == 1.f; }));
        multi.setMixerView(false); multi.setNodeOverview(false); multi.setNodeCameraPosition({}); snapshot(); finishZoom(1.15f);
        const bool hiddenHadWork = multi.refiningCard != nullptr;
        multi.setVisible(false);
        check("hidden cabinet releases pending density work without retaining an idle timer",
            hiddenHadWork && !multi.cardRefinementTimer.isTimerRunning() && multi.pendingCardRefinements.empty()
            && allCaches([](const auto& cache) { return !cache.densityDeferred && !cache.awaitingFinalPaint; }));
        multi.setVisible(true); snapshot(); finishZoom(.8f);
        const bool structureHadWork = multi.refiningCard != nullptr;
        juce::Component::SafePointer<SignalCabinet::Card> oldCard = multi.card(b.id);
        for (const auto& id : {a.id, b.id, c.id}) multi.card(id)->removeComponentListener(&writes);
        multi.configure({input, a, output}, {}, true, false);
        check("structural Card destruction cancels outstanding acknowledgements and the refinement timer",
            structureHadWork && oldCard == nullptr && multi.refiningCard == nullptr && multi.pendingCardRefinements.empty() && !multi.cardRefinementTimer.isTimerRunning());
        auto* row = new juce::DynamicObject; row->setProperty("fixture", "three actual production SignalCabinet Cards");
        row->setProperty("densityOnlyWritesPerPaint", perPaint); row->setProperty("originalCameraStoppedBeforeRefinement", cameraStoppedBeforeRefinement);
        row->setProperty("missingAckLaterCardsPainted", laterCardsPainted); row->setProperty("missingAckSkippedCardHealed", skippedHealed);
        row->setProperty("scope", "Explicit software paints and actual cache callbacks; timer ticks before paint are exercised, not native presentation timing.");
        refinementObservations.add(juce::var(row));
    }
    juce::Array<juce::var> manualPanObservations;
    for (const bool pending : {false, true})
    {
        const auto tag = juce::String(pending ? "queued-refinement-to-drag: " : "zoom-to-drag: ");
        SignalCabinet gesture; gesture.setSize(1440, 640); gesture.setVisible(true);
        auto a=machine,b=machine,c=machine;a.id="HAND-A";b.id="HAND-B";c.id="HAND-C";
        a.position={30,40};b.position={280,40};c.position={530,40};
        const std::array<juce::String,3> ids{a.id,b.id,c.id};
        gesture.configure({input,a,b,c,output}, {{"INPUT",a.id,0,0,0},{a.id,"OUTPUT",0,0,0}}, true,false);
        gesture.setNodeOverview(false);gesture.stopNodeCamera();gesture.setNodeCameraPosition({});
        const auto snapshot=[&]{return gesture.createComponentSnapshot(gesture.getLocalBounds(),true,1.f);};
        const auto caches=[&](auto predicate)
        {for(const auto& id:ids){auto* cache=gesture.refinementCache(gesture.card(id));if(!cache||!predicate(*cache))return false;}return true;};
        snapshot();
        const auto routes=gesture.patchPanel.connections();const auto layouts=gesture.nodeLayoutCount();
        const auto inputBox=gesture.card("INPUT")->getBounds(),outputBox=gesture.card("OUTPUT")->getBounds();
        const auto point=juce::Point<float>(float(gesture.viewport.getWidth())*.5f,float(gesture.viewport.getHeight()-50));
        const auto event=[&](juce::Point<float> where,int buttons)
        {const auto now=juce::Time::getCurrentTime();return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),where,
            juce::ModifierKeys(buttons),1,0,0,0,0,&gesture.viewport,&gesture.viewport,now,point,now,1,where!=point);};
        const auto prepare=[&]
        {
            gesture.requestNodeCamera(pending?1.25f:1.4f,{0,0},{0,0},true);
            gesture.cameraStartedAt=juce::Time::getMillisecondCounterHiRes()-80.;gesture.timerCallback();snapshot();
            if(pending){gesture.cameraStartedAt=juce::Time::getMillisecondCounterHiRes()-200.;gesture.timerCallback();snapshot();}
        };
        prepare();
        int expectedFinal=0;std::array<juce::Image,3> held;
        for(size_t i=0;i<ids.size();++i){auto* cache=gesture.refinementCache(gesture.card(ids[i]));held[i]=cache->image;expectedFinal+=cache->canDeferFinalDensity(gesture.nodeScale);}
        const bool admitted=expectedFinal==(pending?2:3)&&caches([](const auto& cache){return cache.image.isValid();});
        struct Writes final:juce::ComponentListener
        {int count=0;void componentPainted(juce::Component&,const juce::ComponentPaintDiagnostics& d)override{count+=d.wroteToCache;}} writes;
        for(const auto& id:ids)gesture.card(id)->addComponentListener(&writes);
        gesture.mouseDown(event(point,juce::ModifierKeys::leftButtonModifier));
        check(tag+"real press interrupts camera work and pins warm density without idle sharpening",
            admitted&&gesture.cameraPanning&&!gesture.isTimerRunning()&&!gesture.cardRefinementTimer.isTimerRunning()
            &&gesture.refiningCard==nullptr&&gesture.pendingCardRefinements.empty()&&caches([](const auto& cache){return cache.camera().animating;}));
        writes.count=0;bool retained=true;
        for(const auto delta:{juce::Point<float>(12,-6),juce::Point<float>(-8,10),juce::Point<float>(24,-8)})
        {
            gesture.mouseDrag(event(point+delta,juce::ModifierKeys::leftButtonModifier));gesture.advanceCardRefinement();snapshot();
            for(size_t i=0;i<ids.size();++i)retained &= gesture.refinementCache(gesture.card(ids[i]))->image==held[i];
        }
        const int dragWrites=writes.count;
        check(tag+"held drag changes only camera pose without density raster writes or machine layout",
            retained&&dragWrites==0&&gesture.nodeLayoutCount()==layouts&&gesture.position(a.id)==a.position&&gesture.position(b.id)==b.position
            &&gesture.position(c.id)==c.position&&gesture.card("INPUT")->getBounds()==inputBox&&gesture.card("OUTPUT")->getBounds()==outputBox
            &&gesture.patchPanel.connections()==routes);
        auto* liveCard=gesture.card(a.id);auto* liveCache=gesture.refinementCache(liveCard);
        const auto beforeContent=liveCache->image.createCopy();const auto beforeIdentity=liveCache->image;
        auto liveState=liveCard->state;liveState.name="Updated during held drag";liveCard->update(liveState);snapshot();
        check(tag+"presentation changes still invalidate live pixels while the density remains pinned",
            liveCache->image==beforeIdentity&&!same(beforeContent,liveCache->image)&&liveCard->nameplate.getText()==liveState.name&&gesture.cameraPanning);
        gesture.mouseUp(event(point+juce::Point<float>(24,-8),0));
        int finalWrites=0;bool paced=true;
        for(int i=0;i<3;++i){if(i)gesture.advanceCardRefinement();writes.count=0;snapshot();paced &= writes.count<=1;finalWrites+=writes.count;}
        const auto exact=[&](SignalCabinet::Card& current)
        {
            SignalCabinet::Card fresh(gesture,current.state);fresh.setVisible(true);fresh.setSize(current.getWidth(),current.getHeight());
            fresh.setCachedComponentImage(nullptr);fresh.setBufferedToImage(true);
            const auto render=[&](juce::CachedComponentImage& cache)
            {juce::Image image(juce::Image::ARGB,juce::jmax(1,juce::roundToInt(current.getWidth()*gesture.nodeScale)),
                juce::jmax(1,juce::roundToInt(current.getHeight()*gesture.nodeScale)),true);
             {juce::Graphics g(image);g.addTransform(juce::AffineTransform::scale(gesture.nodeScale));cache.paint(g);}return image;};
            return same(render(*current.getCachedComponentImage()),render(*fresh.getCachedComponentImage()));
        };
        bool quality=true;for(const auto& id:ids)quality &= exact(*gesture.card(id));
        gesture.mouseUp(event(point,0));
        check(tag+"release restores bounded final quality and repeated release leaves no timer or pin",
            paced&&finalWrites==expectedFinal&&quality&&!gesture.cameraPanning&&!gesture.isTimerRunning()
            &&!gesture.cardRefinementTimer.isTimerRunning()&&gesture.pendingCardRefinements.empty()&&gesture.refiningCard==nullptr
            &&caches([&](const auto& cache){return !cache.camera().animating&&!cache.densityDeferred&&!cache.awaitingFinalPaint&&cache.densityCameraScale==gesture.nodeScale;}));
        if (!pending)
        {
            juce::MouseWheelDetails fine{};
            fine.deltaY = -.06f; fine.isSmooth = true;
            bool heldBetweenSteps = true;
            writes.count = 0;
            for (int step = 0; step < 2; ++step)
            {
                heldBetweenSteps &= gesture.viewport.wheel(event(point, 0), fine)
                    && gesture.isTimerRunning() && !gesture.cardRefinementTimer.isTimerRunning();
                gesture.advanceNodeCameraAt(gesture.cameraStartedAt + SignalCabinet::fineWheelEaseMs + 1.);
                snapshot();
                heldBetweenSteps &= !gesture.isTimerRunning() && gesture.wheelMaterialTimer.isTimerRunning()
                    && gesture.refiningCard == nullptr && gesture.pendingCardRefinements.size() == ids.size()
                    && gesture.cardRefinementTimer.isTimerRunning() && writes.count == 0;
            }
            check("fine wheel reaches successive poses without rerasterising Cards between steps", heldBetweenSteps);
            gesture.finishFineWheel();
            bool singleWrites = true;
            for (size_t i = 0; i < ids.size(); ++i)
            {
                writes.count = 0;
                gesture.advanceCardRefinement();
                snapshot();
                singleWrites &= writes.count == 1;
            }
            for (const auto& id : ids) singleWrites &= exact(*gesture.card(id));
            check("quiet fine wheel restores exact Card pixels one at a time and disarms refinement",
                singleWrites && gesture.refiningCard == nullptr && gesture.pendingCardRefinements.empty()
                && !gesture.cardRefinementTimer.isTimerRunning() && gesture.patchPanel.connections() == routes);

            // A fast return should not sharpen cards which never left their
            // exact original raster. The starting scales include real overview
            // ratios for which single precision drifts by one ULP.
            const auto stepWheel = [&](float delta)
            {
                fine.deltaY = delta;
                const bool started = gesture.wheelCameraAt({24.f, 24.f}, fine);
                gesture.advanceNodeCameraAt(gesture.cameraStartedAt + SignalCabinet::nodeCameraEaseMs + 1.);
                return started && !gesture.nodeCameraAnimating();
            };
            bool precise = true, onlyChanged = true, stayedQuiet = true;
            for (const auto start : {113.f / 291.f, 125.f / 268.f, .71f})
            {
                gesture.requestNodeCamera(start, {}, {}, false);
                for (size_t i = 0; i < ids.size(); ++i) { gesture.advanceCardRefinement(); snapshot(); }
                precise &= gesture.nodeViewScale() == start
                    && caches([&](const auto& cache) { return cache.densityCameraScale == start; });
                writes.count = 0;
                precise &= stepWheel(.3f);
                gesture.advanceCardRefinement(); snapshot();
                stayedQuiet &= !gesture.refiningCard && writes.count == 0;
                gesture.finishFineWheel(); gesture.advanceCardRefinement(); snapshot();
                onlyChanged &= writes.count == 1 && gesture.pendingCardRefinements.size() == ids.size() - 1;
                precise &= stepWheel(-.3f) && gesture.nodeViewScale() == start;
                writes.count = 0;
                onlyChanged &= gesture.pendingCardRefinements.size() == 1;
                gesture.finishFineWheel(); gesture.advanceCardRefinement(); snapshot();
                onlyChanged &= writes.count == 1 && gesture.refiningCard == nullptr
                    && gesture.pendingCardRefinements.empty() && !gesture.cardRefinementTimer.isTimerRunning()
                    && caches([&](const auto& cache) { return cache.densityCameraScale == start; });
            }
            check("opposite wheel steps recover each starting density exactly", precise);
            check("an early refinement tick cannot compete with cable detail recovery", stayedQuiet);
            check("the reverse wheel only rewrites a card that actually changed density", onlyChanged);
        }
        gesture.mouseDown(event(point,juce::ModifierKeys::leftButtonModifier));gesture.setVisible(false);
        check(tag+"hiding aborts the manual gesture without leaving a resolution pin or background refinement",
            !gesture.cameraPanning&&!gesture.cardRefinementTimer.isTimerRunning()&&gesture.pendingCardRefinements.empty());
        gesture.setVisible(true);snapshot();
        gesture.mouseDown(event(point,juce::ModifierKeys::leftButtonModifier));gesture.setEnabled(false);
        const bool disabledAborted=!gesture.cameraPanning;
        gesture.setMachineEditingContext(true);
        const bool contextBegin=gesture.contextCameraDrag(0,point,juce::ModifierKeys::leftButtonModifier);
        const bool contextPinned=caches([](const auto& cache){return cache.camera().animating;});
        const bool contextHeld = !gesture.contextCameraKey(juce::KeyPress(juce::KeyPress::homeKey))
            && gesture.cameraPanning;
        const bool contextEnd=gesture.contextCameraDrag(2,point,{});
        check(tag+"drawer context can pan and finish without Home interrupting the drag",
            disabledAborted&&contextBegin&&contextPinned&&contextHeld&&contextEnd&&!gesture.cameraPanning&&!gesture.cardRefinementTimer.isTimerRunning());
        gesture.setMachineEditingContext(false);gesture.setEnabled(true);
        for(const auto& id:ids)gesture.card(id)->removeComponentListener(&writes);
        auto* row=new juce::DynamicObject;row->setProperty("scenario",tag);row->setProperty("admitted",admitted);
        row->setProperty("heldDensityRasterWrites",dragWrites);row->setProperty("expectedFinalWrites",expectedFinal);row->setProperty("releasedFinalWrites",finalWrites);
        row->setProperty("scope","Synthetic normal mouse entry and drawer entry with explicit software cache paints; no physical pointer/frame-rate/audio claim.");manualPanObservations.add(juce::var(row));
    }
    {
        SignalCabinet overview;
        overview.setSize(1080, 640);
        overview.setVisible(true);
        overview.configure({input, machine, output}, {}, true, false);
        overview.setNodeOverview(false);
        overview.requestNodeCamera(.5f, machine.position.toFloat(), {100.f, 80.f}, false);
        const juce::Image clear(juce::Image::ARGB, 1080, 640, true);
        const auto names = [&]
        {
            auto ink = clear.createCopy();
            juce::Graphics g(ink);
            overview.paintOverviewNameplates(g);
            return ink;
        };
        juce::MouseWheelDetails fine{};
        fine.deltaY = -.06f; fine.isSmooth = true;
        const bool started = overview.wheelCameraAt({100.f, 80.f}, fine);
        overview.advanceNodeCameraAt(overview.cameraStartedAt + SignalCabinet::fineWheelEaseMs + 1.);
        const bool quiet = !overview.isTimerRunning() && same(names(), clear);
        overview.finishFineWheel();
        check("overview labels stay out of short wheel gaps and reappear when scrolling stops",
            started && quiet && !same(names(), clear));
    }
    {
        auto pacedOwner = std::make_unique<SignalCabinet>(), referenceOwner = std::make_unique<SignalCabinet>();
        auto& paced = *pacedOwner; auto& reference = *referenceOwner;
        for (auto* target : {&paced, &reference})
        {
            target->setSize(1080, 640); target->setVisible(true);
            target->configure({input, machine, output}, {}, true, false);
            target->setNodeOverview(false); target->stopNodeCamera(); target->setNodeCameraPosition({-42.25f, 27.5f});
        }
        const auto centre = paced.cameraCentre();
        const auto anchor = (paced.nodeCameraPosition() + centre) / paced.nodeScale;
        for (auto* target : {&paced, &reference}) target->requestNodeCamera(1.4f, anchor, centre, true);
        check("camera retains its finite Timer activity and Card pin without a native peer", paced.isTimerRunning()
            && !paced.nodeCameraVBlankAvailable() && !paced.cameraVBlank && paced.card(machine.id)
            && static_cast<CameraAwareCardCache*>(paced.card(machine.id)->getCachedComponentImage())->camera().animating);
        const double local = juce::Time::getMillisecondCounterHiRes(), stamp = 10000.0;
        for (auto* target : {&paced, &reference})
        { target->cameraStartedAt = local - 20.; target->cameraAdvancedAt = local - 20.; }
        const auto samePose = [&]
        { return std::abs(paced.nodeScale - reference.nodeScale) < .00001f
            && paced.nodeCameraPosition().getDistanceFrom(reference.nodeCameraPosition()) < .001f; };
        paced.advanceNodeCameraFromVBlank(stamp, local); reference.advanceNodeCameraAt(local);
        check("different VBlank clock epoch maps to the original elapsed camera phase", samePose() && paced.nodeCameraVBlankRecent(local));
        paced.advanceNodeCameraFromVBlank(stamp + 1. / 60., local + 31.);
        reference.advanceNodeCameraAt(local + 1000. / 60.);
        const bool mappedPhase = samePose();
        reference.advanceNodeCameraAt(local + 31.);
        check("delayed VBlank delivery retains display phase instead of jumping to arrival phase", mappedPhase && !samePose());
        check("fresh arrival cannot hide a display timestamp older than the finite fallback window",
            paced.nodeCameraVBlankRecent(local + 40.) && !paced.nodeCameraVBlankRecent(local + 75.));
        paced.advanceNodeCameraAt(local + 100.);
        const auto advancedScale = paced.nodeScale; const auto advancedPan = paced.nodeCameraPosition();
        paced.advanceNodeCameraFromVBlank(stamp + .04, local + 120.);
        check("a recovered VBlank cannot rewind pose already advanced by fallback", paced.nodeScale == advancedScale
            && paced.nodeCameraPosition() == advancedPan && !paced.nodeCameraVBlankRecent(local + 120.));
        paced.advanceNodeCameraFromVBlank(stamp + .03, local + 121.);
        check("backward display timestamp releases the fallback gate without changing pose", !paced.cameraVBlankClockValid
            && paced.nodeScale == advancedScale && paced.nodeCameraPosition() == advancedPan);
        paced.advanceNodeCameraAt(paced.cameraStartedAt + 200.);
        const auto finalScale = paced.nodeScale; const auto finalPan = paced.nodeCameraPosition();
        paced.advanceNodeCameraFromVBlank(stamp + 1., local + 500.);
        check("fallback reaches the original target and stopped cameras ignore later display callbacks", !paced.isTimerRunning()
            && !paced.cameraVBlank && std::abs(finalScale - 1.4f) < .00001f
            && paced.nodeScale == finalScale && paced.nodeCameraPosition() == finalPan);
        paced.requestNodeCamera(1.8f, anchor, centre, true);
        const auto contextNow = juce::Time::getMillisecondCounterHiRes();
        paced.cameraStartedAt = paced.cameraAdvancedAt = contextNow - 20.;
        paced.advanceNodeCameraFromVBlank(15000., contextNow);
        paced.advanceNodeCameraFromVBlank(15000.03, contextNow + 1.);
        const auto contextPose = paced.nodeScale;
        const auto suspended = paced.suspendContextCamera();
        paced.restoreContextCamera(suspended); paced.timerCallback();
        check("drawer restores the last displayed VBlank phase without rewinding a led pose", suspended.animated
            && suspended.elapsed >= 49.9 && paced.isTimerRunning() && paced.nodeScale + .00001f >= contextPose);
        paced.stopNodeCamera(false);
       #if JUCE_WINDOWS
        paced.addToDesktop(0); paced.setVisible(true);
        paced.requestNodeCamera(1.7f, anchor, centre, true);
        const auto nativeNow = juce::Time::getMillisecondCounterHiRes();
        paced.cameraStartedAt = paced.cameraAdvancedAt = nativeNow - 20.;
        paced.advanceNodeCameraFromVBlank(20000., nativeNow);
        const auto freshScale = paced.nodeScale; const auto freshPan = paced.nodeCameraPosition();
        paced.cameraStartedAt = nativeNow - 200.; // A Timer pose tick would incorrectly finish this fixture.
        paced.timerCallback();
        check("native peer uses fresh VBlank while Timer remains only an activity watchdog", paced.cameraVBlank
            && paced.nodeCameraVBlankAvailable() && paced.isTimerRunning() && paced.nodeScale == freshScale
            && paced.nodeCameraPosition() == freshPan);
        paced.cameraStartedAt = nativeNow - 20.;
        paced.cameraVBlankDispatching = true; paced.advanceNodeCameraAt(paced.cameraStartedAt + 200.);
        paced.cameraVBlankDispatching = false;
        const bool deferred = paced.cameraVBlank && paced.cameraVBlankDetachQueued && !paced.isTimerRunning();
        paced.requestNodeCamera(1.5f, anchor, centre, true);
        // Outside dispatch, retarget may legitimately replace the old object.
        // The old queued cleanup must preserve this current driver, not its allocator address.
        auto* retargetedAttachment = paced.cameraVBlank.get();
        auto delivered = std::make_shared<bool>(false);
        juce::MessageManager::callAsync([delivered] { *delivered = true; });
        const auto until = GetTickCount64() + 250;
        while (!*delivered && GetTickCount64() < until)
        {
            MSG message{};
            if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            { if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); } }
            else Sleep(1);
        }
        check("queued end-of-VBlank detach cannot remove a newly retargeted active driver", deferred && *delivered
            && retargetedAttachment && paced.isTimerRunning() && paced.cameraVBlank.get() == retargetedAttachment && !paced.cameraVBlankDetachQueued);
        const auto hwnd = static_cast<HWND>(paced.getPeer()->getNativeHandle());
        ShowWindow(hwnd, SW_HIDE); // This fixture owns the peer on the runner's private desktop.
        paced.timerCallback(); paced.advanceNodeCameraAt(paced.cameraStartedAt + 200.);
        check("native-only hiding releases the display driver and still finishes within the finite fallback", !paced.nodeCameraVBlankAvailable()
            && !paced.cameraVBlank && !paced.isTimerRunning() && std::abs(paced.nodeScale - 1.5f) < .00001f);
        paced.removeFromDesktop();
       #endif
    }
   #if JUCE_WINDOWS
    {
        SignalCabinet sampled;sampled.setSize(1080,640);sampled.setVisible(true);
        sampled.configure({input,machine,output},{{"INPUT","CACHE",0,0,0},{"INPUT","CACHE",1,1,0},
            {"CACHE","OUTPUT",0,0,0},{"CACHE","OUTPUT",1,1,0}},true,false);
        sampled.setNodeOverview(false);sampled.stopNodeCamera();
        struct NativePaint final : juce::ComponentListener
        {
            struct Stats {int root=0,patch=0,animated=0,cacheReads=0,cacheWrites=0;double own=0,total=0,maximum=0,patchOwn=0;};
            SignalCabinet& owner;int phase=0;std::array<Stats,4> stats{};
            float firstAnimated=0;bool varyingAnimatedPose=false;
            explicit NativePaint(SignalCabinet& value):owner(value){}
            void componentPainted(juce::Component& component,const juce::ComponentPaintDiagnostics& diagnostic) override
            {
                auto& row=stats[size_t(phase)];using Ms=std::chrono::duration<double,std::milli>;
                if(&component==&owner)
                {
                    ++row.root;const auto own=diagnostic.paintDuration.get<Ms>();row.own+=own;
                    row.total+=diagnostic.totalPaintDuration.get<Ms>();row.maximum=juce::jmax(row.maximum,diagnostic.totalPaintDuration.get<Ms>());
                    if(owner.nodeCameraAnimating())
                    {
                        if(!row.animated)firstAnimated=owner.nodeViewScale();
                        else varyingAnimatedPose |= std::abs(firstAnimated-owner.nodeViewScale())>.0001f;
                        ++row.animated;
                    }
                }
                else if(component.getComponentID()=="native-observed-patch")
                {++row.patch;row.patchOwn+=diagnostic.paintDuration.get<Ms>();}
                else {row.cacheReads+=diagnostic.readFromCache;row.cacheWrites+=diagnostic.wroteToCache;}
            }
        } observer(sampled);
        sampled.patchPanel.setComponentID("native-observed-patch");
        sampled.addComponentListener(&observer);sampled.patchPanel.addComponentListener(&observer);
        for(auto& item:sampled.cards)item->addComponentListener(&observer);
        sampled.addToDesktop(0);sampled.setVisible(true);
        auto* peer=sampled.getPeer();juce::String renderer;
        if(peer)renderer=peer->getAvailableRenderingEngines()[peer->getCurrentRenderingEngine()];
        const auto pumpFor=[](int milliseconds)
        {
            const auto until=GetTickCount64()+milliseconds;
            while(GetTickCount64()<until)
            {
                MSG message{};
                if(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))
                {if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);}}
                else Sleep(1);
            }
        };
        pumpFor(400);observer.phase=1;
        const auto centre=sampled.cameraCentre();
        for(const float target:{1.5f,.75f})
        {const auto anchor=(sampled.nodeCameraPosition()+centre)/sampled.nodeViewScale();sampled.requestNodeCamera(target,anchor,centre,true);pumpFor(300);}
        const bool painted=observer.stats[0].root+observer.stats[1].root>0;
        observer.phase=2;
        const auto quiet=[&]{return !sampled.nodeCameraAnimating() && !sampled.patchPanel.animationTimerRunning()
            && !sampled.cardRefinementTimer.isTimerRunning() && sampled.pendingCardRefinements.empty()
            && !sampled.refiningCard && !sampled.cameraVBlankDetachQueued;};
        if(painted){const auto deadline=GetTickCount64()+2500;while(!quiet() && GetTickCount64()<deadline)pumpFor(10);}
        const bool settled=quiet();const auto scale=sampled.nodeViewScale();const auto pan=sampled.nodeCameraPosition();
        observer.phase=3;if(settled)pumpFor(300);
        check("private native scene receives natural paints at different active camera poses",painted
            && observer.stats[1].animated>=2 && observer.varyingAnimatedPose);
        check("natural native animation refinement and cable tails stop before quiet observation",settled
            && quiet() && sampled.nodeViewScale()==scale && sampled.nodeCameraPosition()==pan);
        auto* row=new juce::DynamicObject;row->setProperty("fixture","natural-private-native-camera");row->setProperty("renderer",renderer);
        row->setProperty("nativePaintAvailable",painted);row->setProperty("settled",settled);
        juce::Array<juce::var> phases;const char* names[]{"warm","two-api-eases","settle","quiet"};
        for(size_t i=0;i<observer.stats.size();++i)
        {
            const auto& s=observer.stats[i];auto* phase=new juce::DynamicObject;phase->setProperty("phase",names[i]);
            phase->setProperty("rootCallbacks",s.root);phase->setProperty("animatedCallbacks",s.animated);
            phase->setProperty("rootOwnMs",s.own);phase->setProperty("rootInclusiveMs",s.total);phase->setProperty("rootMaxInclusiveMs",s.maximum);
            phase->setProperty("patchCallbacks",s.patch);phase->setProperty("patchOwnMs",s.patchOwn);
            phase->setProperty("cardCacheReads",s.cacheReads);phase->setProperty("cardCacheWrites",s.cacheWrites);phases.add(juce::var(phase));
        }
        row->setProperty("phases",phases);row->setProperty("scope","Normal message-pump delivery to one synthetic private HWND; API camera requests, actual component CPU paint callbacks including observer overhead. Inclusive and child durations overlap. No forced paint/snapshot/manual camera clock, ordinary desktop, DWM/GPU FPS, physical input or audio qualification.");observations.add(juce::var(row));
        for(auto& item:sampled.cards)item->removeComponentListener(&observer);
        sampled.patchPanel.removeComponentListener(&observer);sampled.removeComponentListener(&observer);

        // Use the same private peer after measurement. Force the ACK timer to
        // run between the real plate paint and its queued continuation.
        auto* splitCard = sampled.card("CACHE");
        bool testedNativeSplit = false;
        if (auto* cache = sampled.refinementCache(splitCard); cache && peer)
        {
            const auto draw = [&](CameraAwareCardCache& raster)
            {
                const auto pixels = splitCard->getLocalBounds() * sampled.nodeScale;
                juce::Image frame(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, juce::NativeImageType{});
                juce::Graphics g(frame); g.addTransform(juce::AffineTransform::scale(sampled.nodeScale));
                raster.paint(g);
            };
            sampled.requestNodeCamera(1.f, {}, {}, false);
            sampled.cancelCardRefinement(false);
            cache->releaseResources(); draw(*cache);
            const auto warm = cache->image;
            const auto data = warm.getPixelData();
            if (data && data->getBackupExtensions() && data->getBackupExtensions()->canBackup())
            {
                testedNativeSplit = true;
                sampled.requestNodeCamera(.875f, {}, {}, false);
                draw(*cache);
                const bool yielded = sampled.refiningCard.getComponent() == splitCard
                    && cache->awaitingYieldedPaint() && cache->image == warm;
                // Observe the actual parent damage before pumping any messages.
                // A later snapshot alone would mask a missing repaint request.
                struct Damage final : juce::CachedComponentImage
                {
                    int calls = 0;
                    juce::Rectangle<int> area;
                    bool invalidate(const juce::Rectangle<int>& rect) override { ++calls; area = rect; return true; }
                    bool invalidateAll() override { ++calls; area = {}; return true; }
                    void paint(juce::Graphics&) override {}
                    void releaseResources() override {}
                };
                auto* damage = new Damage();
                sampled.workspace.setCachedComponentImage(damage);
                damage->calls = 0;
                sampled.refinementAckDeadline = juce::Time::getMillisecondCounterHiRes() - 1.;
                sampled.advanceCardRefinement();
                const bool localRetry = damage->calls == 1 && damage->area == splitCard->getBoundsInParent();
                sampled.workspace.setCachedComponentImage(nullptr);
                check("a late split paint requests only its own card when the ACK timer wins",
                    yielded && localRetry && !cache->awaitingFinalPaint && !sampled.refiningCard
                    && sampled.pendingCardRefinements.empty() && !sampled.cardRefinementTimer.isTimerRunning());
                CameraAwareCardCache reference(*splitCard, cache->camera);
                draw(*cache); draw(reference);
                check("the timed-out card sharpens in one pass without rearming refinement",
                    cache->densityCameraScale == sampled.nodeScale && cache->image != warm
                    && same(cache->image, reference.image) && !sampled.cardRefinementTimer.isTimerRunning());
            }
        }
        row->setProperty("nativeSplitTimeoutTested", testedNativeSplit);
        sampled.stopNodeCamera(false);sampled.setVisible(false);sampled.removeFromDesktop();
    }
   #endif
    {
        // Controlled reproduction of the former all-Card repaint statement,
        // not an old-build/native-frame baseline. Paint every warm bank Card,
        // including the clipped channels, through its real production cache.
        hifi::LookAndFeel theme;
        SignalCabinet dense; dense.setLookAndFeel(&theme); dense.setSize(1080, 640); dense.setVisible(true);
        auto in = input, out = output;
        in.gainAvailable = out.gainAvailable = true; in.muteAvailable = out.muteAvailable = true;
        std::vector<SignalCabinet::Endpoint> endpoints{in};
        auto sum = machine; sum.id = "MIX"; sum.name = "Mix"; sum.kind = PatchGraph::Kind::mixer;
        sum.lane = -2; sum.slot = -1; sum.inputPorts = 8; sum.editable = false; endpoints.push_back(sum);
        for (int n = 0; n < 8; ++n)
        {
            auto strip = sum; strip.id = "DENSE-" + juce::String(n); strip.name = "Channel " + juce::String(n + 1); strip.lane = n;
            strip.gainAvailable = strip.panAvailable = strip.muteAvailable = true; strip.renamable = true;
            endpoints.push_back(strip);
        }
        for (int n = 0; n < 3; ++n)
        {
            auto insert = machine; insert.id = juce::String("DENSE-") + char('A' + n); insert.name = "Insert " + juce::String(n + 1);
            insert.lane = n == 2 ? 1 : 0; insert.slot = n == 2 ? 0 : n;
            insert.gainAvailable = insert.hostMixAvailable = insert.bypassAvailable = true; endpoints.push_back(insert);
        }
        endpoints.push_back(out);
        std::vector<MonoPatchPanel::Cable> cables;
        const auto connect = [&](const juce::String& from, const juce::String& to, int port = 0)
        { for (int channel = 0; channel < 2; ++channel) cables.push_back({from, to, channel, channel, port}); };
        connect("INPUT", "DENSE-A"); connect("DENSE-A", "DENSE-B"); connect("DENSE-B", "DENSE-0");
        connect("INPUT", "DENSE-C"); connect("DENSE-C", "DENSE-1");
        for (int n = 0; n < 8; ++n)
        { const auto id = "DENSE-" + juce::String(n); if (n > 1) connect("INPUT", id); connect(id, "MIX", n); }
        connect("MIX", "OUTPUT");
        dense.configure(endpoints, cables, false, false); dense.setMixerView(true, false);
        const auto model = dense.endpoints(); const auto positions = dense.positions;
        struct Writes final : juce::ComponentListener
        {
            std::map<juce::String, int> counts;
            std::vector<juce::Component::SafePointer<juce::Component>> watched;
            void watch(juce::Component& card) { watched.emplace_back(&card); card.addComponentListener(this); }
            void finish() { for (auto& card : watched) if (card) card->removeComponentListener(this); watched.clear(); }
            ~Writes() override { finish(); }
            void componentPainted(juce::Component& component, const juce::ComponentPaintDiagnostics& d) override
            { if (d.wroteToCache) if (auto* card = dynamic_cast<SignalCabinet::Card*>(&component)) ++counts[card->state.id]; }
        } writes;
        for (auto& card : dense.cards) writes.watch(*card);
        const auto render = [&]
        {
            // Exclude the animated cable apron from the exact-pixel oracle.
            return std::array<juce::Image, 3>{dense.workspace.createComponentSnapshot(dense.workspace.getLocalBounds(), true, 1.f),
                dense.rackBoard.createComponentSnapshot(dense.rackBoard.getLocalBounds(), true, 1.f),
                dense.createComponentSnapshot(dense.deskBounds, true, 1.f)};
        };
        struct Hardware {SignalCabinet::Card::Face face; juce::Component* parent; juce::Rectangle<int> bounds; bool visible;};
        const auto hardware = [](const SignalCabinet::Card& card)
        { return Hardware{card.face, card.getParentComponent(), card.getBounds(), card.isVisible()}; };
        const std::array<std::pair<juce::String, juce::String>, 2> transitions{{{"DENSE-0", "DENSE-1"}, {"DENSE-A", "DENSE-B"}}};
        for (const auto& transition : transitions)
        {
            const auto prepare = [&] { dense.select("DENSE-0"); dense.select(transition.first); render(); writes.counts.clear(); };
            prepare(); const auto oldOwner = dense.deskChannelId;
            std::map<juce::String, Hardware> prior;
            for (const auto& card : dense.cards) prior.emplace(card->state.id, hardware(*card));
            dense.select(transition.second);
            const juce::StringArray changed{transition.first, transition.second, oldOwner, dense.deskChannelId};
            juce::StringArray unrelated;
            for (const auto& card : dense.cards)
            {
                const auto before = prior.at(card->state.id), after = hardware(*card);
                if (before.visible && after.visible && before.face == after.face && before.parent == after.parent && before.bounds == after.bounds
                    && !changed.contains(card->state.id)) unrelated.add(card->state.id);
            }
            for (auto& card : dense.cards) card->repaint(); // The removed production statement, as a positive control only.
            const auto legacy = render(); const auto legacyCounts = writes.counts;
            prepare(); const auto bank = dense.viewport.getViewPosition(); dense.select(transition.second);
            const auto selected = render(); const auto selectedCounts = writes.counts;
            const auto total = [](const auto& counts) { int value = 0; for (const auto& item : counts) value += item.second; return value; };
            const auto unrelatedWrites = [&](const auto& counts)
            { int value = 0; for (const auto& id : unrelated) if (const auto it = counts.find(id); it != counts.end()) value += it->second; return value; };
            const auto name = "warm eight-channel " + transition.first + " to " + transition.second + ": ";
            check(name + "all-Card positive control rewrites unrelated production rasters", unrelated.size() >= 6 && unrelatedWrites(legacyCounts) > 0);
            check(name + "selection keeps unrelated rasters warm and reduces actual cache writes",
                unrelatedWrites(selectedCounts) == 0 && total(selectedCounts) > 0 && total(selectedCounts) < total(legacyCounts));
            check(name + "selected rows and owner hardware match the fully invalidated reference pixels",
                same(legacy[0], selected[0]) && same(legacy[1], selected[1]) && same(legacy[2], selected[2]));
            check(name + "selection preserves bank routes positions and endpoint parameters", dense.selection() == transition.second
                && dense.selectedMixerChannel() == (transition.second == "DENSE-1" ? "DENSE-1" : "DENSE-0")
                && dense.viewport.getViewPosition() == bank && dense.patchPanel.connections() == cables && dense.positions == positions && dense.endpoints() == model);
            auto* detail = new juce::DynamicObject; detail->setProperty("fixture", "controlled-warm-eight-channel-selection");
            detail->setProperty("from", transition.first); detail->setProperty("to", transition.second);
            detail->setProperty("allCardRepaintWrites", total(legacyCounts)); detail->setProperty("selectionWrites", total(selectedCounts));
            detail->setProperty("unrelatedAllCardRepaintWrites", unrelatedWrites(legacyCounts)); detail->setProperty("unrelatedSelectionWrites", unrelatedWrites(selectedCounts));
            detail->setProperty("scope", "Controlled reproduction of the old explicit repaint loop; actual Card cache-write diagnostics and exact software material pixels. Static bank/rack/desk snapshots exclude cable animation. No native timing, ordinary desktop, physical input or FPS claim.");
            observations.add(juce::var(detail));
        }
        for (const bool bypass : {false, true})
        {
            const juce::String id = bypass ? "DENSE-A" : "DENSE-5";
            const auto prefix=juce::String("switch value ")+(bypass?"bypass: ":"mute: ");
            const auto prepare = [&]
            { dense.configure(model,cables,false,false); dense.revealEndpoint(id); render(); writes.counts.clear(); };
            auto changed = model;
            for (auto& endpoint : changed) if (endpoint.id == id)
            { if (bypass) endpoint.bypass = true; else endpoint.mute = true; }
            const auto total = [](const auto& counts)
            { int value=0;for(const auto& item:counts)value+=item.second;return value; };
            const auto unrelated = [&](const auto& counts)
            { int value=0;for(const auto& item:counts)if(item.first!=id)value+=item.second;return value; };
            prepare();
            const auto* presented=dense.card(id);
            check(prefix+"target is visible in its actual owner rack or channel viewport",presented && presented->isVisible()
                && dense.deskChannelId==(bypass?"DENSE-0":id)
                && presented->getParentComponent()==(bypass?&dense.rackBoard:&dense.workspace)
                && (bypass?dense.rackViewport:dense.viewport).getViewArea().contains(presented->getBounds()));
            dense.configure(changed,cables,false,false);
            for(auto& card:dense.cards)card->repaint(); // Full-invalidation reference, not old pipeline timing.
            const auto reference=render();const auto fullWrites=writes.counts;
            prepare();dense.configure(changed,cables,false,false);
            const auto updated=render();const auto valueWrites=writes.counts;
            auto* target=dense.card(id);
            check(prefix+"full invalidation control rewrites unrelated hardware",unrelated(fullWrites)>0);
            check(prefix+"only changed acknowledged hardware redraws and actual state updates",target && total(valueWrites)==1 && unrelated(valueWrites)==0
                && (bypass?target->bypass.getToggleState():target->mute.getToggleState())
                && dense.endpoints()==changed && dense.positions==positions && dense.patchPanel.connections()==cables);
            check(prefix+"live controls match full-reference material pixels",same(reference[0],updated[0])
                && same(reference[1],updated[1]) && same(reference[2],updated[2]));
            prepare();
            if(target)(bypass?target->bypass:target->mute).setToggleState(true,juce::dontSendNotification);
            dense.configure(model,cables,false,false);render();
            check(prefix+"rejected optimistic toggle returns to acknowledged value without unrelated redraw",target
                && !(bypass?target->bypass.getToggleState():target->mute.getToggleState())
                && unrelated(writes.counts)==0 && dense.endpoints()==model);
            auto* detail=new juce::DynamicObject;detail->setProperty("fixture","pure-switch-value-refresh");
            detail->setProperty("kind",bypass?"bypass":"mute");detail->setProperty("fullInvalidationWrites",total(fullWrites));
            detail->setProperty("valueWrites",total(valueWrites));detail->setProperty("unrelatedValueWrites",unrelated(valueWrites));
            detail->setProperty("scope","Acknowledged pure boolean update through production configure and full-invalidation reference; not running-mute status changes, ordinary FPS or audio qualification.");
            observations.add(juce::var(detail));
        }
        dense.configure(model, cables, false, false);
        dense.revealEndpoint("DENSE-A");
        render();
        const auto pendingReason = juce::String::fromUTF8("正在等待调整确认。");
        auto waiting = model;
        for (auto& endpoint : waiting)
            if (endpoint.bypassAvailable) endpoint.bypassBlockReason = pendingReason;
        int fullPixels = 0, pendingPixels = 0, restoredPixels = 0;
        const auto damage = [&](int& pixels, bool pending)
        {
            bool valid = true;
            for (const auto& id : {"DENSE-A", "DENSE-B"})
            {
                auto* card = dense.card(id);
                const auto* cache = SignalCabinet::refinementCache(card);
                if (!card || !cache) return false;
                juce::RectangleList<int> invalid(card->getLocalBounds());
                invalid.subtract(cache->validArea);
                for (const auto& area : invalid) pixels += area.getWidth() * area.getHeight();
                const auto button = card->bypass.getBounds();
                const auto tooltip = card->bypass.getTooltip();
                valid &= card->bypass.isVisible() && card->bypass.isEnabled() != pending
                    && tooltip.isNotEmpty() && (tooltip == pendingReason) == pending
                    && !card->bypass.getToggleState() && !invalid.isEmpty() && button.contains(invalid.getBounds());
                if (pending) fullPixels += card->getWidth() * card->getHeight();
            }
            return valid;
        };
        dense.configure(waiting, cables, false, false);
        const bool blocked = damage(pendingPixels, true) && dense.endpoints() == waiting;
        render();
        dense.configure(model, cables, false, false);
        const bool restored = damage(restoredPixels, false) && dense.endpoints() == model;
        check("pending bypass admission and acknowledgement damage only the two visible switch bounds",
            blocked && restored && dense.positions == positions && dense.patchPanel.connections() == cables);
        auto* pendingDamage = new juce::DynamicObject;
        pendingDamage->setProperty("fixture", "pending-adjustment-bypass-damage");
        pendingDamage->setProperty("fullCardLogicalPixels", fullPixels);
        pendingDamage->setProperty("blockedLogicalPixels", pendingPixels);
        pendingDamage->setProperty("restoredLogicalPixels", restoredPixels);
        observations.add(juce::var(pendingDamage));
        dense.configure(model,cables,false,false);render();writes.counts.clear();
        auto statusChanged=model;bool strict=false;
        for(auto& endpoint:statusChanged)if(endpoint.id=="DENSE-5")
        { const auto original=endpoint;endpoint.mute=true;endpoint.status="MUTED";endpoint.detail="Acknowledged mute status";endpoint.statusTone=2;strict=!original.sameLayout(endpoint); }
        dense.configure(statusChanged,cables,false,false);render();
        check("switch changed-status mute retains complete fallback and updated status",strict
            && dense.card("DENSE-5")->state.status=="MUTED" && dense.card("DENSE-5")->state.statusTone==2
            && dense.card("DENSE-5")->mute.getToggleState() && writes.counts.size()>1 && dense.endpoints()==statusChanged);
        // Opening a device leaves a clipped, read-only bank under the editor.
        // Paint through the parent: JUCE records cache writes only when it has
        // started a cache read for this child. Crop to the actual exposed band.
        dense.configure(model, cables, false, false);
        dense.revealEndpoint("DENSE-A");
        dense.setMachineEditingContext(true, "DENSE-A");
        dense.setEnabled(false);
        const int top = dense.card("INPUT")->getY();
        bool warm = true, updated = true, returned = true, stablePreview = true, pilotFollowsBlock = true;
        uint64_t revision = 1000;
        for (int height : {64, 160, 345})
        {
            dense.setNodeVisibleContext({0, top, dense.getWidth(), height});
            for (const auto* id : {"INPUT", "DENSE-0", "OUTPUT"})
            {
                auto& channel = *dense.card(id);
                auto& cache = *channel.getCachedComponentImage();
                const auto paintChannel = [&]
                {
                    return channel.getParentComponent()->createComponentSnapshot(channel.getBounds().withHeight(height), true, 1.75f);
                };
                channel.updateSignalMeter(0.f, true, ++revision);
                cache.invalidateAll();
                writes.counts.clear();
                auto previous = paintChannel();
                warm &= !channel.gain.isVisible() && channel.canSeparateLights() && writes.counts[id] > 0;
                writes.counts.clear();
                channel.resized();
                const auto unchanged = paintChannel();
                stablePreview &= same(previous, unchanged) && writes.counts.count(id) == 0;
                cache.invalidateAll();
                stablePreview &= same(unchanged, paintChannel());
                for (const float peak : {1.1f, .02f, 0.f})
                {
                    writes.counts.clear();
                    channel.updateSignalMeter(peak, peak != 0.f, ++revision);
                    const auto next = paintChannel();
                    warm &= writes.counts.count(id) == 0;
                    cache.invalidateAll();
                    updated &= !same(previous, next) && same(next, paintChannel());
                    previous = next;
                }
                // The held peak can stay unchanged as a quiet source starts
                // or stops. Its pilot must follow the block in both layouts.
                channel.updateSignalMeter(.02f, true, ++revision, false);
                const auto held = paintChannel();
                writes.counts.clear();
                pilotFollowsBlock &= channel.updateSignalMeter(.02f, true, ++revision, true);
                const auto quiet = paintChannel();
                pilotFollowsBlock &= !same(held, quiet) && writes.counts.count(id) == 0;
                pilotFollowsBlock &= channel.updateSignalMeter(.02f, true, ++revision, false);
                pilotFollowsBlock &= same(held, paintChannel()) && writes.counts.count(id) == 0;
            }
        }
        check("editor preview meter changes leave warm channel faces intact", warm);
        check("relayout at the same divider retains preview readouts and matches a fresh draw", stablePreview);
        check("preview overload, decay and loss match a full repaint on horizontal and vertical ladders", updated);
        check("quiet pilot follows the current block under a held peak without repainting the strip", pilotFollowsBlock);
        // Visit both sides of the compact breakpoint, including the first
        // appearance and disappearance of the miniature fader cap. Do not
        // invalidate between the preceding fresh frame and the moved frame.
        bool followsDivider = true;
        for (int height : {268, 178, 96, 78, 154, 192, 257})
        {
            dense.setNodeVisibleContext({0, top, dense.getWidth(), height});
            for (const auto* id : {"INPUT", "DENSE-0", "OUTPUT"})
            {
                auto& channel = *dense.card(id);
                channel.updateSignalMeter(.36f, true, ++revision);
                const auto crop = channel.getBounds().withHeight(height);
                auto& parent = *channel.getParentComponent();
                const auto moved = parent.createComponentSnapshot(crop, true, 1.75f);
                channel.getCachedComponentImage()->invalidateAll();
                followsDivider &= same(moved, parent.createComponentSnapshot(crop, true, 1.75f));
            }
        }
        check("moving the divider in both directions matches fresh strip names, lights and fader caps", followsDivider);
        // createComponentSnapshot rounds the image size and derives a new
        // effective density for each crop. Keep the canvas fixed for the
        // cache-write check, as it is in a window at a constant desktop DPI.
        bool retainedPlates = true, anchored = true;
        for (int height : {268, 154, 96, 64, 192, 257})
        {
            dense.setNodeVisibleContext({0, top, dense.getWidth(), height});
            for (const auto* id : {"INPUT", "DENSE-0", "OUTPUT"})
            {
                auto& channel = *dense.card(id);
                writes.counts.clear();
                const auto picture = channel.getParentComponent()->createComponentSnapshot(
                    channel.getBounds().withHeight(268), true, 1.75f);
                retainedPlates &= picture.isValid() && (height == 268 || writes.counts.count(id) == 0);
                const auto meter = channel.deskMeterBox();
                anchored &= channel.previewSettings.getY() == 26 && !meter.isEmpty()
                    && meter.getY() >= channel.previewSettings.getBottom()
                    && channel.previewDeskExposure().contains(meter)
                    && (height == 64 ? meter.getWidth() > meter.getHeight()
                                     : height < 192 || meter.getHeight() > meter.getWidth());
            }
        }
        check("revealing and hiding the small faders retains the fixed channel plates", retainedPlates);
        check("the gain and the live meter both fit below the name at every drawer height", anchored);
        dense.setNodeVisibleContext({});
        dense.setMachineEditingContext(false);
        dense.setEnabled(true);
        for (const auto* id : {"INPUT", "DENSE-0", "OUTPUT"})
            returned &= dense.card(id)->gain.isVisible() && dense.card(id)->canSeparateLights();
        check("closing the editor restores live fader lights on the same route", returned && dense.patchPanel.connections() == cables);
        writes.finish();
        dense.setLookAndFeel(nullptr);
    }
    auto* result = new juce::DynamicObject; result->setProperty("checks", checks); result->setProperty("count", checks.size());
    result->setProperty("failed", failed); result->setProperty("observations", observations);
    result->setProperty("productionCard", production);
    result->setProperty("settledDiagnostics", settledDiagnostics);
    result->setProperty("refinementObservations", refinementObservations);
    result->setProperty("manualPanObservations", manualPanObservations);
    result->setProperty("scope", "Actual public JUCE cache API and standard-cache positive control; device-free material card with SliderParameterAttachment, software RGBA/invalidation at 1/1.5/2x and synthetic VBlank clock math. A Windows private native peer covers watchdog, deferred detach/retarget and native-only hiding. No physical input, DWM/GPU FPS, audio processing or GPU device-loss injection.");
    return juce::var(result);
}
}
