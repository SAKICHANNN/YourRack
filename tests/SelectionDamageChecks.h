#pragma once
#include "ui/SignalCabinet.h"
#include <cstring>

namespace aura
{
inline juce::var selectionDamageChecks(const juce::File& directory)
{
    juce::Array<juce::var> rows; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject;
        row->setProperty("name", name); row->setProperty("passed", passed);
        rows.add(juce::var(row)); failed += !passed;
    };
    struct Damage final : juce::CachedComponentImage
    {
        CameraAwareCardCache real;
        int full = 0, partial = 0;
        explicit Damage(juce::Component& owner) : real(owner, [] { return CameraAwareCardCache::Camera{}; }) {}
        void paint(juce::Graphics& g) override { real.paint(g); }
        bool invalidateAll() override { ++full; return real.invalidateAll(); }
        bool invalidate(const juce::Rectangle<int>& area) override { ++partial; return real.invalidate(area); }
        void releaseResources() override { real.releaseResources(); }
        void reset() { full = partial = 0; }
    };
    SignalCabinet cabinet; cabinet.setSize(1080, 640); cabinet.setVisible(true);
    SignalCabinet::Endpoint input, a, b, output;
    input.id = "INPUT"; input.name = "Input"; input.kind = PatchGraph::Kind::source; input.position = {20, 44};
    a.id = "A"; a.name = "Tone A"; a.position = {270, 44}; a.slot = 0;
    b = a; b.id = "B"; b.name = "Tone B"; b.position = {520, 44}; b.slot = 1;
    output.id = "OUTPUT"; output.name = "Output"; output.kind = PatchGraph::Kind::sink; output.position = {770, 44};
    for (auto* item : {&input, &a, &b, &output}) { item->confirmed = true; item->positioned = true; }
    a.editable = b.editable = true;
    const std::vector<MonoPatchPanel::Cable> leads{{"INPUT", "A", 0, 0, 0}, {"A", "B", 0, 0, 0}, {"B", "OUTPUT", 0, 0, 0}};
    cabinet.configure({input, a, b, output}, leads, false, false);
    cabinet.setNodeOverview(false); cabinet.select("A");
    std::map<juce::String, Damage*> damage;
    for (auto& card : cabinet.cards)
    {
        auto* spy = new Damage(*card); card->setCachedComponentImage(spy); damage[card->state.id] = spy;
    }
    const auto reset = [&] { for (auto& item : damage) item.second->reset(); };
    const auto clean = [&] { return std::all_of(damage.begin(), damage.end(), [](const auto& item) { return !item.second->full && !item.second->partial; }); };
    const auto pan = cabinet.viewport.getViewPosition();
    // Component snapshots use the platform image type. Force both the scene
    // and the independent trace masks through the software rasterizer here.
    const auto snapshot = [&]
    {
        return cabinet.createComponentSnapshot(cabinet.getLocalBounds(), true, 1.f, juce::SoftwareImageType{});
    };
    const auto cold = snapshot();
    const auto before = snapshot();
    reset(); for (int i = 0; i < 20; ++i) cabinet.select("A");
    check("twenty repeated node selections keep all four warmed card caches clean", clean() && cabinet.selection() == "A");
    const auto repeatedA = snapshot();
    cabinet.select("B");
    check("a changed node selection dirties exactly the previous and next card", damage["A"]->full == 1 && damage["B"]->full == 1
        && damage["INPUT"]->full == 0 && damage["OUTPUT"]->full == 0
        && std::all_of(damage.begin(), damage.end(), [](const auto& item) { return item.second->partial == 0; }));
    check("node selection preserves camera connections and parameter state", cabinet.viewport.getViewPosition() == pan
        && cabinet.patchPanel.connections() == leads && cabinet.card("A")->state.gainDb == a.gainDb
        && cabinet.card("B")->state.gainDb == b.gainDb);
    const auto after = snapshot();
    const auto zoneA = cabinet.getLocalArea(cabinet.card("A"), cabinet.card("A")->getLocalBounds()).expanded(2);
    const auto zoneB = cabinet.getLocalArea(cabinet.card("B"), cabinet.card("B")->getLocalBounds()).expanded(2);
    const juce::Image::BitmapData left(before, juce::Image::BitmapData::readOnly), right(after, juce::Image::BitmapData::readOnly);
    // Replay only the cable trace with the new selection held fixed. This
    // separates real wire pixels from the face and navigator highlights.
    const auto identical = [](const juce::Image& first, const juce::Image& second)
    {
        if (!first.isValid() || first.getBounds() != second.getBounds() || first.getFormat() != second.getFormat()) return false;
        const juce::Image::BitmapData l(first, juce::Image::BitmapData::readOnly), r(second, juce::Image::BitmapData::readOnly);
        for (int y = 0; y < first.getHeight(); ++y)
            if (std::memcmp(l.getLinePointer(y), r.getLinePointer(y), size_t(first.getWidth() * l.pixelStride))) return false;
        return true;
    };
    check("repeating the selected node leaves the complete warm frame identical", identical(before, repeatedA));
    cabinet.patchPanel.setTracedMachine("A");
    const auto replay = snapshot();
    cabinet.patchPanel.setTracedMachine("B");
    const auto restored = snapshot();
    const bool realTrace = identical(after, restored);
    // Rasterise each changed trace on transparent pixels with the same JUCE
    // backend as the snapshots. A pixel centre can miss a partially covered
    // edge, and widening the stroke also changes its joins and end caps.
    const auto traceMask = [&](size_t index)
    {
        juce::Image mask(juce::Image::ARGB, after.getWidth(), after.getHeight(), true, juce::SoftwareImageType{});
        const auto& panel = cabinet.patchPanel;
        const auto& cable = leads[index];
        const auto& ports = panel.ports();
        const auto from = std::find_if(ports.begin(), ports.end(), [&](const auto& p)
            { return p.output && p.machine == cable.source && p.channel == cable.sourceChannel && p.port == 0; });
        const auto to = std::find_if(ports.begin(), ports.end(), [&](const auto& p)
            { return !p.output && p.machine == cable.destination && p.channel == cable.destinationChannel && p.port == cable.inputPort; });
        if (panel.getParentComponent() != &cabinet || from == ports.end() || to == ports.end()) return mask;
        const auto shape = panel.cableGeometry(index);
        juce::Graphics g(mask);
        if (panel.isTransformed()) g.addTransform(panel.getTransform());
        g.setOrigin(panel.getPosition());
        g.reduceClipRegion(panel.getLocalBounds());
        if (panel.excludeControls) panel.excludeControls(g);
        if (panel.excludeChassis) panel.excludeChassis(g);
        MonoPatchPanel::RailClipState rails;
        if (panel.clipCableAtRails)
        {
            const std::array<juce::Point<float>, 4> hull{shape.from, shape.controlFrom, shape.controlTo, shape.to};
            // The rail cutouts use the jack positions, before the plug drop.
            panel.clipCableAtRails(g, rails, *from, panel.socketHitPoint(size_t(from - ports.begin())),
                &*to, panel.socketHitPoint(size_t(to - ports.begin())),
                juce::Rectangle<float>::findAreaContainingPoints(hull.data(), int(hull.size())).expanded(24.f));
        }
        juce::Path path;
        path.startNewSubPath(shape.from);
        path.cubicTo(shape.controlFrom, shape.controlTo, shape.to);
        g.setColour(hifi::copper.withAlpha(.72f));
        g.strokePath(path, juce::PathStrokeType(1.7f));
        return mask;
    };
    const auto inputWire = traceMask(0), outputWire = traceMask(2); // A -> B stays highlighted.
    const juce::Image::BitmapData inputInk(inputWire, juce::Image::BitmapData::readOnly),
                                  outputInk(outputWire, juce::Image::BitmapData::readOnly);
    const auto* map = cabinet.findChildWithID("cabinet-node-map");
    const auto marker = [&](const SignalCabinet::Card& card)
    {
        // Only A and B are world machines. Project their actual bounds into
        // the two capped markers, never exempt the entire navigation bar.
        if (!map || !map->isVisible()) return juce::Rectangle<int>();
        const auto area = map->getBounds().toFloat().reduced(6.f, 4.f);
        const auto world = cabinet.card("A")->getBounds().getUnion(cabinet.card("B")->getBounds()).toFloat();
        const auto box = card.getBounds().toFloat();
        const float sx = area.getWidth() / world.getWidth(), sy = area.getHeight() / world.getHeight();
        const auto centre = juce::Point<float>(area.getX() + (box.getCentreX() - world.getX()) * sx,
                                               area.getY() + (box.getCentreY() - world.getY()) * sy);
        return juce::Rectangle<float>(juce::jlimit(3.f, 34.f, box.getWidth() * sx - 2.f),
                                     juce::jlimit(2.f, 13.f, box.getHeight() * sy - 1.f))
            .withCentre(centre).getSmallestIntegerContainer();
    };
    const auto mapA = marker(*cabinet.card("A")), mapB = marker(*cabinet.card("B"));
    const juce::Image::BitmapData bridge(replay, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData firstFrame(cold, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData back(restored, juce::Image::BitmapData::readOnly);
    int firstChanges = 0, largestStartupDelta = 0, replayChanges = 0;
    juce::Rectangle<int> replayDamage;
    juce::Rectangle<int> firstDamage;
    int changes = 0, outside = 0, unknown = 0, oldWire = 0, newWire = 0;
    int borderA = 0, borderB = 0, dotA = 0, dotB = 0;
    juce::Array<juce::var> unexplainedSamples;
    for (int y = 0; y < before.getHeight(); ++y) for (int x = 0; x < before.getWidth(); ++x)
    {
        const auto* l = left.getPixelPointer(x,y);
        const auto* r = right.getPixelPointer(x,y);
        const auto* middle = bridge.getPixelPointer(x,y);
        const auto bytes = size_t(left.pixelStride);
        if (std::memcmp(r, back.getPixelPointer(x,y), bytes))
        {
            ++replayChanges;
            replayDamage = replayDamage.getUnion({x,y,1,1});
        }
        const auto* first = firstFrame.getPixelPointer(x,y);
        if (std::memcmp(l, first, bytes))
        {
            ++firstChanges;
            firstDamage = firstDamage.getUnion({x,y,1,1});
            for (size_t channel = 0; channel < bytes; ++channel)
                largestStartupDelta = std::max(largestStartupDelta, std::abs(int(first[channel])-int(l[channel])));
        }
        if (std::memcmp(l, r, bytes))
        { ++changes; if (!zoneA.contains(x,y) && !zoneB.contains(x,y)) ++outside; }
        bool unexpectedFace = false, unexpectedTrace = false;
        if (std::memcmp(l, middle, bytes))
        {
            if (zoneA.contains(x,y) && !zoneA.reduced(9).contains(x,y)) ++borderA;
            else if (zoneB.contains(x,y) && !zoneB.reduced(9).contains(x,y)) ++borderB;
            else if (mapA.contains(x,y)) ++dotA;
            else if (mapB.contains(x,y)) ++dotB;
            else unexpectedFace = true;
        }
        if (std::memcmp(middle, r, bytes))
        {
            if (inputInk.getPixelColour(x,y).getAlpha() != 0) ++oldWire;
            else if (outputInk.getPixelColour(x,y).getAlpha() != 0) ++newWire;
            else unexpectedTrace = true;
        }
        if (unexpectedFace || unexpectedTrace)
        {
            ++unknown;
            if (unexplainedSamples.size() < 8)
            {
                auto* sample = new juce::DynamicObject;
                sample->setProperty("x", x); sample->setProperty("y", y);
                sample->setProperty("faceOrMap", unexpectedFace); sample->setProperty("trace", unexpectedTrace);
                sample->setProperty("from", left.getPixelColour(x, y).toString());
                sample->setProperty("between", bridge.getPixelColour(x, y).toString());
                sample->setProperty("to", right.getPixelColour(x, y).toString());
                unexplainedSamples.add(juce::var(sample));
            }
        }
    }
    check("software selection changes only both borders, both map markers and the two switched traces",
        cabinet.selection() == "B" && firstChanges == 0 && realTrace && changes > 0 && unknown == 0
        && borderA > 0 && borderB > 0 && dotA > 0 && dotB > 0 && oldWire > 0 && newWire > 0);
    auto* pixels = rows.getReference(rows.size()-1).getDynamicObject();
    pixels->setProperty("borderA", borderA); pixels->setProperty("borderB", borderB);
    pixels->setProperty("mapA", dotA); pixels->setProperty("mapB", dotB);
    pixels->setProperty("inputToA", oldWire); pixels->setProperty("bToOutput", newWire);
    pixels->setProperty("unexplainedPixels", unknown); pixels->setProperty("restoredTraceExact", realTrace);
    if (unknown) pixels->setProperty("unexplainedSamples", unexplainedSamples);
    pixels->setProperty("replayPixels", replayChanges);
    pixels->setProperty("replayBounds", replayDamage.toString());
    pixels->setProperty("firstFramePixels", firstChanges);
    pixels->setProperty("firstFrameBounds", firstDamage.toString());
    pixels->setProperty("firstFrameMaxDelta", largestStartupDelta);
    reset(); cabinet.select("B");
    check("reselecting the newly selected node also keeps its material cache warm", clean());
    cabinet.setMixerView(true, false); cabinet.select("OUTPUT");
    const auto outputFace = snapshot();
    const auto bankBefore = cabinet.viewport.getViewPosition();
    const auto rackBefore = cabinet.contextCameraState().rackScrollY;
    const bool outputReady = cabinet.isMixerView() && cabinet.selection() == "OUTPUT"
        && cabinet.selectedMixerChannel() == "OUTPUT" && cabinet.card("OUTPUT")->isVisible()
        && cabinet.card("OUTPUT")->face == SignalCabinet::Card::Face::output;
    reset();
    for (int i = 0; i < 20; ++i) cabinet.select("OUTPUT");
    const bool warmOutput = clean();
    const bool outputExact = identical(outputFace, snapshot());
    check("twenty selections of the current OUTPUT preserve all warm caches, pixels and routing",
        outputReady && warmOutput && cabinet.selection() == "OUTPUT" && cabinet.selectedMixerChannel() == "OUTPUT"
        && cabinet.viewport.getViewPosition() == bankBefore && cabinet.contextCameraState().rackScrollY == rackBefore
        && cabinet.patchPanel.connections() == leads && cabinet.card("OUTPUT")->state.gainDb == output.gainDb
        && outputExact);
    auto* repeatedOutput = rows.getReference(rows.size()-1).getDynamicObject();
    repeatedOutput->setProperty("cachesClean", warmOutput);
    repeatedOutput->setProperty("pixelsExact", outputExact);
    {
        SignalCabinet mixer; mixer.setSize(1080,640); mixer.setVisible(true);
        auto stereo=leads;
        for(const auto& cable:leads){auto right=cable;right.sourceChannel=right.destinationChannel=1;stereo.push_back(right);}
        mixer.configure({input,a,b,output},stereo,false,false);mixer.setMixerView(true,false);mixer.select("A");
        std::map<juce::String,Damage*> warmed;
        for(auto& c:mixer.cards){auto* spy=new Damage(*c);c->setCachedComponentImage(spy);warmed[c->state.id]=spy;}
        const auto original=mixer.createComponentSnapshot(mixer.getLocalBounds(),true,1.f);
        const auto bank=mixer.viewport.getViewPosition();
        check("Mixer repeat focus admits a real visible insert in the output rack",mixer.selection()=="A" && mixer.selectedMixerChannel()=="OUTPUT"
            && mixer.card("A")->isVisible() && mixer.card("A")->face==SignalCabinet::Card::Face::insert);
        for(auto& c:warmed)c.second->reset();
        for(int i=0;i<20;++i)mixer.select("A");
        int full=0,partial=0;for(const auto& c:warmed){full+=c.second->full;partial+=c.second->partial;}
        check("twenty repeated Mixer insert selections keep every warm material cache clean",full==0 && partial==0);
        rows.getReference(rows.size()-1).getDynamicObject()->setProperty("fullInvalidations",full);
        rows.getReference(rows.size()-1).getDynamicObject()->setProperty("partialInvalidations",partial);
        const auto repeated=mixer.createComponentSnapshot(mixer.getLocalBounds(),true,1.f);
        const juce::Image::BitmapData x(original,juce::Image::BitmapData::readOnly),y(repeated,juce::Image::BitmapData::readOnly);
        bool exact=true;for(int row=0;row<original.getHeight();++row)for(int col=0;col<original.getWidth();++col)
            exact &= std::memcmp(x.getPixelPointer(col,row),y.getPixelPointer(col,row),size_t(x.pixelStride))==0;
        check("repeated Mixer insert focus preserves exact software RGBA",exact);
        check("repeated Mixer insert focus preserves bank routes and parameters",mixer.viewport.getViewPosition()==bank
            && mixer.patchPanel.connections()==stereo && mixer.card("A")->state.gainDb==a.gainDb && mixer.card("B")->state.gainDb==b.gainDb);
        for(auto& c:warmed)c.second->reset();mixer.select("B");
        check("changing the Mixer insert still refreshes its actual selection",mixer.selection()=="B" && mixer.selectedMixerChannel()=="OUTPUT"
            && warmed["A"]->full>0 && warmed["B"]->full>0 && mixer.card("B")->isVisible());
        for(auto& c:warmed)c.second->reset();
        mixer.select("OUTPUT");
        const bool kept = mixer.selection()=="OUTPUT" && mixer.selectedMixerChannel()=="OUTPUT"
            && warmed["B"]->full>0 && warmed["OUTPUT"]->full==0 && warmed["INPUT"]->full==0;
        for(auto& c:warmed)c.second->reset();
        mixer.select("A");
        check("focusing the selected fader and its insert preserves the two fixed faceplates", kept
            && mixer.selection()=="A" && mixer.selectedMixerChannel()=="OUTPUT" && warmed["A"]->full>0
            && warmed["OUTPUT"]->full==0 && warmed["INPUT"]->full==0);
        for(auto& c:warmed)c.second->reset();
        mixer.select("INPUT");
        check("changing the actual channel still relights both affected faders",mixer.selectedMixerChannel()=="INPUT"
            && warmed["OUTPUT"]->full>0 && warmed["INPUT"]->full>0);
    }
    auto* result = new juce::DynamicObject; result->setProperty("count", rows.size()); result->setProperty("failed", failed);
    result->setProperty("checks", rows); result->setProperty("changedPixels", changes); result->setProperty("outsideSelectedCards", outside);
    result->setProperty("scope", "Actual SignalCabinet selection and public JUCE cache invalidation with software RGBA only; no native FPS, audio or human usability qualification.");
    juce::ignoreUnused(directory); return juce::var(result);
}
}
