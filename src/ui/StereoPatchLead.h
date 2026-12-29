#pragma once
#include "HifiLookAndFeel.h"

namespace aura
{
// One paired mono L/R lead, fixed source and fixed mixer destination.
// The owner alone commits connection changes; animation never alters DSP.
class StereoPatchLead final : public juce::Button, private juce::Timer
{
public:
    explicit StereoPatchLead(int branch) : Button("Stereo patch lead"), index(branch)
    {
        setWantsKeyboardFocus(true);
        setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        onClick = [this] { if (!connected) request(true); }; // Connected click is harmless.
        setTooltip(juce::String::fromUTF8("拖动插头对拔线；拖回这对插孔接通。拔线后这条支路不参与混音。Space / Enter 切换插拔，保存后应用。"));
    }
    std::function<void(bool)> onConnectionRequest;
    void configure(juce::Point<float> output, juce::Point<float> input, juce::Point<float> hanging,
                   float gutterX, float crossingY)
    {
        source = output; sockets = input; park = hanging; rail = gutterX; crossing = crossingY;
        if (initialised && !dragging) { tip = destination(); velocity = {}; }
        repaint();
    }
    void setConnected(bool value, const juce::String& name)
    {
        const bool changed = connected != value; connected = value;
        setTitle(name + juce::String::fromUTF8(value ? " 输出线：已接入" : " 输出线：已拔出"));
        setButtonText(getTitle());
        if (!initialised) { tip = destination(); initialised = true; }
        else if (changed) startTimerHz(30);
        repaint();
    }
    bool isConnected() const noexcept { return connected; }
    bool hitTest(int x, int y) override
    {
        const juce::Point<float> p{float(x), float(y)};
        return isEnabled() && (p.getDistanceFrom(sockets) < 30 || p.getDistanceFrom(tip.translated(0, 9)) < 30);
    }
    void mouseDown(const juce::MouseEvent& e) override
    { if (!isEnabled()) return; Button::mouseDown(e); anchor = tip; dragging = false; stopTimer(); }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (!isEnabled()) return;
        if (e.getDistanceFromDragStart() > 18) dragging = true;
        if (dragging) { tip = anchor + e.getOffsetFromDragStart().toFloat(); repaint(); }
    }
    void mouseUp(const juce::MouseEvent& e) override
    {
        if (!dragging) { Button::mouseUp(e); return; }
        dragging = false; setState(buttonNormal);
        request(tip.getDistanceFrom(sockets) <= 24); startTimerHz(30);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (isEnabled() && (key.getKeyCode() == juce::KeyPress::spaceKey || key.getKeyCode() == juce::KeyPress::returnKey))
        { request(!connected); return true; }
        return Button::keyPressed(key);
    }
    void paintButton(juce::Graphics& g, bool, bool) override
    {
        if (!initialised) return;
        static constexpr uint32_t colours[] = {0xffb39b76, 0xff869ba3, 0xffaaa38a, 0xffa58e94,
            0xff8ba38f, 0xffb29880, 0xff9494aa, 0xffa6a6a0};
        const auto collar = juce::Colour(colours[index % 8]);
        for (int ch = 0; ch < 2; ++ch)
        {
            const float offset = ch == 0 ? -13.0f : 13.0f;
            const auto s = source.translated(offset, 0), t = tip.translated(offset, 0);
            juce::Path path; path.startNewSubPath(s.translated(0, 17));
            path.lineTo(s.x, s.y + 25 + ch * 6); path.lineTo(rail + ch * 6, s.y + 25 + ch * 6);
            path.lineTo(rail + ch * 6, crossing + ch * 5);
            if (connected && !dragging)
            {
                path.lineTo(t.x, crossing + ch * 5); path.lineTo(t.x, t.y + 17);
                path = path.createPathWithRoundedCorners(7);
            }
            else path.cubicTo(rail + ch * 6, t.y + 42, t.x, t.y + 42, t.x, t.y + 17);
            hifi::patchCable(g, path, 4.5f);
            hifi::audioJack(g, s, 9, true);
            const auto socket = sockets.translated(offset, 0);
            hifi::audioJack(g, socket, 9, false);
            g.setColour(collar.withAlpha(connected ? .85f : .4f));
            g.drawEllipse(socket.x - 11, socket.y - 11, 22, 22, 1.5f);
            plug(g, s, collar, true);
            plug(g, t, collar, connected && !dragging);
        }
        // Physical pair clip. L/R remain separate mono connectors.
        g.setColour(juce::Colour(0xff252523)); g.fillRoundedRectangle(tip.x - 7, tip.y + 5, 14, 6, 2);
        if (hasKeyboardFocus(false))
        {
            g.setColour(hifi::accent); g.drawRoundedRectangle(sockets.x - 30, sockets.y - 15, 60, 39, 4, 1.5f);
        }
    }
private:
    static void plug(juce::Graphics& g, juce::Point<float> p, juce::Colour collar, bool seated)
    {
        if (!seated)
        {
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xffe0d5b9), p.x - 3, p.y - 9,
                juce::Colour(0xff746b55), p.x + 3, p.y, false)); g.fillRoundedRectangle(p.x - 3, p.y - 10, 6, 13, 2);
            g.setColour(juce::Colour(0xff171715)); g.fillRect(p.x - 3, p.y - 5, 6.0f, 1.0f);
        }
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff737573), p.x - 7, p.y,
            juce::Colour(0xff292d2e), p.x + 7, p.y + 17, false));
        g.fillRoundedRectangle(p.x - 7, p.y, 14, 18, 3);
        g.setColour(collar); g.fillRect(p.x - 7, p.y + 3, 14.0f, 2.0f);
        g.setColour(juce::Colours::black.withAlpha(.4f));
        for (int y = 8; y < 16; y += 3) g.drawHorizontalLine(int(p.y + y), p.x - 5, p.x + 5);
    }
    void request(bool value) { if (onConnectionRequest) onConnectionRequest(value); }
    juce::Point<float> destination() const { return connected ? sockets : park; }
    void timerCallback() override
    {
        if (dragging) { stopTimer(); return; }
        velocity = (velocity + (destination() - tip) * .2f) * .68f; tip += velocity;
        if (tip.getDistanceFrom(destination()) < .3f && velocity.getDistanceFrom({}) < .3f)
        { tip = destination(); velocity = {}; stopTimer(); }
        repaint();
    }
    const int index;
    bool connected = true, initialised = false, dragging = false;
    float rail = 0, crossing = 0;
    juce::Point<float> source, sockets, park, tip, anchor, velocity;
};
}
