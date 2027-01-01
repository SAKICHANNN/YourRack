#pragma once
#include "DualPositionFace.h"

namespace aura
{
// One two-position switch, one keyboard stop. The two legends don't
// exchange places. Releasing on the lit side leaves the desk where it is.
class ListeningPanelSwitch final : public juce::TextButton
{
public:
    enum class Role { hidden, panels, rack, connections };

    void present(Role next, bool full)
    {
        if (role == next && expanded == full) return;
        // Start the travel with the gesture even when the incoming
        // panel has an expensive first paint.
        if (role == Role::panels && next == Role::panels && isShowing())
            hifi::controlPose(*this, isOver() || hasKeyboardFocus(false), isDown(), full ? 1.f : 0.f);
        role = next;
        expanded = full;
        armed = false;
        setTitle(role == Role::panels ? juce::String::fromUTF8(expanded
            ? "当前为完整面板，按下切换到简洁面板" : "当前为简洁面板，按下切换到完整面板") : juce::String());
        repaint();
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        armed = isEnabled() && !e.mods.isPopupMenu();
        juce::TextButton::mouseDown(e);
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        // The same contact discloses tools in the rack. Never let a
        // release follow a page change, or a drag off the end stop.
        if (!armed || !getLocalBounds().toFloat().contains(e.position)
            || (role == Role::panels && expanded == (e.position.x >= getWidth() * .5f)))
            setState(juce::Button::buttonNormal);
        armed = false;
        juce::TextButton::mouseUp(e);
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        const bool left = key == juce::KeyPress::leftKey || key == juce::KeyPress::homeKey;
        const bool right = key == juce::KeyPress::rightKey || key == juce::KeyPress::endKey;
        if (role != Role::panels || !(left || right) || !isEnabled() || key.getModifiers().isAnyModifierKeyDown())
            return juce::TextButton::keyPressed(key);

        if (expanded != right && onClick) onClick();
        return true;
    }

    void paintButton(juce::Graphics& g, bool over, bool down) override
    {
        if (role != Role::panels) return juce::TextButton::paintButton(g, over, down);
        const auto box = getLocalBounds().toFloat();
        if (box.getWidth() < 32 || box.getHeight() < 16) return;
        const bool focus = hasKeyboardFocus(false) && isEnabled();
        const auto pose = hifi::controlPose(*this, over || focus, down, expanded ? 1.f : 0.f);
        const auto light = hifi::dualPositionFace(g, box, expanded, isEnabled(), pose);
        const auto slot = box.reduced(4);
        const auto pitch = slot.getWidth() * .5f;
        const auto stop = slot.withWidth(pitch);

        const auto legend = [&](bool full, const char* name)
        {
            const auto area = stop.translated(full ? pitch : 0.f, -1.f);
            const auto colour = !isEnabled() ? hifi::muted : expanded == full ? hifi::ink.interpolatedWith(light, .25f)
                              : hifi::muted.interpolatedWith(hifi::ink, .64f * pose.light);
            hifi::glowText(g, juce::String::fromUTF8(name), area.toNearestInt(),
                           juce::Font(juce::FontOptions(15.f)), colour, juce::Justification::centred);
        };
        legend(false, "简洁");
        legend(true, "完整");
        if (!focus) return;
        g.setColour(hifi::accent);
        g.drawRoundedRectangle(box.reduced(.8f), 7.f, 1.4f);
    }

private:
    Role role = Role::hidden;
    bool armed = false, expanded = false;
};
}
