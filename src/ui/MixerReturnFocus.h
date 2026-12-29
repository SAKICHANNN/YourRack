#pragma once
#include "SignalCabinet.h"

namespace aura
{
// The real console's nameplates share this physical identity band. In a
// collapsed drawer it outranks the lower fader travel and insert controls.
inline juce::Rectangle<int> mixerDrawerIdentityBounds(juce::Component& content, SignalCabinet& cabinet)
{
    if(!cabinet.isMixerView())return {};
    juce::Rectangle<int> bounds;
    for(const auto* id:{"INPUT","OUTPUT"})if(auto* card=cabinet.card(id);card && card->isVisible() && card->getWidth()>0)
    {
        const auto name=content.getLocalArea(card,card->deskNameBox()).expanded(0,6);
        bounds=bounds.isEmpty()?name:bounds.getUnion(name);
    }
    return bounds;
}
inline void revealMixerReturnMachine(SignalCabinet& cabinet, const juce::String& id)
{
    if (!cabinet.isMixerView()) return;
    const auto nearest=[](int start,int size,int view,int extent)
    { return size>extent || start<view ? start : start+size>view+extent ? start+size-extent : view; };
    juce::Component::SafePointer<SignalCabinet> safe(&cabinet);
    auto* owner=cabinet.card(cabinet.selectedMixerChannel());
    if (owner && owner->getParentComponent()==cabinet.viewport.getViewedComponent())
    {
        const auto box=owner->getBounds();const auto view=cabinet.viewport.getViewArea();
        cabinet.viewport.setViewPosition(nearest(box.getX(),box.getWidth(),view.getX(),view.getWidth()),view.getY());
    }
    if (!safe) return;
    auto* machine=safe->card(id);
    if (!machine || !machine->isVisible()) return;
    auto* rack=machine->findParentComponentOfClass<juce::Viewport>();
    if (!rack || rack==&safe->viewport || !safe->isParentOf(rack) || machine->getParentComponent()!=rack->getViewedComponent()) return;
    const auto box=machine->getBounds();const auto view=rack->getViewArea();
    rack->setViewPosition(view.getX(),nearest(box.getY(),box.getHeight(),view.getY(),view.getHeight()));
}
}
