#pragma once
#include "ui/MonoPatchPanel.h"

namespace aura
{
inline juce::var patchClipPaintChecks(const juce::File& directory)
{
    // Fixed physical geometry: no peer, input, audio or animation dispatch.
    MonoPatchPanel panel; panel.setSize(800,440);panel.setStereoBundling(true);
    std::vector<MonoPatchPanel::Socket> sockets{
        {"A","A",true,0,0,{60,70},true},{"A","A",true,1,0,{60,70},true},
        {"B","B",false,0,0,{740,70},true},{"B","B",false,1,0,{740,70},true},
        {"C","C",false,0,0,{250,310},true},{"C","C",false,1,0,{250,310},true},
        {"D","D",true,0,0,{480,310},true},{"D","D",true,1,0,{480,310},true},
        {"E","E",false,0,0,{700,310},true},{"E","E",false,1,0,{700,310},true},
        {"OFF","Offscreen",true,0,0,{2400,2300},true}
    };
    const std::vector<MonoPatchPanel::Cable> cables{
        {"A","B",0,0,0},{"A","B",1,1,0},{"A","C",0,0,0},{"A","C",1,1,0},
        {"D","E",0,1,0}
    };
    panel.configure(sockets,cables);panel.setCableDropLimit(100);
    const auto geometry=panel.cableGeometry(0);
    const auto middle=(geometry.from+geometry.controlFrom*3.f+geometry.controlTo*3.f+geometry.to)*.125f;
    const auto mono=panel.cableGeometry(4);
    const auto monoMiddle=(mono.from+mono.controlFrom*3.f+mono.controlTo*3.f+mono.to)*.125f;
    const auto point=panel.socketHitPoint(0);
    struct Region { const char* name;juce::Rectangle<int> bounds;bool positive; };
    const std::array<Region,7> regions{{
        {"whole",panel.getLocalBounds(),true},
        {"curve-with-both-ends-outside",juce::Rectangle<int>(30,20).withCentre(middle.toInt()),true},
        {"socket-legend-edge",{int(point.x)-9,int(point.y)-21,18,14},true},
        {"mult-adapter-edge",{int(point.x)-13,int(point.y)+22,26,12},true},
        {"mono-label-edge",juce::Rectangle<int>(16,14).withCentre(monoMiddle.toInt().translated(15,0)),true},
        {"empty-outside",{760,380,24,24},false},
        {"empty-inside-coarse-cable-hull",{90,140,12,12},false}
    }};
    juce::Array<juce::var> checks,samples;int failed=0;
    const auto check=[&](const char* name,bool passed)
    {
        auto* row=new juce::DynamicObject;row->setProperty("name",name);row->setProperty("passed",passed);
        checks.add(juce::var(row));failed+=!passed;
    };
    check("curve clip contains its real middle while both endpoints remain outside",regions[1].bounds.toFloat().contains(middle)
        && !regions[1].bounds.toFloat().contains(geometry.from) && !regions[1].bounds.toFloat().contains(geometry.to));
    bool images=true,content=true;
    directory.createDirectory();
    for(const float scale:{.5f,1.f,1.5f}) for(size_t index=0;index<regions.size();++index)
    {
        const auto& region=regions[index];
        juce::Image image(juce::Image::ARGB,juce::roundToInt(panel.getWidth()*scale),juce::roundToInt(panel.getHeight()*scale),true);
        { juce::Graphics g(image);g.addTransform(juce::AffineTransform::scale(scale));g.reduceClipRegion(region.bounds);
          panel.paintEntireComponent(g,true); }
        size_t lit=0;const juce::Image::BitmapData pixels(image,juce::Image::BitmapData::readOnly);
        for(int y=0;y<image.getHeight();++y)for(int x=0;x<image.getWidth();++x)lit+=pixels.getPixelColour(x,y).getAlpha()!=0;
        content &= (lit>0)==region.positive;
        const auto fileName="patch-clip-"+juce::String(juce::roundToInt(scale*100))+"-"+juce::String(index)+".png";
        auto output=directory.getChildFile(fileName).createOutputStream();juce::PNGImageFormat png;
        images &= output && png.writeImageToStream(image,*output);
        auto* row=new juce::DynamicObject;row->setProperty("name",region.name);row->setProperty("file",fileName);
        row->setProperty("scale",scale);row->setProperty("litPixels",juce::int64(lit));row->setProperty("expectedContent",region.positive);
        samples.add(juce::var(row));
    }
    check("all fixed whole and edge clip images are written",images);
    check("boundary clips retain actual visible content and the outside clip remains empty",content);
    bool unchanged=panel.connections()==cables && panel.ports().size()==sockets.size();
    for(size_t i=0;i<sockets.size() && unchanged;++i) unchanged &= panel.ports()[i].point==sockets[i].point;
    check("painting preserves real cables sockets and source pickup",unchanged && panel.hitTest(int(point.x),int(point.y)));
    int occlusionChecks = 0;
    panel.permitsHit = [&](juce::Point<float>) { ++occlusionChecks; return false; };
    check("empty canvas skips chassis hit testing while a nearby covered jack is rejected",
        !panel.hasSocketAt({760.f, 380.f}) && occlusionChecks == 0
        && !panel.hasSocketAt(point) && occlusionChecks == 1);
    panel.permitsHit = nullptr;
    const auto paintLayer = [&]
    {
        juce::Image image(juce::Image::ARGB, 800, 440, true, juce::SoftwareImageType{});
        juce::Graphics g(image);
        panel.paint(g);
        return image;
    };
    const auto beforeLayer = paintLayer();
    panel.setNavigationPaintMode(true);
    const auto movingLayer = paintLayer();
    panel.setNavigationPaintMode(false);
    const auto settledLayer = paintLayer();
    juce::Rectangle<int> coverageDifference; int coveragePixels = 0;
    bool settledExact = true, movedDetailChanged = false, cordDetailChanged = false, cordCoverageExact = true;
    for (int y = 0; y < panel.getHeight(); ++y)
        for (int x = 0; x < panel.getWidth(); ++x)
        {
            const auto original = beforeLayer.getPixelAt(x, y);
            settledExact &= original == settledLayer.getPixelAt(x, y);
            const auto moving = movingLayer.getPixelAt(x, y);
            if (original == moving) continue;
            movedDetailChanged = true;
            bool insideJack = false;
            for (size_t i = 0; i < panel.ports().size(); ++i)
                insideJack |= panel.socketHitPoint(i).getDistanceFrom({float(x), float(y)}) <= 9.f;
            if (!insideJack)
            {
                cordDetailChanged = true;
                if (original.getAlpha() != moving.getAlpha())
                {
                    cordCoverageExact = false;
                    ++coveragePixels;
                    coverageDifference = coverageDifference.getUnion({x, y, 1, 1});
                }
            }
        }
    check("navigation lightens jack and cord detail while preserving cord coverage and exact stationary ink",
        movedDetailChanged && cordDetailChanged && cordCoverageExact && settledExact && panel.connections() == cables
        && panel.hitTest(int(point.x), int(point.y)));
    auto* motion = checks.getReference(checks.size() - 1).getDynamicObject();
    motion->setProperty("coverageDifferencePixels", coveragePixels);
    motion->setProperty("coverageDifferenceBounds", coverageDifference.toString());
    motion->setProperty("settledExact", settledExact);
    motion->setProperty("cordDetailChanged", cordDetailChanged);
    panel.setMovingChassis("A");
    const auto localMovingLayer = paintLayer();
    panel.setMovingChassis({});
    const auto localSettledLayer = paintLayer();
    bool attachedChanged = false, unrelatedExact = true, localSettledExact = true;
    for (int y = 0; y < panel.getHeight(); ++y)
        for (int x = 0; x < panel.getWidth(); ++x)
        {
            const auto original = beforeLayer.getPixelAt(x, y);
            localSettledExact &= localSettledLayer.getPixelAt(x, y) == original;
            if (x >= 440 && y >= 280) unrelatedExact &= localMovingLayer.getPixelAt(x, y) == original;
            else attachedChanged |= localMovingLayer.getPixelAt(x, y) != original;
        }
    check("one moving chassis retains unrelated cable detail and restores attached detail on release",
        attachedChanged && unrelatedExact && localSettledExact && panel.connections() == cables);
    int presentationChanges = 0;
    panel.onPresentationStateChange = [&] { ++presentationChanges; };
    const auto move = [&](juce::Point<float> position)
    {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position, {},
            0, 0, 0, 0, 0, &panel, &panel, now, position, now, 1, false);
    };
    panel.mouseMove(move(point));
    const auto outputHover = paintLayer();
    panel.mouseExit(move(point));
    panel.mouseExit(move(point));
    const auto clearedHover = paintLayer();
    const auto cableMidpoint = middle.toInt();
    check("output hover highlights the attached cable and exits without reprojecting sockets",
        presentationChanges == 0
        && beforeLayer.getPixelAt(cableMidpoint.x, cableMidpoint.y) != outputHover.getPixelAt(cableMidpoint.x, cableMidpoint.y)
        && beforeLayer.getPixelAt(cableMidpoint.x, cableMidpoint.y) == clearedHover.getPixelAt(cableMidpoint.x, cableMidpoint.y));
    const auto inputPoint = panel.socketHitPoint(2);
    panel.mouseMove(move(inputPoint));
    panel.mouseExit(move(inputPoint));
    check("input hover still notifies folded port presentation on enter and exit", presentationChanges == 2);
    panel.onPresentationStateChange = {};
    if (auto output = directory.getChildFile("patch-navigation-jacks.png").createOutputStream())
        juce::PNGImageFormat().writeImageToStream(movingLayer, *output);
    const auto face = juce::Rectangle<int>(34, 24).withCentre(middle.toInt());
    panel.excludeControls = [&](juce::Graphics& g) { g.excludeClipRegion(face); };
    const auto behindFace = paintLayer();
    bool faceClear = true, plugExact = true, faceHadWire = false, plugPresent = false;
    for (int y = face.getY(); y < face.getBottom(); ++y)
        for (int x = face.getX(); x < face.getRight(); ++x)
        {
            faceHadWire |= beforeLayer.getPixelAt(x, y).getAlpha() != 0;
            faceClear &= behindFace.getPixelAt(x, y).getAlpha() == 0;
        }
    for (int y = int(point.y) - 8; y <= int(point.y) + 8; ++y)
        for (int x = int(point.x) - 8; x <= int(point.x) + 8; ++x)
        {
            plugPresent |= beforeLayer.getPixelAt(x, y).getAlpha() != 0;
            plugExact &= beforeLayer.getPixelAt(x, y) == behindFace.getPixelAt(x, y);
        }
    check("seated cable body passes behind the chassis while plug ink and hit target remain exact",
          faceHadWire && faceClear && plugPresent && plugExact && panel.hitTest(int(point.x), int(point.y)));
    panel.excludeControls = nullptr;
    // Explicit diagnostic: public pointer admission, with no image allocations
    // for large cabinets. Keep results for exact old/new semantic comparison.
    juce::Array<juce::var> hitTraces;
    MonoPatchPanel probe;probe.setSize(1600,1600);probe.setStereoBundling(true);
    const auto trace=[&](const juce::String& name,const std::vector<juce::Point<int>>& points)
    {
        const auto start=juce::Time::getHighResolutionTicks();juce::String hits;
        for(const auto point:points) hits+=probe.hitTest(point.x,point.y) ? '1' : '0';
        auto* row=new juce::DynamicObject;row->setProperty("name",name);row->setProperty("queries",int(points.size()));
        row->setProperty("hits",hits);row->setProperty("wallMs",juce::Time::highResolutionTicksToSeconds(
            juce::Time::getHighResolutionTicks()-start)*1000.);hitTraces.add(juce::var(row));
    };
    for(const bool explicitCells:{false,true}) for(const float scale:{.5f,1.f,2.f})
    {
        auto ports=sockets;
        if(explicitCells)
        {
            for(auto& socket:ports)socket.hitBounds={socket.point.x-10,socket.point.y-8,20,34};
            // A legal explicit cell can be displaced from its nearest centre.
            ports[0].hitBounds={35,55,20,20};ports[1].visible=false;
        }
        probe.configure(ports,cables);probe.setViewScale(scale);
        std::vector<juce::Point<int>> points;
        for(const auto& socket:ports)for(const int x:{-30,-28,-14,-13,0,13,14,28,30})
            for(const int y:{-30,-14,0,9,14,22,23,37})points.push_back(socket.point.toInt().translated(x,y));
        for(int y=54;y<=76;++y)for(int x=34;x<=56;++x)points.push_back({x,y});
        trace((explicitCells ? "explicit-" : "implicit-")+juce::String(scale),points);
    }
    for(const int machines:{72,256})
    {
        std::vector<MonoPatchPanel::Socket> ports;std::vector<MonoPatchPanel::Cable> leads;
        std::vector<juce::Point<int>> points;
        for(int i=0;i<machines;++i)
        {
            const auto id="M"+juce::String(i);const juce::Point<float> position{float((i%16)*80+40),float((i/16)*80+40)};
            for(int channel=0;channel<2;++channel)
            {
                ports.push_back({id,id,false,channel,0,position,true});
                ports.push_back({id,id,true,channel,0,position.translated(24,28),true});
                if(i)leads.push_back({"M"+juce::String(i-1),id,channel,channel,0});
            }
        }
        probe.configure(ports,leads);probe.setViewScale(1.f);
        for(int query=0;query<128;++query)
        {
            const int i=query%machines;const juce::Point<int> position{(i%16)*80+40,(i/16)*80+40};
            points.push_back(position.translated(0,20));points.push_back(position.translated(60,58));
        }
        trace("chain-"+juce::String(machines),points);
        check(machines==72 ? "large72 chain hit observation preserves original ports and routes"
                           : "large256 chain hit observation preserves original ports and routes",
            probe.ports().size()==ports.size() && probe.connections()==leads
            && !probe.hitTest(40,60) && probe.hitTest(120,60));
    }
    // Inspect the actual target identity passed into validation. Rejection is
    // intentional here: the pointer query must not queue an adoption callback.
    probe.setStereoBundling(false);probe.setViewScale(1.f);
    for(const bool explicitCell:{false,true})
    {
        std::vector<MonoPatchPanel::Socket> tied{{"A","OUT",true,0,0,{80,80},true},
            {"FIRST","FIRST",false,0,0,{300,100},true},{"SECOND","SECOND",false,0,0,{300,100},true}};
        if(explicitCell) { tied[1].hitBounds={500,500,20,20};tied[2].hitBounds=tied[1].hitBounds; }
        probe.configure(tied,{});std::vector<MonoPatchPanel::Cable> proposed;
        probe.validate=[&](const auto& next) { proposed=next;return juce::String("fixture stops adoption"); };
        probe.begin(0);probe.drag(explicitCell ? juce::Point<float>(510,510) : juce::Point<float>(300,100));
        check(explicitCell ? "displaced overlapping target cells preserve the first original machine identity"
                           : "equal-distance target sockets preserve the first original machine identity",
            proposed==std::vector<MonoPatchPanel::Cable>{{"A","FIRST",0,0,0}} && probe.connections().empty());
        probe.cancel();probe.validate={};
    }
    auto* result=new juce::DynamicObject;result->setProperty("checks",checks);result->setProperty("count",checks.size());
    result->setProperty("failed",failed);result->setProperty("samples",samples);
    result->setProperty("hitTraces",hitTraces);
    result->setProperty("scope","Fixed transparent physical patch component and three software scales, eighteen whole/edge clips; unchanged source and target geometry, no OS input, native frame pacing or audio. Compare same named PNG pixels before and after the sole culling change.");
    return juce::var(result);
}
}
