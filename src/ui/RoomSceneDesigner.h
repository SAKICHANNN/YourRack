#pragma once
#include "HifiLookAndFeel.h"
#include "ParameterText.h"
#include "audio/SpatialIr.h"
#include <algorithm>
#include <array>

namespace aura
{
// Arrow keys nudge from the current value; there is no grid, so recalled geometry is never snapped.
class RoomSceneKnob final : public juce::Slider
{
public:
    double step=.01;
    bool keyPressed(const juce::KeyPress& key) override
    {
        const auto code=key.getKeyCode();
        const int direction=code==juce::KeyPress::upKey||code==juce::KeyPress::rightKey?1
            :code==juce::KeyPress::downKey||code==juce::KeyPress::leftKey?-1:0;
        if(direction==0) return juce::Slider::keyPressed(key);
        setValue(juce::jlimit(getMinimum(),getMaximum(),getValue()+direction*step*(key.getModifiers().isShiftDown()?10:1)),juce::sendNotificationSync);
        return true;
    }
};

// Drawer-mounted authoring panel. Controls describe a candidate; none touch a live DSP.
class RoomSceneDesigner final : public juce::Component
{
public:
    std::function<void(RoomSceneConfig)> onApply;
    std::function<void()> onCancel;
    explicit RoomSceneDesigner(const RoomSceneConfig& initial={}, bool recalled=false)
    {
        setLookAndFeel(&theme); setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        const double low[]{3,3,1,.8,0,0}, high[]{10,12,4,3,100,30}, defaults[]{4.5,6,2,1.8,60,12};
        const double values[]{initial.widthMetres,initial.depthMetres,initial.listenerDistanceMetres,
            initial.speakerSpacingMetres,initial.wallAbsorption*100,initial.reflectionAmount*100};
        original=initial;
        restored=recalled;
        const char* ids[]{"roomWidth","roomDepth","roomDistance","roomSpacing","roomAbsorption","roomReflections"};
        const char* titles[]{"ROOM WIDTH","ROOM DEPTH","SEAT DISTANCE","SPEAKER SPACING","ABSORPTION","REFLECTIONS"};
        for (size_t n=0;n<knobs.size();++n)
        {
            auto& knob=knobs[n]; knob.setComponentID(ids[n]); knob.setTitle(titles[n]);
            knob.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
            // One text box size for every tier: resizing never rebuilds the value editor.
            knob.setTextBoxStyle(juce::Slider::TextBoxBelow,false,textWidth,textHeight);
            // Continuous values preserve valid non-grid geometry on edit recall.
            knob.setRange(low[n],high[n],0); knob.setNumDecimalPlacesToDisplay(n<4?3:2);
            knob.setValue(values[n],juce::dontSendNotification);
            const juce::String unit = n < 4 ? "m" : "%";
            knob.setTextValueSuffix(" " + unit); configureControlInteraction(knob,defaults[n]);
            knob.valueFromTextFunction = [this, n, unit](const juce::String& text)
            {
                const auto& control = knobs[n];
                return parseControlText(text, unit, control.getMinimum(), control.getMaximum()).value_or(control.getValue());
            };
            knob.step=n<4?.01:.5; knob.setWantsKeyboardFocus(true); knob.setExplicitFocusOrder(int(n)+1);
            knob.onValueChange=[this,n] { if(!geometryEditing) endGeometryDrag(); changed[n]=true; failure.clear(); refresh(n < 4); }; addAndMakeVisible(knob);
        }
        knobs[4].setTooltip(juce::String::fromUTF8("墙面吸收的能量比例；100% 时去除一次墙面反射。"));
        knobs[5].setTooltip(juce::String::fromUTF8("额外的艺术化反射比例，与墙面吸声分开。"));
        apply.setComponentID("roomApply"); apply.setTitle("Embed designed room response"); apply.setExplicitFocusOrder(7);
        cancel.setComponentID("roomCancel"); cancel.setTitle("Cancel room design"); cancel.setExplicitFocusOrder(8);
        apply.onClick = [this]
        {
            if (applying || !onApply || !commitNativeControlText(*this) || !apply.isEnabled()) return;
            const auto candidate = configuration();
            applying = true;
            refresh();
            onApply(candidate);
        };
        cancel.onClick=[this] { if (onCancel) onCancel(); };
        addAndMakeVisible(apply); addAndMakeVisible(cancel);
        feedback.setComponentID("roomFeedback"); feedback.setFont(juce::Font(juce::FontOptions(12)));
        feedback.setJustificationType(juce::Justification::topLeft); feedback.setMinimumHorizontalScale(1.0f);
        addAndMakeVisible(feedback);
        addAndMakeVisible(geometry);
        setSize(1004,336); refresh();
    }
    ~RoomSceneDesigner() override { setLookAndFeel(nullptr); }
    RoomSceneConfig configuration() const
    {
        return {changed[0]?knobs[0].getValue():original.widthMetres,changed[1]?knobs[1].getValue():original.depthMetres,
            changed[2]?knobs[2].getValue():original.listenerDistanceMetres,changed[3]?knobs[3].getValue():original.speakerSpacingMetres,
            changed[4]?knobs[4].getValue()/100:original.wallAbsorption,changed[5]?knobs[5].getValue()/100:original.reflectionAmount};
    }
    // Keeps the draft open with the user's values; the caller leaves the graph untouched.
    void showFailure(const juce::String& text) { applying=false; failure=text; refresh(); }
    bool isApplying() const noexcept { return applying; }
    void focusFirstControl() { knobs[0].grabKeyboardFocus(); }
    void resized() override
    {
        endGeometryDrag();
        auto r=getLocalBounds().reduced(12,8);
        compact=r.getHeight()<216;
        header=r.removeFromTop(compact?16:24); r.removeFromTop(compact?4:8);
        if(compact)
        {
            auto controls=r.removeFromRight(148); r.removeFromRight(10);
            apply.setBounds(controls.removeFromTop(28)); controls.removeFromTop(6);
            cancel.setBounds(controls.removeFromTop(26)); controls.removeFromTop(4);
            feedback.setBounds(controls);
            // Keep six fixed value boxes readable in a narrow compact drawer.
            plan={};
            if(r.getWidth()>=630) { plan=r.removeFromLeft(juce::jmin(260,r.getWidth()-490)); r.removeFromLeft(10); }
        }
        else
        {
            auto footer=r.removeFromBottom(32); r.removeFromBottom(8);
            apply.setBounds(footer.removeFromRight(160)); footer.removeFromRight(8);
            cancel.setBounds(footer.removeFromRight(100)); footer.removeFromRight(12);
            feedback.setBounds(footer);
            plan=r.removeFromLeft(juce::jlimit(220,480,r.getHeight()*8/5)); r.removeFromLeft(14);
        }
        geometry.setBounds(plan); geometry.setVisible(!plan.isEmpty());
        layoutKnobs(r);
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base); hifi::chassis(g,getLocalBounds().reduced(2));
        auto top=header;
        hifi::label(g,"ROOM ATELIER",top.removeFromLeft(compact?118:150),compact?13.f:17.f,hifi::accent);
        hifi::label(g,juce::String::fromUTF8(top.getWidth()>560
            ?"合成二维早期反射：两只虚拟点声源 + 四面一次墙反射 · 非实测音箱 / 非 HRTF · 无混响尾"
            :"合成二维早期反射 · 非实测音箱 / 非 HRTF"),top,compact?10.f:11.f,hifi::muted);
        const char* names[]{"房间宽度","房间深度","听位距离","音箱间距","墙面吸声","反射强度"};
        g.setFont(juce::Font(juce::FontOptions(11)));
        for(size_t n=0;n<knobs.size();++n)
        {
            g.setColour(hifi::accent);
            g.drawFittedText(juce::String::fromUTF8(names[n]),engravings[n],juce::Justification::centred,1);
            if(knobs[n].hasKeyboardFocus(true))
            {
                g.setColour(hifi::copper.withAlpha(.8f));
                g.drawRoundedRectangle(engravings[n].getUnion(knobs[n].getBounds()).expanded(3).toFloat(),4,1.5f);
            }
        }
    }
    void focusOfChildComponentChanged(FocusChangeType) override { repaint(); }
    void visibilityChanged() override { if(!isVisible()) endGeometryDrag(); }
    void enablementChanged() override { if(!isEnabled()) endGeometryDrag(); }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if(key.getKeyCode()!=juce::KeyPress::escapeKey) return false;
        if(onCancel) onCancel();
        return true;
    }
