#pragma once
#include "ControlLevelMeter.h"
#include "HifiLookAndFeel.h"
#include <functional>

namespace aura::hifi
{
// Keep the illuminated area and its damage calculation on the same scale.
// A segment is 4.8 px long with a 4 px glow. Five logical pixels around
// its centre also leave room for antialiasing at fractional display scales.
struct RotaryLights
{
    juce::Point<float> centre;
    float radius;
    juce::Slider::RotaryParameters angles;
    float angle(int i) const
    {
        const float t = (float(i) + .5f) / float(MeteredSlider::meterSegmentCount);
        return angles.startAngleRadians + t * (angles.endAngleRadians - angles.startAngleRadians);
    }
    juce::Point<float> point(float a, float r) const
    {
        return {centre.x + std::sin(a) * r, centre.y - std::cos(a) * r};
    }
    juce::Point<float> presence() const
    {
        const float gap = juce::MathConstants<float>::twoPi - (angles.endAngleRadians - angles.startAngleRadians);
        const float a = angles.startAngleRadians - juce::jmin(7.f / radius, .5f * gap);
        return point(a, gap * radius >= 10.f ? radius : juce::jmax(0.f, radius - 6.f));
    }
    static juce::Rectangle<float> extent(juce::Point<float> p)
    {
        return {p.x - 5.f, p.y - 5.f, 10.f, 10.f};
    }
    static juce::Rectangle<int> damage(juce::Rectangle<int> area, juce::Slider::RotaryParameters params,
                                       MeteredSlider::SegmentLights old, MeteredSlider::SegmentLights next)
    {
        if (area.isEmpty() || old.available != next.available) return area;
        const auto box = area.toFloat();
        const RotaryLights ring{box.getCentre(), juce::jmin(box.getWidth(), box.getHeight()) * .445f, params};
        juce::Rectangle<float> changed;
        if (old.subscale != next.subscale) changed = extent(ring.presence());
        for (int i = 0; i < MeteredSlider::meterSegmentCount; ++i)
            if ((i < old.lit) != (i < next.lit) || (i == old.held) != (i == next.held)
                || (i == MeteredSlider::meterSegmentCount - 1 && old.over != next.over))
                changed = changed.getUnion(extent(ring.point(ring.angle(i), ring.radius)));
        return changed.isEmpty() ? area : area.getIntersection(changed.getSmallestIntegerContainer());
    }
};

// Dynamic light only. The slider caches its original physical face separately.
inline void paintSignalMeter(juce::Graphics& g, MeteredSlider& slider)
{
    const auto box = slider.getLookAndFeel().getSliderLayout(slider).sliderBounds.toFloat();
    if (box.isEmpty()) return;
    const auto lights = slider.segmentLights();
    constexpr int segments = MeteredSlider::meterSegmentCount;
    juce::Graphics::ScopedSaveState saved(g);
    const bool rotary = slider.isRotary();
    const bool vertical = slider.isVertical();
    const auto params = slider.getRotaryParameters();
    const auto centre = box.getCentre();
    const float radius = juce::jmin(box.getWidth(),box.getHeight()) * .445f;
    const RotaryLights ring{centre, radius, params};
    const auto clip = g.getClipBounds().toFloat();
    const bool partial = rotary && !clip.contains(box);
    if (!rotary)
    {
        const float thumb = float(slider.getPositionOfValue(slider.getValue()));
        g.excludeClipRegion(vertical ? juce::Rectangle<int>(int(box.getCentreX()-21),int(thumb-12),42,24)
            : juce::Rectangle<int>(int(thumb-8),int(box.getCentreY()-9),16,18));
    }
    // A separate presence light, never a tick on the calibrated scale.
    // Keep linear lights inside the existing 10/8 px strips and thumb mask.
    if (lights.subscale)
    {
        g.setColour(subscaleInk());
        if (rotary)
        {
            const auto p = ring.presence();
            const float x = p.x, y = p.y;
            g.fillEllipse(x - 1.8f, y - 1.8f, 3.6f, 3.6f);
            g.setColour(subscaleInk().withAlpha(.2f));
            g.fillEllipse(x - 3.f, y - 3.f, 6.f, 6.f);
        }
        else if (vertical)
            g.fillRoundedRectangle(std::floor(centre.x) - 4.8f, box.getBottom() - 6.f, 1.8f, 5.f, .9f);
        else
            g.fillRoundedRectangle(box.getX() + 1.f, std::floor(centre.y) - 3.9f, 5.f, 1.6f, .8f);
    }
    for (int i=0;i<segments;++i)
    {
        if (partial && !clip.intersects(RotaryLights::extent(ring.point(ring.angle(i), radius)))) continue;
        const float db = -60.f + (float(i)+1.f)*60.f/float(segments);
        const bool lit = i < lights.lit;
        const bool held = i == lights.held;
        const bool over = i == segments - 1 && lights.over;
        const auto tint = signalLevelColour(over ? 1.f : db).withAlpha(lit ? .95f : held ? .8f : lights.available ? .12f : .035f);
        g.setColour(tint);
        const float t=(float(i)+.5f)/float(segments);
        if (rotary)
        {
            const float angle=ring.angle(i);
            const auto point=[&](float r) { return ring.point(angle, r); };
            if(lit || held) { g.setColour(tint.withAlpha(.16f));g.drawLine({point(radius-2.4f),point(radius+2.4f)},4.f);g.setColour(tint); }
            g.drawLine({point(radius-1.5f),point(radius+1.5f)},juce::jlimit(1.f,2.5f,radius*.035f));
        }
        else if(vertical)
        {
            const float y=box.getBottom()-t*box.getHeight();
            g.fillRoundedRectangle(box.getCentreX()-2.5f,y-box.getHeight()/float(segments)*.32f,5.f,juce::jmax(1.f,box.getHeight()/float(segments)*.64f),.6f);
        }
        else
        {
            const float x=box.getX()+t*box.getWidth();
            g.fillRoundedRectangle(x-box.getWidth()/float(segments)*.32f,box.getCentreY()-2.1f,juce::jmax(1.f,box.getWidth()/float(segments)*.64f),4.2f,.6f);
        }
    }
}
inline void installSignalMeter(MeteredSlider& slider)
{
    slider.getProperties().set("auraSignalMeter",true);
    slider.setMeterPainter(paintSignalMeter, true, RotaryLights::damage);
}
// Called only by an editor owner while the captured Slot is guaranteed alive.
inline void bindSignalMeters(juce::Component& root, const MeteredSlider::SignalSource& reader)
{
    if(auto* slider=dynamic_cast<MeteredSlider*>(&root);slider && bool(slider->getProperties()["auraSignalMeter"])
        && !bool(slider->getProperties()["auraLocalSignalMeter"]))
        slider->setSignalSource(reader);
    for(auto* child:root.getChildren()) bindSignalMeters(*child,reader);
}
}