private:
    enum class PlanTarget { none, seat, left, right };
    class GeometrySurface final : public juce::Component, public juce::SettableTooltipClient
    {
    public:
        explicit GeometrySurface(RoomSceneDesigner& parent):owner(parent)
        {
            setComponentID("roomPlan"); setWantsKeyboardFocus(true); setExplicitFocusOrder(9);
            setTitle(juce::String::fromUTF8("房间听位与音箱摆位"));
            setTooltip(juce::String::fromUTF8("拖听位前后移动，拖音箱调整左右间距。Shift细调；S/L/R选择听位/左/右音箱，方向键移动。只修改草稿，嵌入后才采用。"));
        }
        void paint(juce::Graphics& g) override
        { g.addTransform(juce::AffineTransform::translation(float(-getX()),float(-getY()))); owner.paintPlan(g,owner.configuration()); }
        void mouseMove(const juce::MouseEvent& e) override
        { owner.setPlanHover(owner.targetAt(e.getEventRelativeTo(&owner).position)); }
        void mouseExit(const juce::MouseEvent&) override
        { owner.setPlanHover(PlanTarget::none); }
        void mouseDown(const juce::MouseEvent& e) override { owner.beginGeometryDrag(e.getEventRelativeTo(&owner)); }
        void mouseDrag(const juce::MouseEvent& e) override { owner.moveGeometry(e.getEventRelativeTo(&owner)); }
        void mouseUp(const juce::MouseEvent&) override { owner.endGeometryDrag(); }
        bool keyPressed(const juce::KeyPress& k) override { return owner.geometryKey(k); }
        void focusGained(FocusChangeType) override { repaint(); }
        void focusLost(FocusChangeType) override { owner.endGeometryDrag(); repaint(); }
        void visibilityChanged() override { if(!isVisible()) owner.endGeometryDrag(); }
        void enablementChanged() override { if(!isEnabled()) owner.endGeometryDrag(); }
    private:
        RoomSceneDesigner& owner;
    };
    struct PlanGeometry
    {
        float scale=0, box=0, dot=0;
        juce::Rectangle<float> room;
        juce::Rectangle<int> readout;
        juce::Point<float> seat;
        std::array<juce::Point<float>,2> speakers;
    };
    static constexpr int textWidth=72, textHeight=18, labelHeight=14;
    hifi::LookAndFeel theme;
    GeometrySurface geometry{*this};
    std::array<RoomSceneKnob,6> knobs;
    std::array<juce::Rectangle<int>,6> engravings;
    juce::Rectangle<int> header, plan;
    juce::TextButton apply{juce::String::fromUTF8("嵌入房间响应")},cancel{juce::String::fromUTF8("取消")};
    juce::Label feedback;
    juce::String failure;
    bool restored=false, inside=true, compact=false, applying=false;
    RoomSceneConfig original;
    std::array<bool,6> changed{};
    PlanTarget selected=PlanTarget::seat, hover=PlanTarget::none, dragging=PlanTarget::none;
    juce::Point<float> dragAnchor;
    double dragValue=0;
    float dragScale=0;
    bool dragFine=false, geometryEditing=false;
    static juce::Colour warning() { return juce::Colour(0xffeaa18d); }
    // Top-down cabinet: rear (wood) toward the top wall, grille baffle toward the seat below.
    // Painted strictly inside the existing box x 1.25*box footprint; shadow offset is 1.5px.
    static void paintCabinet(juce::Graphics& g,juce::Point<float> p,float box,bool valid)
    {
        const juce::Rectangle<float> r(p.x-box/2,p.y-box*.625f,box,box*1.25f);
        const float corner=box*.2f;
        const auto wood=valid?juce::Colour(0xff8c6a47):warning();
        const auto brass=juce::Colour(0xffc9a46a);
        g.setColour(juce::Colours::black.withAlpha(.35f)); g.fillRoundedRectangle(r.translated(1.5f,1.5f),corner);
        g.setGradientFill(juce::ColourGradient(wood.brighter(.2f),r.getX(),r.getY(),wood.darker(.45f),r.getRight(),r.getBottom(),false));
        g.fillRoundedRectangle(r,corner);
        const float inset=std::max(1.f,box*.12f);
        const bool detail=box>=10;
        auto front=r.reduced(inset); front=front.withTop(r.getY()+r.getHeight()*(detail?.3f:.45f));
        g.setColour(hifi::base.withAlpha(.82f)); g.fillRoundedRectangle(front,std::max(1.f,corner*.6f));
        if(detail)
        {
            const float d=std::min(front.getWidth()*.78f,front.getHeight()*.62f);
            const juce::Rectangle<float> woofer(front.getCentreX()-d/2,front.getY()+front.getHeight()*.62f-d/2,d,d);
            g.setColour(juce::Colour(0xff171b1c)); g.fillEllipse(woofer);
            g.setColour(brass.withAlpha(.75f)); g.drawEllipse(woofer,1.f);
            if(box>=13)
            {
                const float t=box*.16f;
                g.setColour(brass.withAlpha(.8f)); g.fillEllipse(front.getCentreX()-t/2,front.getY()+front.getHeight()*.2f-t/2,t,t);
            }
            g.setColour(juce::Colours::white.withAlpha(.22f));
            g.drawLine(r.getX()+corner,r.getY()+.75f,r.getRight()-corner,r.getY()+.75f,1.f);
        }
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.drawRoundedRectangle(r.reduced(.5f),corner,1.f);
    }
    // Top-down chair: backrest at the bottom edge, cushion toward the speakers above.
    // Fits inside the dot x dot square; arms and highlights only when dot>=10.
    static void paintChair(juce::Graphics& g,juce::Point<float> p,float dot,bool valid)
    {
        const juce::Rectangle<float> area(p.x-dot/2,p.y-dot/2,dot,dot);
        const auto cloth=valid?juce::Colour(0xff8db9b2):warning();
        const auto brass=juce::Colour(0xffc9a46a);
        const bool detail=dot>=10;
        const float backH=std::max(2.f,dot*.24f), gap=detail?1.f:0.f, armW=dot*.13f;
        const juce::Rectangle<float> back(area.getX(),area.getBottom()-backH,dot,backH);
        const float side=detail?armW+1.f:dot*.06f;
        const juce::Rectangle<float> cushion(area.getX()+side,area.getY(),dot-2*side,back.getY()-gap-area.getY());
        g.setColour(juce::Colours::black.withAlpha(.3f));
        g.fillRoundedRectangle(cushion.translated(1.5f,1.5f),dot*.2f); g.fillRoundedRectangle(back.translated(1.5f,1.5f),backH*.5f);
        if(detail)
        {
            const float top=area.getY()+dot*.3f, h=back.getY()+backH*.5f-top;
            g.setColour(brass.withAlpha(.85f));
            g.fillRoundedRectangle(area.getX(),top,armW,h,armW*.5f);
            g.fillRoundedRectangle(area.getRight()-armW,top,armW,h,armW*.5f);
        }
        g.setGradientFill(juce::ColourGradient(cloth.brighter(.15f),cushion.getX(),cushion.getY(),cloth.darker(.25f),cushion.getX(),cushion.getBottom(),false));
        g.fillRoundedRectangle(cushion,dot*.2f);
        g.setColour(cloth.darker(.45f)); g.fillRoundedRectangle(back,backH*.5f);
        if(detail)
        {
            g.setColour(juce::Colours::white.withAlpha(.2f)); g.drawLine(back.getX()+backH*.5f,back.getY()+.75f,back.getRight()-backH*.5f,back.getY()+.75f,1.f);
            g.setColour(juce::Colours::black.withAlpha(.4f)); g.drawRoundedRectangle(cushion.reduced(.5f),dot*.2f,1.f);
        }
    }
    PlanGeometry planGeometry(const RoomSceneConfig& c) const
    {
        PlanGeometry result;
        if(plan.isEmpty()) return result;
        auto area=plan.toFloat().reduced(10,8);
        result.readout=area.removeFromBottom(compact?13.f:18.f).toNearestInt();
        const double extentW=std::max(c.widthMetres,c.speakerSpacingMetres+.4), extentD=std::max(c.depthMetres,1+c.listenerDistanceMetres+.2);
        result.scale=std::min(area.getWidth()/float(extentW),area.getHeight()/float(extentD));
        if(result.scale<=0) return result;
        const float width=float(c.widthMetres)*result.scale,depth=float(c.depthMetres)*result.scale;
        result.room={area.getCentreX()-width/2,area.getCentreY()-float(extentD)*result.scale/2,width,depth};
        auto point=[&](double x,double y){return juce::Point<float>(result.room.getX()+float(x)*result.scale,result.room.getY()+float(y)*result.scale);};
        result.seat=point(c.widthMetres/2,1+c.listenerDistanceMetres);
        result.speakers={point((c.widthMetres-c.speakerSpacingMetres)/2,1),point((c.widthMetres+c.speakerSpacingMetres)/2,1)};
        result.box=juce::jlimit(6.f,16.f,result.scale*.5f); result.dot=juce::jlimit(6.f,16.f,result.scale*.45f);
        return result;
    }
    PlanTarget targetAt(juce::Point<float> point) const
    {
        if(applying || !isEnabled() || !geometry.isEnabled() || !geometry.isVisible() || !plan.contains(point.toInt())) return PlanTarget::none;
        const auto g=planGeometry(configuration());
        if(g.scale<=0) return PlanTarget::none;
        PlanTarget hit=PlanTarget::none; float best=1e9f;
        const std::array targets{PlanTarget::seat,PlanTarget::left,PlanTarget::right};
        const std::array points{g.seat,g.speakers[0],g.speakers[1]};
        for(size_t n=0;n<points.size();++n)
        {
            const float distance=point.getDistanceFrom(points[n]);
            if(distance<=std::max(10.f,(n?g.box:g.dot)*.75f+4) && distance<best)
            { best=distance;hit=targets[n]; }
        }
        return hit;
    }
    void updatePlanCursor()
    {
        const auto target=dragging!=PlanTarget::none?dragging:hover;
        geometry.setMouseCursor(target==PlanTarget::seat?juce::MouseCursor::UpDownResizeCursor
            :target!=PlanTarget::none?juce::MouseCursor::LeftRightResizeCursor:juce::MouseCursor::NormalCursor);
    }
    void setPlanHover(PlanTarget target)
    {
        if (target == hover) return;
        hover = target;
        updatePlanCursor();
        geometry.repaint();
    }
    void endGeometryDrag()
    {
        if (dragging == PlanTarget::none) return;
        dragging = PlanTarget::none;
        updatePlanCursor();
        geometry.repaint();
    }
    void beginGeometryDrag(const juce::MouseEvent& e)
    {
        endGeometryDrag();
        if(!e.mods.isLeftButtonDown()) return;
        const auto target=targetAt(e.position); if(target==PlanTarget::none) return;
        selected=dragging=target; dragAnchor=e.position; dragFine=e.mods.isShiftDown();
        const auto c=configuration(); dragValue=target==PlanTarget::seat?c.listenerDistanceMetres:c.speakerSpacingMetres;
        dragScale=planGeometry(c).scale;
        if(geometry.isShowing()) geometry.grabKeyboardFocus();
        updatePlanCursor(); geometry.repaint();
    }
    void setGeometryValue(PlanTarget target,double value)
    {
        const auto c=configuration(); const bool seat=target==PlanTarget::seat;
        const double maximum=seat?std::min(4.,c.depthMetres-1.2):std::min(3.,c.widthMetres-.4);
        const double bounded=juce::jlimit(seat?1.:.8,maximum,value);
        geometryEditing=true; knobs[seat?2:3].setValue(bounded,juce::sendNotificationSync); geometryEditing=false;
    }
    void moveGeometry(const juce::MouseEvent& e)
    {
        if(dragging==PlanTarget::none) return;
        if(applying || !isEnabled() || !geometry.isEnabled() || !e.mods.isLeftButtonDown()) { endGeometryDrag(); return; }
        const bool fine=e.mods.isShiftDown();
        if(fine!=dragFine)
        {
            dragFine=fine;dragAnchor=e.position;
            const auto c=configuration();dragValue=dragging==PlanTarget::seat?c.listenerDistanceMetres:c.speakerSpacingMetres;
            return;
        }
        const float delta=dragging==PlanTarget::seat?e.position.y-dragAnchor.y:e.position.x-dragAnchor.x;
        if(dragScale<=0) return;
        if(delta==0)
        {
            const auto c=configuration();
            if((dragging==PlanTarget::seat?c.listenerDistanceMetres:c.speakerSpacingMetres)==dragValue) return;
        }
        const double direction=dragging==PlanTarget::left?-2.:dragging==PlanTarget::right?2.:1.;
        setGeometryValue(dragging,dragValue+double(delta)/dragScale*direction*(fine?.1:1.));
    }
    bool geometryKey(const juce::KeyPress& k)
    {
        if(applying || !isEnabled() || !geometry.isEnabled()) return false;
        if(k.getModifiers().isCtrlDown() || k.getModifiers().isAltDown() || k.getModifiers().isCommandDown()) return false;
        const int key=k.getKeyCode();
        if(key=='s'||key=='S'||key=='l'||key=='L'||key=='r'||key=='R')
        { endGeometryDrag(); selected=key=='s'||key=='S'?PlanTarget::seat:key=='l'||key=='L'?PlanTarget::left:PlanTarget::right;geometry.repaint();return true; }
        if(key==juce::KeyPress::escapeKey) { if(onCancel) onCancel();return true; }
        int direction=0;
        if(selected==PlanTarget::seat) direction=key==juce::KeyPress::upKey?-1:key==juce::KeyPress::downKey?1:0;
        else direction=key==juce::KeyPress::leftKey?-1:key==juce::KeyPress::rightKey?1:0;
        if(!direction) return false;
        endGeometryDrag();const auto c=configuration();
        const double current=selected==PlanTarget::seat?c.listenerDistanceMetres:c.speakerSpacingMetres;
        setGeometryValue(selected,current+direction*(selected==PlanTarget::left?-1.:1.)*(k.getModifiers().isShiftDown()?.001:.01));
        return true;
    }
    void layoutKnobs(juce::Rectangle<int> area)
    {
        int columns=6, dial=0;
        for(int candidate:{6,3,2})
        {
            if(compact && candidate!=6) continue;
            const int size=std::min(area.getWidth()/candidate-8,area.getHeight()/(6/candidate)-labelHeight-textHeight-4);
            if(size>dial) { dial=size; columns=candidate; }
        }
        dial=juce::jlimit(24,compact?96:104,dial);
        const int cellWidth=area.getWidth()/columns, cellHeight=area.getHeight()/(6/columns);
        const int stack=labelHeight+dial+textHeight, width=std::max(dial,textWidth);
        for(size_t n=0;n<knobs.size();++n)
        {
            const juce::Rectangle<int> cell(area.getX()+int(n)%columns*cellWidth,area.getY()+int(n)/columns*cellHeight,cellWidth,cellHeight);
            const int y=cell.getY()+(cell.getHeight()-stack)/2;
            engravings[n]={cell.getX(),y,cellWidth,labelHeight};
            knobs[n].setBounds(cell.getCentreX()-width/2,y+labelHeight,width,dial+textHeight);
        }
    }
    void paintPlan(juce::Graphics& g,const RoomSceneConfig& c)
    {
        if(plan.isEmpty()) return;
        hifi::inset(g,plan);
        juce::Graphics::ScopedSaveState state(g); g.reduceClipRegion(plan.reduced(1));
        const auto layout=planGeometry(c);
        const auto readout=layout.readout;
        // Fit an invalid seat or speaker pair too, so the reason Apply is disabled stays visible.
        const float scale=layout.scale;
        const auto room=layout.room;
        g.setColour(juce::Colour(0xff212e31)); g.fillRect(room);
        if(scale>=6)
        {
            g.setColour(hifi::muted.withAlpha(.15f));
            for(float x=room.getX();x<room.getRight();x+=scale) g.drawVerticalLine(int(x),room.getY(),room.getBottom());
            for(float y=room.getY();y<room.getBottom();y+=scale) g.drawHorizontalLine(int(y),room.getX(),room.getRight());
        }
        g.setColour(hifi::accent.withAlpha(.6f)); g.drawRect(room,2);
        const auto seat=layout.seat;
        const float box=layout.box,dot=layout.dot;
        for (int side : {-1,1})
        {
            const auto speaker=layout.speakers[side<0?0:1];
            hifi::screenLine(g,speaker.x,speaker.y,seat.x,seat.y,hifi::accent.withAlpha(.35f),1);
            paintCabinet(g,speaker,box,inside);
            hifi::screenLabel(g,side<0?"L":"R",{int(speaker.x)-14,int(speaker.y-box*.625f)-17,28,14},10,hifi::accent);
            const auto target=side<0?PlanTarget::left:PlanTarget::right;
            if(hover==target || dragging==target || (geometry.hasKeyboardFocus(false)&&selected==target))
            { juce::Path ring;ring.addRoundedRectangle(speaker.x-box/2-4,speaker.y-box*.625f-4,box+8,box*1.25f+8,4);hifi::screenPath(g,ring,hifi::copper,1.2f); }
        }
        paintChair(g,seat,dot,inside);
        if(hover==PlanTarget::seat || dragging==PlanTarget::seat || (geometry.hasKeyboardFocus(false)&&selected==PlanTarget::seat))
        { juce::Path ring;ring.addEllipse(seat.x-dot/2-4,seat.y-dot/2-4,dot+8,dot+8);hifi::screenPath(g,ring,hifi::copper,1.2f); }
        const int belowSeat=int(seat.y+dot/2)+3;
        const int seatLabelY=belowSeat+14>readout.getY()-3?int(seat.y-dot/2)-17:belowSeat;
        hifi::screenLabel(g,juce::String::fromUTF8("听位 ↑↓"),{int(seat.x)-42,seatLabelY,84,14},10,hifi::accent);
        hifi::screenLabel(g,juce::String(c.widthMetres,3)+juce::String::fromUTF8(" m × ")+juce::String(c.depthMetres,3)+" m",
            readout,compact?10.f:11.f,hifi::muted);
    }
    void refresh(bool geometryChanged = true)
    {
        const auto c=configuration();
        const bool wide=c.widthMetres>=c.speakerSpacingMetres+.4, deep=1+c.listenerDistanceMetres<=c.depthMetres-.2;
        inside=wide&&deep;
        apply.setEnabled(inside&&!applying);
        for(auto& knob:knobs)knob.setEnabled(!applying);
        geometry.setEnabled(!applying);
        const char* status=!deep?"听位超出房间：加大房间深度或缩短听位距离。"
            :!wide?"音箱超出房间：加宽房间或缩小音箱间距。"
            :restored?"已恢复保存的房间几何。嵌入后才替换当前响应。":"新房间草图。嵌入前信号图不变。";
        feedback.setText(applying?juce::String::fromUTF8("正在嵌入房间响应…"):failure.isNotEmpty()?failure:juce::String::fromUTF8(status),juce::dontSendNotification);
        feedback.setColour(juce::Label::textColourId,inside&&failure.isEmpty()?hifi::muted:warning());
        if (geometryChanged) geometry.repaint();
    }
};
}
