#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include "transport/EndpointCatalog.h"
#include "transport/InputTestSignal.h"
#include "HifiLookAndFeel.h"
#include "PopupComboBox.h"
#include "EditorFaceCache.h"

namespace aura
{
class PlaybackVolumeWatch;
struct WiringOutputSuggestion
{
    enum class Source { previous, reconnected, windowsDefault, windowsConsole, windowsMedia, soleHardware };
    juce::String id;
    Source origin = Source::previous;
};

// A hardware control surface only. The owner supplies all selection, preparation
// and power policy; this component never opens a device or writes defaults.
class SystemWiringPanel final : public juce::Component
{
public:
    class PrepareButton : public juce::TextButton
    {
    public:
        using juce::TextButton::TextButton;

        bool keyPressed(const juce::KeyPress& key) override
        {
            if (!isEnabled() || key.getModifiers().getRawFlags() != 0
                || !(key.isKeyCode(juce::KeyPress::returnKey) || key.isKeyCode(juce::KeyPress::spaceKey)))
                return false;
            waitingForKeyRelease = true;
            return true;
        }
        bool keyStateChanged(bool isKeyDown) override
        {
            // Hold preparation until key-up so a repeating key cannot reach
            // the listening button that replaces this one and takes focus.
            if (!isKeyDown && waitingForKeyRelease && !juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::returnKey)
                && !juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::spaceKey))
            {
                waitingForKeyRelease = false;
                if (isShowing() && isEnabled() && hasKeyboardFocus(false)) triggerClick();
                return true;
            }
            return juce::TextButton::keyStateChanged(isKeyDown);
        }
        void focusLost(FocusChangeType cause) override
        { waitingForKeyRelease = false; juce::TextButton::focusLost(cause); }
        void enablementChanged() override
        { waitingForKeyRelease = false; juce::TextButton::enablementChanged(); }

    private:
        bool waitingForKeyRelease = false;
    };
    // Keep both the press and any queued keyboard activation tied to the
    // displayed action, even when a binding changes away and back.
    class BoundButton : public PrepareButton
    {
    public:
        using PrepareButton::PrepareButton;
        void mouseDown(const juce::MouseEvent& e) override
        {
            if (!hasBinding() || (e.getNumberOfClicks() > 1 && !acceptsRepeatedClick()))
            { mouseGeneration.reset(); return; }
            mouseGeneration = generation;
            PrepareButton::mouseDown(e);
        }
        void mouseDrag(const juce::MouseEvent& e) override
        {
            if (mouseGeneration == generation) PrepareButton::mouseDrag(e);
        }
        void mouseUp(const juce::MouseEvent& e) override
        {
            if (generation != mouseGeneration) { setState(buttonNormal); return; }
            PrepareButton::mouseUp(e);
        }
        bool keyPressed(const juce::KeyPress& key) override
        {
            if (!PrepareButton::keyPressed(key)) return false;
            if (!keyGeneration) keyGeneration = generation;
            return true;
        }
        bool keyStateChanged(bool down) override
        {
            const auto handled = PrepareButton::keyStateChanged(down);
            if (!down && handled) keyGeneration.reset();
            return handled;
        }
        void focusLost(FocusChangeType cause) override
        { keyGeneration.reset(); PrepareButton::focusLost(cause); }
        void enablementChanged() override
        { keyGeneration.reset(); PrepareButton::enablementChanged(); }
        void triggerClick() override
        {
            const juce::Component::SafePointer<BoundButton> safe(this);
            juce::MessageManager::callAsync([safe, expected = keyGeneration.value_or(generation)]
            {
                if (safe && safe->generation == expected && safe->hasBinding() && safe->isShowing() && safe->isEnabled()
                    && !safe->isCurrentlyBlockedByAnotherModalComponent() && safe->onClick)
                    safe->onClick();
            });
        }
    protected:
        void invalidatePress() noexcept { ++generation; }
        virtual bool hasBinding() const noexcept { return true; }
        virtual bool acceptsRepeatedClick() const noexcept { return false; }
    private:
        uint64_t generation = 0;
        std::optional<uint64_t> mouseGeneration, keyGeneration;
    };
    class EndpointButton : public BoundButton
    {
    public:
        using BoundButton::BoundButton;
        bool matchesPair(const juce::String& playback, const juce::String& receiver, const juce::String& output,
                         uint64_t revision, bool checked = false) const
        {
            return playback == boundPlayback && receiver == boundReceiver && output == boundOutput
                && revision == boundRevision && checked == boundChecked;
        }
        void bindPair(const juce::String& playback, const juce::String& receiver, const juce::String& output,
                      uint64_t revision = 0, bool checked = false)
        {
            if (matchesPair(playback, receiver, output, revision, checked)) return;
            boundPlayback = playback;
            boundReceiver = receiver;
            boundOutput = output;
            boundRevision = revision;
            boundChecked = checked;
            invalidatePress();
        }
        void focusLost(FocusChangeType cause) override
        { invalidatePress(); BoundButton::focusLost(cause); }
        void enablementChanged() override
        { invalidatePress(); BoundButton::enablementChanged(); }
    private:
        // A loopback input has no separate receiver.
        bool hasBinding() const noexcept override { return boundPlayback.isNotEmpty() && boundOutput.isNotEmpty(); }
        juce::String boundPlayback, boundReceiver, boundOutput;
        uint64_t boundRevision = 0;
        bool boundChecked = false;
    };
    class PlayerButton final : public EndpointButton
    {
    public:
        using EndpointButton::EndpointButton;
        void focusGained(FocusChangeType cause) override
        {
            EndpointButton::focusGained(cause);
            if (onStateChange) onStateChange();
        }
        void focusLost(FocusChangeType cause) override
        {
            EndpointButton::focusLost(cause);
            if (onStateChange) onStateChange();
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            getLookAndFeel().drawButtonBackground(g, *this, findColour(juce::TextButton::buttonColourId), over, down);
            auto area = getLocalBounds().reduced(5, 2).translated(0, down ? 1 : 0);
            const auto colour = juce::Colour(isEnabled() ? 0xffade8d2 : 0xff8a938e);
            if (area.getHeight() >= 32)
            {
                const auto line = area.removeFromTop(area.getHeight() / 2 + 2);
                hifi::glowText(g, getButtonText(), line, juce::Font(juce::FontOptions(15.f)), hifi::ink, juce::Justification::centredBottom);
                hifi::glowText(g, u("默认输出不变"), area, juce::Font(juce::FontOptions(12.5f)), colour, juce::Justification::centredTop);
            }
            else hifi::glowText(g, getButtonText(), area, juce::Font(juce::FontOptions(14.f)), colour, juce::Justification::centred);
        }
    };
    class SpeakerButton final : public BoundButton
    {
    public:
        // Releasing Stop as the tone ends must not replay it.
        void bind(const juce::String& device, bool stop, int mode = 0)
        {
            if (device == target && stopping == stop && mode == outputMode) return;
            target = device;
            outputMode = mode;
            stopping = stop;
            invalidatePress();
            repaint();
        }
        const juce::String& endpoint() const noexcept { return target; }
        int boundMode() const noexcept { return outputMode; }
    private:
        // A double click can stop a running tone, never start a second one.
        bool acceptsRepeatedClick() const noexcept override { return stopping; }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const auto face = getLocalBounds().toFloat();
            hifi::lacquerGlass(g, face);
            const auto ink = juce::Colour(stopping ? 0xffffae70 : 0xfff1d9a8)
                .withMultipliedAlpha(!isEnabled() ? .5f : down ? .7f : 1.f);
            const float y = face.getCentreY();
            g.setColour(ink);
            if (stopping) g.fillRoundedRectangle(11.f, y - 4.f, 8.f, 8.f, 1.f);
            else
            {
                juce::Path horn;
                horn.startNewSubPath(8, y - 2); horn.lineTo(11, y - 2); horn.lineTo(15, y - 5);
                horn.lineTo(15, y + 5); horn.lineTo(11, y + 2); horn.lineTo(8, y + 2); horn.closeSubPath();
                horn.startNewSubPath(18, y - 3); horn.quadraticTo(21, y, 18, y + 3);
                horn.startNewSubPath(21, y - 5); horn.quadraticTo(26, y, 21, y + 5);
                hifi::screenPath(g, horn, ink, 1.35f);
                if (!isEnabled()) g.drawLine(8.f, y + 7.f, 25.f, y - 7.f, 1.55f);
            }
            hifi::screenText(g, getButtonText(), getLocalBounds().withTrimmedLeft(25).withTrimmedRight(5),
                12, ink, juce::Justification::centred, 1);
            if (over || hasKeyboardFocus(true) || stopping)
            {
                g.setColour(ink.withAlpha(.72f));
                g.drawRoundedRectangle(face.reduced(1.f), 3.f, 1.f);
            }
        }
        juce::String target;
        int outputMode = 0;
        bool stopping = false;
    };
    // One policy value in both presentations. The simple panel puts both
    // destinations in sight, with the same explicit choice as the full menu.
    class StopDestination final : public juce::Component
    {
    public:
        class Key final : public juce::TextButton
        {
        public:
            explicit Key(const char* hint) : consequence(u(hint)) {}
            const juce::String consequence;
            void paintButton(juce::Graphics& g, bool over, bool down) override
            {
                const bool selected = getToggleState();
                const auto pose = hifi::controlPose(*this, over, down, selected ? 1.f : 0.f);
                const auto r = getLocalBounds().toFloat().reduced(1.f)
                    .withTrimmedTop(1.5f * juce::jmax(pose.position, pose.press));
                const auto light = juce::Colour(0xff464b4c).interpolatedWith(juce::Colour(0xff77583e), pose.position)
                    .brighter(.12f * pose.light);
                const auto dark = juce::Colour(0xff25292b).interpolatedWith(juce::Colour(0xff3e3026), pose.position);
                g.setGradientFill(juce::ColourGradient(light, r.getTopLeft(), dark, r.getBottomLeft(), false));
                g.fillRoundedRectangle(r, 3.f);
                g.setColour(hasKeyboardFocus(false) ? hifi::ink : selected ? hifi::copper : juce::Colour(0xff55595b));
                g.drawRoundedRectangle(r.reduced(.55f), 3.f, hasKeyboardFocus(false) ? 1.7f : .8f);
                const auto legend = selected ? juce::Colour(0xffffe2b3) : juce::Colour(0xffd4d6d3);
                // The tick follows the committed choice even while the metal key is settling.
                const float cx = r.getX() + 15.f, cy = r.getCentreY();
                const auto lamp = juce::Rectangle<float>(14.f, 14.f).withCentre({cx, cy});
                g.setColour(juce::Colours::black.withAlpha(.64f)); g.fillEllipse(lamp);
                g.setColour(legend.withAlpha(selected ? .94f : .48f)); g.drawEllipse(lamp, 1.f);
                if (selected)
                {
                    g.drawLine(cx - 3.6f, cy, cx - 1.f, cy + 2.6f, 1.8f);
                    g.drawLine(cx - 1.6f, cy + 2.6f, cx + 3.8f, cy - 3.f, 1.8f);
                }
                const auto text = r.toNearestInt().withTrimmedLeft(24).withTrimmedRight(5);
                const auto ink = legend.withMultipliedAlpha(isEnabled() ? 1.f : .58f);
                hifi::screenText(g, getButtonText(), text.withBottom(text.getCentreY() + 2), 16.f,
                                 ink, juce::Justification::centred);
                hifi::screenText(g, consequence, text.withTop(text.getCentreY() - 1), 13.f,
                                 ink.withMultipliedAlpha(.84f), juce::Justification::centred);
            }
        };
        StopDestination()
        {
            menu.setComponentID("wiring-stop-playback-policy");
            menu.setTitle(u("停止处理后的 Windows 播放去向"));
            menu.setWantsKeyboardFocus(true);
            menu.setTooltip(u("仅在接通 Windows 时生效。恢复原设备会绕过主音量。保留虚拟设备时，停止后可能无声。"));
            addAndMakeVisible(menu);
            const auto bind = [this](Key& key, int id, const char* name, const char* label, const char* detail)
            {
                const auto caption = u(label);
                menu.addItem(u("停止后") + caption, id);
                addChildComponent(key);
                key.setComponentID(name);
                key.setButtonText(caption);
                key.setTitle(u("停止后") + caption);
                key.setTooltip(u(detail));
                key.setDescription(key.getTooltip());
                key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
                key.setWantsKeyboardFocus(true);
                key.setClickingTogglesState(true);
                key.setRadioGroupId(1, juce::dontSendNotification);
                key.onClick = [this, &key, id]
                {
                    if (!key.getToggleState()) return;
                    if (!key.isVisible() || !isVisible() || !key.isEnabled()) { sync(); return; }
                    setSelectedId(id, juce::sendNotificationSync);
                };
            };
            bind(restore, 1, "wiring-stop-restore", "恢复原设备", "停止后恢复原来的 Windows 输出，绕过主音量，可能更响。");
            bind(keep, 2, "wiring-stop-keep", "保留虚拟设备", "停止后 Windows 继续使用虚拟设备，可能无声。可手动恢复原输出。");
            menu.onChange = [this] { sync(); if (onChange) onChange(); };
        }
        void setInline(bool show)
        {
            if (restore.isVisible() == show) return;
            menu.setVisible(!show);
            restore.setVisible(show);
            keep.setVisible(show);
            resized();
            repaint();
        }
        void resized() override
        {
            menu.setBounds(getLocalBounds());
            auto bay = getLocalBounds().withTrimmedLeft(62).reduced(3);
            restore.setBounds(bay.removeFromLeft(bay.getWidth() / 2));
            keep.setBounds(bay);
        }
        void paint(juce::Graphics& g) override
        {
            if (menu.isVisible()) return;
            auto area = getLocalBounds();
            hifi::label(g, u("停止后"), area.removeFromLeft(62), 15.f, juce::Colour(0xff303630));
            hifi::inset(g, area);
        }
        void setSelectedId(int id, juce::NotificationType notify)
        {
            menu.setSelectedId(id, notify);
            if (notify == juce::dontSendNotification) sync();
        }
        int getSelectedId() const { return menu.getSelectedId(); }
        juce::String getText() const { return menu.getText(); }
        std::function<void()> onChange;
        Key restore {"音量可能更大"}, keep {"可能无声"};
        juce::ComboBox menu;

    private:
        void sync()
        {
            restore.setToggleState(getSelectedId() == 1, juce::dontSendNotification);
            keep.setToggleState(getSelectedId() == 2, juce::dontSendNotification);
        }
    };
    class StatusDisplay final : public juce::Label
    {
    public:
        using Side = InputTestSignal::Side;
        void showSpeaker(bool testing, Side playing, bool useRaw)
        {
            if (testing == enabled && playing == side && useRaw == raw) return;
            enabled = testing;
            side = playing;
            raw = useRaw;
            repaint();
        }
        Side speakerSide() const noexcept { return enabled ? side : Side::quiet; }
        void paint(juce::Graphics& g) override
        {
            if (!enabled) { juce::Label::paint(g); return; }
            auto area = getLocalBounds().reduced(3, 0);
            const bool compact = area.getWidth() < 410;
            const auto width = juce::jmin(compact ? 54 : 128, area.getWidth() / 4);
            const auto lamp = [&](juce::Rectangle<int> box, bool left)
            {
                const bool lit = side == (left ? Side::left : Side::right);
                const auto accent = juce::Colour(left ? 0xffffc477 : 0xff82e7c6);
                const auto ink = lit ? accent : juce::Colour(0xff8d928d);
                auto slot = box.withSizeKeepingCentre(box.getWidth() - 2, juce::jmin(38, box.getHeight() - 2));
                g.setColour(lit ? accent.withAlpha(.13f) : juce::Colours::black.withAlpha(.42f));
                g.fillRoundedRectangle(slot.toFloat(), 4.f);
                g.setColour(lit ? accent.withAlpha(.70f) : juce::Colour(0xff363935));
                g.drawRoundedRectangle(slot.toFloat().reduced(.65f), 4.f, 1.f);
                if (slot.getWidth() >= 40)
                {
                    const float x = float(left ? slot.getX() + 10 : slot.getRight() - 10);
                    const float y = float(slot.getCentreY());
                    if (lit)
                    {
                        g.setColour(accent.withAlpha(.16f));
                        g.fillEllipse(x - 7, y - 7, 14.f, 14.f);
                    }
                    g.setColour(lit ? accent : juce::Colour(0xff494b45));
                    g.fillEllipse(x - 3, y - 3, 6.f, 6.f);
                    slot = left ? slot.withTrimmedLeft(12) : slot.withTrimmedRight(12);
                }
                hifi::screenText(g, u(compact ? left ? "左" : "右" : left ? "L  左声道" : "右声道  R"),
                    slot, 15, ink, juce::Justification::centred, 1);
            };
            lamp(area.removeFromLeft(width), true);
            lamp(area.removeFromRight(width), false);
            area.reduce(5, 0);
            const auto details = area.removeFromBottom(area.getHeight() / 2);
            hifi::screenText(g, u(raw ? "共享 RAW · −60 dBFS" : "共享 · −60 dBFS"),
                area, 14, hifi::ink, juce::Justification::centredBottom, 1);
            hifi::screenText(g, u(compact ? "绕过机架和总音量" : "绕过机架和总音量 · Esc 停止"),
                details, 12, juce::Colour(0xffbbb9a9), juce::Justification::centredTop, 1);
        }
    private:
        bool enabled = false, raw = false;
        Side side = Side::quiet;
    };
    class ListenButton final : public juce::TextButton
    {
    public:
        using juce::TextButton::TextButton;
        // Preparing and listening share a location. A second press in the
        // same double-click sequence belongs to the preparation gesture.
        void mouseDown(const juce::MouseEvent& event) override
        { if (event.getNumberOfClicks() == 1) TextButton::mouseDown(event); }
        void mouseDrag(const juce::MouseEvent& event) override
        { if (event.getNumberOfClicks() == 1) TextButton::mouseDrag(event); }
        void mouseUp(const juce::MouseEvent& event) override
        { if (event.getNumberOfClicks() == 1) TextButton::mouseUp(event); }
    };
    class InputVolumeAlert final : public juce::TextButton
    {
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            auto glass = getLocalBounds().toFloat();
            hifi::lacquerGlass(g, glass);
            const auto colour = juce::Colour(0xffffbd72).withMultipliedAlpha(!isEnabled() ? .5f : down ? .75f : 1.f);
            const float y = glass.getCentreY();
            juce::Path icon;
            icon.startNewSubPath(9, y - 2); icon.lineTo(12, y - 2); icon.lineTo(16, y - 5);
            icon.lineTo(16, y + 5); icon.lineTo(12, y + 2); icon.lineTo(9, y + 2); icon.closeSubPath();
            icon.startNewSubPath(19, y - 2); icon.lineTo(23, y + 2);
            icon.startNewSubPath(19, y + 2); icon.lineTo(23, y - 2);
            const float right = glass.getRight() - 12;
            icon.startNewSubPath(right, y - 3); icon.lineTo(right + 3, y); icon.lineTo(right, y + 3);
            hifi::screenPath(g, icon, colour, 1.35f);
            hifi::screenText(g, getButtonText(), getLocalBounds().withTrimmedLeft(27).withTrimmedRight(15),
                12, colour, juce::Justification::centred, 1);
            if (over || hasKeyboardFocus(true))
            {
                g.setColour(colour.withAlpha(.7f));
                g.drawRoundedRectangle(glass.reduced(1), 3, 1);
            }
        }
    };
    class ReceptionDisplay final : public juce::TextButton
    {
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            hifi::lacquerGlass(g, getLocalBounds().toFloat());
            const auto colour = isEnabled() ? hifi::ink : hifi::muted.withAlpha(.8f);
            hifi::screenText(g, getButtonText(), getLocalBounds().reduced(10, 5).withTrimmedRight(20),
                11, colour.withMultipliedAlpha(down ? .8f : 1.f), juce::Justification::centredLeft, 2);
            if (isEnabled())
            {
                const float x = float(getWidth() - 16), y = float(getHeight()) * .5f;
                juce::Path arrow; arrow.startNewSubPath(x - 3, y - 2); arrow.lineTo(x, y + 2); arrow.lineTo(x + 3, y - 2);
                hifi::screenPath(g, arrow, colour, 1.f);
                if (over || hasKeyboardFocus(true))
                { g.setColour(colour.withAlpha(hasKeyboardFocus(true) ? .55f : .22f)); g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1), 3, 1); }
            }
        }
    };
    // The face and the hit area are the same button. In the small preview
    // the preset key returns to its ordinary, raised button presentation.
    class RouteKey final : public juce::TextButton
    {
    public:
        using juce::TextButton::TextButton;
        void setReadout(const juce::String& caption, const juce::String& value)
        {
            if (legend == caption && device == value) return;
            legend = caption; device = value;
            if (display) setTitle(legend + " · " + device);
            repaint();
        }
        void useReadout(bool on)
        {
            if (on == display)
            {
                if (!on && getTitle() != getButtonText()) setTitle(getButtonText());
                return;
            }
            display = on;
            setTitle(on ? legend + " · " + device : getButtonText());
            repaint();
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            if (!display) { juce::TextButton::paintButton(g, over, down); return; }
            const bool active = isEnabled();
            const bool highlight = active && (over || hasKeyboardFocus(true) || down);
            auto face = getLocalBounds().toFloat().reduced(.75f);
            g.setColour(hifi::copper.withAlpha(highlight ? (down ? .19f : .105f) : .02f));
            g.fillRoundedRectangle(face, 3.f);
            g.setColour(highlight ? hifi::copper : hifi::ink.withAlpha(active ? .2f : .065f));
            g.drawRoundedRectangle(face, 3.f, hasKeyboardFocus(true) ? 1.5f : .85f);
            const auto ink = hifi::ink.withMultipliedAlpha(active ? 1.f : .7f);
            auto field = getLocalBounds().reduced(7, 2).withTrimmedRight(active ? 15 : 0);
            if (getHeight() >= 28)
            {
                auto cap = field.removeFromTop(getHeight() >= 36 ? 13 : 10);
                hifi::screenText(g, legend, cap, getHeight() >= 36 ? 10 : 9,
                    highlight ? hifi::copper : ink.withMultipliedAlpha(.74f));
                if (getHeight() >= 36) field.removeFromTop(1);
            }
            hifi::screenText(g, device, field, 13, ink, juce::Justification::centredLeft, field.getHeight() >= 29 ? 2 : 1);
            if (active)
            {
                const float x = float(getWidth()) - 12, y = float(getHeight()) * .5f;
                juce::Path caret;
                caret.startNewSubPath(x - 3.25f, y - 1.5f); caret.lineTo(x, y + 1.5f); caret.lineTo(x + 3.25f, y - 1.5f);
                hifi::screenPath(g, caret, highlight ? hifi::ink : hifi::copper, 1.25f);
            }
        }
    private:
        juce::String legend, device;
        bool display = false;
    };
    class RouteDisplay final : public juce::Label
    {
    public:
        void layoutStages(std::initializer_list<RouteKey*> keys)
        {
            const int count = int(keys.size());
            if (count != stageCount) { stageCount = count; repaint(); }
            int i = 0;
            for (auto* key : keys) key->setBounds(stage(i++).translated(getX(), getY()));
        }
        void paint(juce::Graphics& g) override
        {
            if (stageCount == 0) { juce::Label::paint(g); return; }
            for (int i = 1; i < stageCount; ++i)
            {
                const float x = float(stage(i).getX() - gap / 2), y = float(getHeight()) * .5f;
                juce::Path arrow;
                arrow.startNewSubPath(x - 2, y - 4);
                arrow.lineTo(x + 2, y);
                arrow.lineTo(x - 2, y + 4);
                hifi::screenPath(g, arrow, hifi::copper, 1.3f);
            }
        }
    private:
        juce::Rectangle<int> stage(int i) const
        {
            const auto area = getLocalBounds().reduced(1, getHeight() >= 40 ? 3 : 1);
            const int span = area.getWidth() + gap;
            const int left = i * span / stageCount, right = (i + 1) * span / stageCount - gap;
            return area.withX(area.getX() + left).withWidth(right - left);
        }
        static constexpr int gap = 20;
        int stageCount = 0;
    };
    SystemWiringPanel()
    {
        setComponentID("system-wiring-panel"); setWantsKeyboardFocus(true);
        addAndMakeVisible(input); input.setWantsKeyboardFocus(true);
        addChildComponent(connectionEntry);
        connectionEntry.setComponentID("wiring-auto-entry");
        connectionEntry.setTitle(u("Windows 声音入口"));
        connectionEntry.setColour(juce::Label::textColourId, juce::Colour(0xff39413e));
        connectionEntry.setJustificationType(juce::Justification::centredLeft);
        connectionEntry.setBorderSize(juce::BorderSize<int>(0));
        connectionEntry.setMinimumHorizontalScale(.92f);
        connectionEntry.setFont(juce::Font(juce::FontOptions(16.f)).boldened());
        for (auto* combo : {&physical, &playback, &outputMode})
        { addAndMakeVisible(combo); combo->setWantsKeyboardFocus(true); }
        input.setComponentID("wiring-input"); physical.setComponentID("wiring-output");
        playback.setComponentID("wiring-playback"); outputMode.setComponentID("wiring-mode");
        input.setTitle(u("系统声音接收入口")); physical.setTitle(u("实际耳机或音箱输出"));
        input.setTooltip(u("打开已识别的系统声音入口。也可从菜单手动选择设备。"));
        playback.setTitle(u("录音接收端对应的虚拟播放入口；需要手动核对"));
        outputMode.setTitle(u("输出模式；选择不会启动声音"));
        outputMode.setTextWhenNothingSelected(u("选择输出模式"));
        input.setTextWhenNothingSelected(u("选择系统声音入口"));
        physical.setTextWhenNothingSelected(u("选择耳机、音箱或声卡"));
        addChildComponent(speakerCheck);
        speakerCheck.setComponentID("wiring-speaker-check");
        speakerCheck.setWantsKeyboardFocus(true);
        playback.setTextWhenNothingSelected(u("按驱动说明选择对应播放端"));
        outputMode.addItem(u("共享输出"), 1); outputMode.addItem(u("独占输出"), 2);
        outputMode.addItem(u("共享 RAW"), 3);
        input.onChange = [this]
        { commitEndpointChoice(input, projectedInput, [this](const auto& item) { if (onInput) onInput(item.nativeId, item.flow); }); };
        physical.onChange = [this]
        { commitEndpointChoice(physical, projectedOutput, [this](const auto& item) { if (onOutput && item.flow == EndpointFlow::render) onOutput(item.nativeId); }); };
        outputMode.onChange = [this]
        {
            const int choice = outputMode.getSelectedId();
            juce::Component::SafePointer<SystemWiringPanel> safe(this);
            if (outputMode.isEnabled() && choice > 0 && choice != projectedMode && onMode) onMode(choice);
            if (safe) safe->outputMode.setSelectedId(safe->projectedMode, juce::dontSendNotification);
        };
        playback.onChange = [this]
        {
            commitEndpointChoice(playback, projectedPlayback,
                [this](const auto& item) { if (onPlayback && item.flow == EndpointFlow::render) onPlayback(item.nativeId); });
        };
        addChildComponent(useCurrentOutput);
        useCurrentOutput.setComponentID("wiring-use-current-output"); useCurrentOutput.setWantsKeyboardFocus(true);
        useCurrentOutput.onClick = [this]
        {
            const auto id = suggestedOutputId;
            if (useCurrentOutput.isVisible() && useCurrentOutput.isEnabled() && id.isNotEmpty() && onSuggestedOutput)
                onSuggestedOutput(id, suggestedOutputOrigin);
        };
        choosePreset.setComponentID("wiring-preset"); choosePreset.setWantsKeyboardFocus(true);
        choosePreset.setTooltip(u("在当前接线中选择声音组合，不会开机。"));
        choosePreset.onClick = [this] { if (onChoosePreset) onChoosePreset(); };
        addAndMakeVisible(prepare); prepare.setComponentID("wiring-prepare"); prepare.setWantsKeyboardFocus(true);
        prepare.setTitle(prepare.getButtonText());
        prepare.setTooltip(u("查询当前输出模式的格式和缓冲。准备接线不会开机或更改 Windows 默认输出。F1 打开教程。"));
        preparationHelp = prepare.getTooltip();
        prepare.onClick = [this] { if (onPrepare) onPrepare(); };
        addChildComponent(cancelPreparation);
        cancelPreparation.setComponentID("wiring-cancel-preparation");
        cancelPreparation.setWantsKeyboardFocus(true);
        cancelPreparation.setTooltip(u("取消设备检查，留在当前接线页。也可按 Esc。"));
        addChildComponent(repair);
        repair.setComponentID("wiring-repair");
        repair.setWantsKeyboardFocus(true);
        addChildComponent(listen);
        listen.setComponentID("wiring-start-listening");
        listen.setWantsKeyboardFocus(true);
        listen.setTooltip(u("启动处理，沿用当前 Windows 播放设备。"));
        addChildComponent(connectAndListen);
        addChildComponent(playerOnly);
        playerOnly.setComponentID("wiring-start-player");
        playerOnly.setWantsKeyboardFocus(true);
        playerOnly.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        playerOnly.onStateChange = [this] { refreshStatus(); };
        connectAndListen.onStateChange = listen.onStateChange = playerOnly.onStateChange;
        addChildComponent(previewCable);
        previewCable.setComponentID("wiring-preview-cable");
        previewCable.setWantsKeyboardFocus(true);
        previewCable.setTitle(previewCable.getButtonText());
        previewCable.setTooltip(u("预览 VB-CABLE 到当前输出的接线，不会启动监听或切换 Windows 默认输出。"));
        addChildComponent(selectOnly);
        selectOnly.setComponentID("wiring-select-only");
        selectOnly.setWantsKeyboardFocus(true);
        selectOnly.setTitle(selectOnly.getButtonText());
        selectOnly.setTooltip(u("核对并选用上方的输入与输出，保持停机和当前 Windows 默认输出。"));
        addChildComponent(inputVolumeAlert);
        inputVolumeAlert.setComponentID("wiring-input-windows-volume");
        inputVolumeAlert.setWantsKeyboardFocus(true);
        inputVolumeAlert.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        connectAndListen.setComponentID("wiring-connect-and-listen");
        connectAndListen.setTitle(connectAndListen.getButtonText());
        connectAndListen.setWantsKeyboardFocus(true);
        addChildComponent(stopPlaybackPolicy);
        stopPlaybackPolicy.setComponentID("wiring-stop-destination");
        addChildComponent(windowsPlayback);
        windowsPlayback.setComponentID("wiring-windows-playback");
        windowsPlayback.setWantsKeyboardFocus(true);
        windowsPlayback.setTooltip(u("打开 Windows 声音设置以改回扬声器或耳机。直出绕过机架音量。"));
        addChildComponent(findInput); findInput.setComponentID("wiring-find-installed-input");
        findInput.setWantsKeyboardFocus(true);
        findInput.onClick = [this] { if (onFindInput) onFindInput(); };
        addAndMakeVisible(formatSettings);
        formatSettings.setComponentID("wiring-format-settings");
        formatSettings.setWantsKeyboardFocus(true);
        formatSettings.setTitle(u("显示或收起接收与输出格式"));
        formatSettings.onClick = [this]
        {
            setFormatsExpanded(!formatsExpanded);
        };
        addAndMakeVisible(reception); reception.setComponentID("wiring-input-reception");
        reception.setWantsKeyboardFocus(true); reception.setTitle(u("输入接收请求与格式查询"));
        reception.setButtonText(u("输入请求 · 尚未选择\n选择 INPUT 后显示格式查询")); reception.setEnabled(false);
        reception.onClick = [this] { if (reception.isEnabled() && onReception) onReception(); };
        addChildComponent(receptionRate); receptionRate.setComponentID("wiring-input-rate");
        receptionRate.setWantsKeyboardFocus(true); receptionRate.setTitle(u("独占输入采样率"));
        receptionRate.setTooltip(u("查询当前 PCM 容器支持的输入采样率。选择后重新准备接线。"));
        receptionRate.onClick = [this] { if (receptionRate.isEnabled() && onReceptionRate) onReceptionRate(); };
        for (auto* readout : std::initializer_list<juce::Label*>{&loopbackTarget, &chain, &status})
        {
            addAndMakeVisible(readout); readout->getProperties().set("auraPixelDisplay", true);
            readout->setColour(juce::Label::textColourId, hifi::ink);
        }
        loopbackTarget.setComponentID("wiring-exact-loopback-target");
        chain.setComponentID("wiring-chain"); status.setComponentID("wiring-state");
        chain.setTitle(u("明确选择的系统声音路线")); status.setTitle(u("系统接线准备状态"));
        chain.setInterceptsMouseClicks(false, false);
        // Keep each key attached to the same selector, even if the cable
        // unfolds between a key press and the queued JUCE click.
        auto attach = [this](RouteKey& key, juce::ComboBox& target, const char* id)
        {
            key.setComponentID(id);
            key.setWantsKeyboardFocus(true);
            key.useReadout(true);
            key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            addChildComponent(key);
            key.onClick = [this, &key, &target]
            {
                if (!key.isShowing() || !key.isEnabled() || !target.isShowing() || !target.isEnabled()
                    || target.isPopupActive() || key.isCurrentlyBlockedByAnotherModalComponent()) return;
                if (&target == &input && ((input.customPopupVisible && input.customPopupVisible())
                    || (input.lookupPending && input.lookupPending()))) return;
                const juce::Component::SafePointer<juce::ComboBox> safe(&target);
                target.grabKeyboardFocus();
                if (safe && safe->isShowing() && safe->isEnabled()) safe->showPopup();
            };
        };
        attach(routePlayback, playback, "wiring-route-playback");
        attach(routeInput, input, "wiring-route-input");
        addAndMakeVisible(choosePreset);
        choosePreset.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        attach(routeOutput, physical, "wiring-route-output");
    }
    ~SystemWiringPanel() override
    {
        // The status display is destroyed before the keys that can lose focus.
        playerOnly.onStateChange = nullptr;
        connectAndListen.onStateChange = nullptr;
        listen.onStateChange = nullptr;
    }
    void setFormatsExpanded(bool expanded)
    {
        if (formatsExpanded == expanded) return;
        formatsExpanded = expanded;
        updateFormatPresentation();
        if (onFormatsChanged) onFormatsChanged();
    }
    bool outputFormatControlsVisible() const noexcept { return formatsExpanded; }
    bool hasPrimaryRepair() const noexcept { return repairIsPrimary; }
    bool showsListenPreview() const noexcept { return listenPreview && !formatsExpanded; }
    bool outputChoiceSettled() const noexcept
    { return physical.getSelectedId() == projectedOutput && outputMode.getSelectedId() == projectedMode; }
    bool showsConnectionPreview() const noexcept { return showsListenPreview() && connectionPreview; }
    bool usesInlineRoute() const noexcept { return showsListenPreview() && getWidth() >= 640 && getHeight() >= 230; }
    // Presentation only. Keep the selected endpoints, stop behaviour, level
    // warning and the original guarded confirmation button together.
    bool canFoldConnection() const noexcept
    {
        return reviewAvailable && usesInlineRoute() && showsConnectionPreview() && getWidth() >= selectorWidth
            && getHeight() >= 276 && routeEntryName.isNotEmpty() && !inputVolumeAlert.isVisible()
            && !playback.isVisible() && connectAndListen.isVisible()
            && !repair.isVisible() && !cancelPreparation.isVisible() && !windowsPlayback.isVisible()
            && !prepare.isVisible() && !findInput.isVisible() && !useCurrentOutput.isVisible();
    }
    bool foldedConnection() const noexcept { return !fullConnection && canFoldConnection(); }
    void setConnectionMuted(bool muted)
    {
        connectionMuted = muted;
        updateConnectionLabel();
    }
    void updateConnectionLabel()
    {
        const auto caption = foldedConnection() ? u(connectionMuted ? "静音连接" : "连接系统声音")
            : u(connectionMuted ? "静音接通 Windows" : "接通 Windows 并监听");
        if (connectAndListen.getButtonText() != caption)
        {
            connectAndListen.setButtonText(caption);
            connectAndListen.setTitle(caption);
            if (foldedConnection())
                connectAndListen.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff764d2d));
            else
                connectAndListen.removeColour(juce::TextButton::buttonColourId);
        }
    }
    void setConnectionReview(bool available, bool full)
    {
        if (reviewAvailable == available && fullConnection == full) return;
        reviewAvailable = available;
        fullConnection = full;
        resized(); repaint();
    }
    // Resolve this after the owner has projected all actions. Reuse the geometry
    // only; the selected endpoints still use the normal connection checks.
    void setSelectedConnectionLayout(bool eligible)
    {
        const bool selected = eligible && !formatsExpanded && !listenPreview && projectedInput != 0 && projectedOutput != 0
            && (!captureInput || foldPairedPlayback) && !modeNeedsChoice && nextControl == &prepare
            && connectAndListen.isVisible() && stopPlaybackPolicy.isVisible()
            && !listen.isVisible() && !prepare.isVisible() && !cancelPreparation.isVisible()
            && !findInput.isVisible() && !useCurrentOutput.isVisible() && !repair.isVisible() && !windowsPlayback.isVisible();
        if (selectedConnectionLayout == selected) return;
        selectedConnectionLayout = selected;
        resized();
        repaint();
    }
    bool usesSelectorRow() const noexcept
    {
        return !formatsExpanded && !listenPreview && getWidth() >= selectorWidth
            && getHeight() >= connectionHeight;
    }
    bool usesSelectedConnectionLayout() const noexcept { return selectedConnectionLayout && usesSelectorRow(); }
    int faceHeight(int width, int roomAboveMonitor = 332) const noexcept
    {
        if (formatsExpanded) return 540;
        // While the installed input scan is running, reserve the same
        // plate and monitor positions as the verified connection preview.
        if (showsListenPreview() || ((selectedConnectionLayout || !hasSelectedEndpoint) && width >= selectorWidth))
            return connectionHeight;
        // Widening a short desk must never make the volume controls vanish.
        return width >= selectorWidth ? juce::jlimit(connectionHeight, 332, roomAboveMonitor) : 438;
    }
    std::array<juce::Rectangle<int>, 3> outputFormatControlBounds() const
    {
        constexpr int margin = 44, gap = 12, height = 34;
        const int top = spacingForHeight(208, 254);
        const int width = juce::jmax(1, (getWidth() - 2 * margin - 2 * gap) / 3);
        return {{{margin, top, width, height}, {margin + width + gap, top, width, height},
                 {margin + 2 * (width + gap), top, width, height}}};
    }

    enum class FirstRoute { detailed, chooseInput, chooseOutput, queryingOutput, ready, connect, player, checking };
    // Menu choices and recommendations are previews. Never persist them as bound receivers.
    struct InputPreview { juce::String playback, receiver, originalOutput; };
    std::optional<InputPreview> previewInput;
    struct StatusText { juce::String caption, tooltip; };
    void setStatus(const StatusText& text)
    {
        standardStatus = text;
        refreshStatus();
    }
    void offerCablePreview(bool show)
    {
        if (offerPreview == show) return;
        offerPreview = show;
        resized();
        repaint();
    }
    void setPlayerOption(bool available, const StatusText& text)
    {
        playerStatus = text;
        playerOnly.setTooltip(text.tooltip);
        if (offerPlayer != available)
        {
            offerPlayer = available;
            resized();
        }
        refreshStatus();
    }
    void refreshStatus()
    {
        const bool preview = offerPlayer && playerOnly.isVisible() && playerOnly.isEnabled()
            && (playerOnly.isMouseOverOrDragging() || (playerOnly.hasKeyboardFocus(false)
                && !connectAndListen.isMouseOver() && !listen.isMouseOver()));
        if (preview != previewPlayer)
        {
            const auto old = nextControlCueBounds();
            previewPlayer = preview;
            const auto current = nextControlCueBounds();
            if (!old.isEmpty()) repaint(old.expanded(1));
            if (!current.isEmpty()) repaint(current.expanded(1));
        }
        const auto& text = previewPlayer ? playerStatus : standardStatus;
        status.setText(text.caption, juce::dontSendNotification);
        status.setTooltip(text.tooltip);
    }
    void setInputVolumeAlert(const juce::String& caption, const juce::String& device, bool enabled)
    {
        const bool visible = caption.isNotEmpty() && (!findInput.isVisible() || suggestedPairInActionRow);
        inputVolumeAlert.setEnabled(visible && enabled);
        if (visible && (caption != inputVolumeAlert.getButtonText() || device != volumeDeviceName))
        {
            volumeDeviceName = device;
            inputVolumeAlert.setButtonText(caption);
            const auto title = device + u(" · ") + caption + u(" · 打开 Windows 音量混合器");
            inputVolumeAlert.setTitle(title);
            inputVolumeAlert.setTooltip(title + u("。请核对入口音量和播放器去向。YourRack 不会更改系统音量。"));
        }
        if (visible == inputVolumeAlert.isVisible()) return;
        inputVolumeAlert.setVisible(visible);
        repaint(input.getBounds().translated(0, -36).withHeight(36));
    }
    StatusText update(const std::vector<AudioEndpoint>& endpoints, int inputId, int outputId, int modeId,
                const juce::String& playbackId, const juce::String& presetName, bool editable, bool prepared, const juce::String& state,
                const juce::String& inputUnavailable = {}, const juce::String& outputUnavailable = {},
                bool explicitNotice = false, bool presetAvailable = true, const juce::String& currentDefault = {},
                bool preparing = false, const juce::StringArray& knownVirtualOutputs = {}, const juce::String& ingressName = {},
                bool directOnPrepare = false, const juce::String& previousListeningOutput = {}, const juce::String& repairStatus = {},
                bool inputSearchPending = false, bool foldPair = false, bool ingressAlreadyInUse = true,
                bool offerIngressHelp = false, const WiringOutputSuggestion& alternative = {}, bool knownIngressUnavailable = false,
                const juce::StringArray& receiverReturns = {}, const juce::String& disconnectedOutput = {},
                const juce::StringArray& silentSinkIds = {}, const juce::String& quickOutputName = {},
                const juce::String& quickRole = {}, bool renderCatalogFailed = false,
                const std::array<juce::String, 2>& splitWindowsDefaults = {}, bool chooseInstalledInput = false,
                FirstRoute route = FirstRoute::detailed, const juce::String& presetLevel = {})
    {
        const bool checkingPreview = route == FirstRoute::checking;
        const bool needsInput = route == FirstRoute::chooseInput;
        const bool needsOutput = route == FirstRoute::chooseOutput;
        const bool queryingOutput = route == FirstRoute::queryingOutput;
        const bool preview = route != FirstRoute::detailed;
        // This projection is polled while a popup choice may still be in
        // flight. Compare its actual inputs, without building a UTF-8 copy
        // of every Windows device name and id for each unchanged frame.
        const bool catalogChanged = catalog.input != inputId || catalog.output != outputId
            || catalog.current != currentDefault || catalog.playback != playbackId
            || catalog.virtuals != knownVirtualOutputs || catalog.returns != receiverReturns
            || catalog.silentSinks != silentSinkIds || catalog.roles != splitWindowsDefaults
            || !std::equal(endpoints.begin(), endpoints.end(), catalog.devices.begin(), catalog.devices.end(),
                [](const AudioEndpoint& a, const AudioEndpoint& b)
                {
                    return a.flow == b.flow && a.hardwareBacked == b.hardwareBacked && a.id == b.id && a.name == b.name;
                });
        if (catalogChanged)
        {
            catalog = {endpoints, inputId, outputId, currentDefault, playbackId,
                       knownVirtualOutputs, receiverReturns, silentSinkIds, splitWindowsDefaults};
            for (auto& item : endpointItems) item.active = false;
            input.setPlaybackCaption(0, {});
            input.clear(juce::dontSendNotification); physical.clear(juce::dontSendNotification); playback.clear(juce::dontSendNotification);
            struct OutputChoice { int id; juce::String name; bool conflicts; bool inputOnly = false; };
            std::vector<OutputChoice> hardwareOutputs, otherOutputs, virtualOutputs;
            std::array<std::optional<OutputChoice>, 2> windowsOutputs;
            std::optional<OutputChoice> currentPlayback;
            for (size_t i = 0; i < endpoints.size(); ++i)
            {
                const auto& endpoint = endpoints[i]; const auto nativeId = juce::String(endpoint.id.c_str());
                if (nativeId.isEmpty()) continue;
                auto found = std::find_if(endpointItems.begin(), endpointItems.end(), [&](const auto& item)
                    { return item.flow == endpoint.flow && item.nativeId.equalsIgnoreCase(nativeId); });
                if (found == endpointItems.end())
                { endpointItems.push_back({nextItemId++, nativeId, endpoint.flow, true}); found = std::prev(endpointItems.end()); }
                else found->active = true;
                const int id = found->itemId;
                const auto name = juce::String(endpoint.name.c_str());
                input.addItem(name + u(endpoint.flow == EndpointFlow::capture ? " · 接收端" : " · 回采"), id);
                if (endpoint.flow == EndpointFlow::render)
                {
                    const bool conflicts = int(i) + 1 == inputId || nativeId.equalsIgnoreCase(playbackId) || receiverReturns.contains(nativeId, true);
                    if (silentSinkIds.contains(nativeId, true)) virtualOutputs.push_back({id, name, true, true});
                    else if (knownVirtualOutputs.contains(nativeId, true)) virtualOutputs.push_back({id, name, conflicts});
                    else if (endpoint.hardwareBacked && nativeId.equalsIgnoreCase(currentDefault) && !conflicts)
                        windowsOutputs[0] = OutputChoice{id, name, false};
                    else if (endpoint.hardwareBacked && !conflicts && nativeId.equalsIgnoreCase(splitWindowsDefaults[0]))
                        windowsOutputs[0] = OutputChoice{id, name + u(" · 常规"), false};
                    else if (endpoint.hardwareBacked && !conflicts && nativeId.equalsIgnoreCase(splitWindowsDefaults[1]))
                        windowsOutputs[1] = OutputChoice{id, name + u(" · 媒体"), false};
                    else if (endpoint.hardwareBacked) hardwareOutputs.push_back({id, name, conflicts});
                    else if (!conflicts && nativeId.equalsIgnoreCase(currentDefault))
                        currentPlayback = OutputChoice{id, name, false};
                    else otherOutputs.push_back({id, name, conflicts});
                    if (int(i) + 1 != outputId && int(i) + 1 != inputId) playback.addItem(name, id);
                }
            }
            const auto appendOutputs = [&](juce::PopupMenu& menu, const auto& choices)
            {
                for (const auto& [id, name, conflicts, inputOnly] : choices)
                    menu.addItem(id, name + u(inputOnly ? " · 仅输入" : conflicts ? " · 当前入口" : ""), !conflicts);
            };
            auto& outputMenu = *physical.getRootMenu();
            const bool hasWindowsOutput = windowsOutputs[0] || windowsOutputs[1];
            if (hasWindowsOutput)
            {
                physical.addSectionHeading(u("Windows 当前硬件输出"));
                for (const auto& choice : windowsOutputs)
                    if (choice) physical.addItem(choice->name, choice->id);
            }
            if (!hardwareOutputs.empty()) physical.addSectionHeading(u("硬件输出"));
            appendOutputs(outputMenu, hardwareOutputs);
            // A Windows default with an unidentified bus can also be a
            // virtual device. Show its role below verified hardware, without
            // qualifying it for shortcuts, selection or automatic routing.
            if (currentPlayback)
            {
                physical.addSectionHeading(u("Windows 当前播放设备"));
                physical.addItem(currentPlayback->name, currentPlayback->id);
            }
            const bool hasHardwareChoice = hasWindowsOutput || std::any_of(hardwareOutputs.begin(), hardwareOutputs.end(),
                [](const auto& choice) { return !choice.conflicts; });
            juce::PopupMenu additional;
            auto& additionalMenu = hasHardwareChoice ? additional : outputMenu;
            if (!otherOutputs.empty() && !hasHardwareChoice) additionalMenu.addSectionHeader(u("其他播放设备"));
            appendOutputs(additionalMenu, otherOutputs);
            if (!virtualOutputs.empty()) additionalMenu.addSectionHeader(u("已识别的虚拟播放端"));
            appendOutputs(additionalMenu, virtualOutputs);
            if (additional.getNumItems()) outputMenu.addSubMenu(u("其他播放设备"), additional);
        }
        const auto selected = [&](int id) -> const AudioEndpoint*
        { return id > 0 && size_t(id) <= endpoints.size() ? &endpoints[size_t(id - 1)] : nullptr; };
        const auto* source = selected(inputId); const auto* selectedOutput = selected(outputId);
        const auto* output = selectedOutput && selectedOutput->flow == EndpointFlow::render ? selectedOutput : nullptr;
        // A verified cable has different playback and receiver names. Keep showing
        // the Windows end the listener chose while the receiver is being bound.
        if (!checkingPreview)
        {
            input.setTextWhenNothingSelected(inputSearchPending ? u("正在查找入口…")
                : needsInput ? u("选择系统入口")
                : preview ? ingressName : inputUnavailable.isNotEmpty() ? inputUnavailable
                : chooseInstalledInput ? u("选择已安装的入口") : u("选择系统声音入口"));
            physical.setTextWhenNothingSelected(preview && !needsOutput ? quickOutputName
                : outputUnavailable.isNotEmpty() ? outputUnavailable : u("选择耳机、音箱或声卡"));
        }
        const auto itemId = [&](const juce::String& nativeId, EndpointFlow flow)
        {
            for (const auto& item : endpointItems)
                if (item.active && item.flow == flow && item.nativeId.equalsIgnoreCase(nativeId)) return item.itemId;
            return 0;
        };
        const auto project = [catalogChanged](juce::ComboBox& combo, int& selectedId, int id)
        {
            if (catalogChanged || selectedId != id) combo.setSelectedId(id, juce::dontSendNotification);
            selectedId = id;
        };
        // ComboBox delivers its popup choice asynchronously. An unchanged
        // owner refresh must leave that choice in place until onChange runs.
        const bool outputVisibilityChanged = (projectedOutput != 0) != (output && !checkingPreview);
        hasSelectedEndpoint = source || output;
        project(input, projectedInput, source && !checkingPreview ? itemId(juce::String(source->id.c_str()), source->flow) : 0);
        project(physical, projectedOutput, output && !checkingPreview ? itemId(juce::String(output->id.c_str()), EndpointFlow::render) : 0);
        if (modeId != projectedMode)
        {
            projectedMode = modeId;
            outputMode.setSelectedId(modeId, juce::dontSendNotification);
        }
        int targetId = itemId(playbackId, EndpointFlow::render);
        const bool unresolvedPlayback = source && source->flow == EndpointFlow::capture && playbackId.isNotEmpty() && targetId == 0;
        const bool playbackOffline = unresolvedPlayback && !renderCatalogFailed;
        const auto offlinePlayback = u("原配对播放端已离线");
        const auto playbackLabel = renderCatalogFailed ? u("播放端查询失败")
            : playbackOffline ? offlinePlayback : u("按驱动说明选择对应播放端");
        playback.setTextWhenNothingSelected(playbackLabel);
        if (playback.indexOfItemId(targetId) < 0) targetId = 0;
        project(playback, projectedPlayback, targetId);
        const bool newCaptureInput = source && source->flow == EndpointFlow::capture;
        const bool outputIsPlaybackTarget = newCaptureInput && output
            && (playbackId.equalsIgnoreCase(juce::String(output->id.c_str())) || receiverReturns.contains(juce::String(output->id.c_str()), true));
        const bool hidePairedPlayback = newCaptureInput && foldPair && targetId > 0 && !outputIsPlaybackTarget;
        const bool geometryChanged = captureInput != newCaptureInput || hidePairedPlayback != foldPairedPlayback;
        captureInput = newCaptureInput;
        foldPairedPlayback = hidePairedPlayback;
        loopbackTarget.setText(source ? juce::String(source->name.c_str()) + u(" · 与回采入口相同") : u("选择入口后显示"), juce::dontSendNotification);
        const auto name = [](const AudioEndpoint* endpoint)
        { return endpoint ? juce::String(endpoint->name.c_str()) : u("尚未选择"); };
        const auto suggestionFor = [&](const juce::String& id, bool requireHardware, bool returning = false)
        {
            if (!editable || !source || (captureInput && !targetId) || id.isEmpty()
                || (returning ? output && id.equalsIgnoreCase(juce::String(output->id.c_str())) : prepared || output)
                || id.equalsIgnoreCase(juce::String(source->id.c_str())) || id.equalsIgnoreCase(playbackId)
                || knownVirtualOutputs.contains(id, true) || receiverReturns.contains(id, true)) return endpoints.end();
            return std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint)
            {
                return endpoint.flow == EndpointFlow::render && (!requireHardware || endpoint.hardwareBacked)
                    && id.equalsIgnoreCase(juce::String(endpoint.id.c_str()));
            });
        };
        const auto previous = suggestionFor(previousListeningOutput, false);
        using SuggestionSource = WiringOutputSuggestion::Source;
        const auto returning = suggestionFor(disconnectedOutput, false, true);
        auto suggested = returning != endpoints.end() ? returning : previous;
        auto origin = returning != endpoints.end() ? SuggestionSource::reconnected : SuggestionSource::previous;
        if (suggested == endpoints.end())
        {
            suggested = suggestionFor(currentDefault, true);
            origin = SuggestionSource::windowsDefault;
            if (suggested == endpoints.end())
            {
                suggested = suggestionFor(alternative.id, true);
                origin = alternative.origin;
            }
        }
        const bool offerOutput = !checkingPreview && suggested != endpoints.end();
        const bool offerChanged = offerOutput != useCurrentOutput.isVisible();
        suggestedOutputId = offerOutput ? juce::String(suggested->id.c_str()) : juce::String();
        suggestedOutputOrigin = origin;
        if (offerOutput)
        {
            const auto caption = u(origin == SuggestionSource::reconnected ? "切回 " : "使用 ") + name(&*suggested);
            useCurrentOutput.setButtonText(caption);
            const char* context = "上次成功使用的听音输出 · ";
            switch (origin)
            {
                case SuggestionSource::previous: break;
                case SuggestionSource::reconnected: context = "原听音设备已重新连接 · "; break;
                case SuggestionSource::windowsDefault: context = "当前 Windows 常规和媒体输出 · "; break;
                case SuggestionSource::windowsConsole: context = "Windows 常规播放仍使用 · "; break;
                case SuggestionSource::windowsMedia: context = "Windows 媒体播放仍使用 · "; break;
                case SuggestionSource::soleHardware: context = "当前识别到的硬件输出 · "; break;
            }
            useCurrentOutput.setTitle(u(context) + name(&*suggested));
            useCurrentOutput.setTooltip(u(context) + name(&*suggested));
        }
        useCurrentOutput.setEnabled(offerOutput);
        useCurrentOutput.setVisible(offerOutput);
        if (offerChanged) repaint();
        const auto* targetItem = activeItem(targetId);
        const auto targetEndpoint = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint)
            { return targetItem && endpoint.flow == EndpointFlow::render && targetItem->nativeId.equalsIgnoreCase(juce::String(endpoint.id.c_str())); });
        const auto target = unresolvedPlayback ? playbackLabel
            : captureInput ? name(targetEndpoint != endpoints.end() ? &*targetEndpoint : nullptr) : name(source);
        const auto arrow = u("  →  ");
        const auto sound = presetName.isNotEmpty() ? presetName : u(directOnPrepare ? "直通（待准备）" : "声音预设");
        const bool previewWiring = !source && ingressName.isNotEmpty() && (needsOutput || quickOutputName.isNotEmpty());
        const bool pairActionBelowRoute = checkingPreview || (previewWiring && !offerIngressHelp && !renderCatalogFailed);
        const bool pairActionMoved = suggestedPairInActionRow != pairActionBelowRoute;
        suggestedPairInActionRow = pairActionBelowRoute;
        const auto outputName = needsOutput ? u("选择听音设备") : previewWiring ? quickOutputName : name(output);
        pairedPlaybackName = foldPairedPlayback && !checkingPreview && !renderCatalogFailed && targetEndpoint != endpoints.end()
            ? juce::String(targetEndpoint->name.c_str()) : juce::String();
        const auto destination = arrow + sound + arrow + outputName;
        const auto exactRoute = previewWiring ? ingressName + destination
            : (captureInput ? target + arrow : juce::String()) + name(source) + destination;
        chain.setText(foldPairedPlayback ? u("Windows  →  ") + target + destination : exactRoute, juce::dontSendNotification);
        chain.setTooltip(exactRoute);
        routeEntryCaption = quickRole.isNotEmpty() ? u("Windows ") + quickRole
            : u(previewWiring ? "Windows 播放端 · 待确认" : "Windows 播放端");
        routeReceiverName = name(source);
        routeEntryName = previewWiring ? ingressName : !source && !checkingPreview ? u("选择系统入口") : target;
        if (connectionEntry.getText() != routeEntryName)
        {
            connectionEntry.setText(routeEntryName, juce::dontSendNotification);
            connectionEntry.setTooltip(u("Windows 入口   ·   ") + routeEntryName + u("\n可在「更多连接选项」中更换入口"));
        }
        routePlayback.setReadout(routeEntryCaption, target);
        routePlayback.setTooltip(target + u("\n选择配对的 Windows 播放端"));
        routeInput.setTooltip((captureInput ? target + u("  →  ") + name(source)
            : previewWiring ? ingressName : target) + u("\n选择系统声音入口"));
        choosePreset.setReadout(u("声音组合"), sound);
        routeOutput.setReadout(u(previewWiring ? "听音输出 · 待确认" : "听音输出"),
            !output && !previewWiring && !checkingPreview ? u("选择听音设备") : outputName);
        routeOutput.setTooltip(outputName + u("\n选择耳机、扬声器或 DAC"));
        juce::String issue;
        nextControl = &prepare;
        const bool outputModeMissing = modeId < 1 || modeId > 3;
        // Keep the original role-change disclosure through the cancellable check.
        const bool connection = needsInput || route == FirstRoute::connect || (queryingOutput && !ingressAlreadyInUse)
            || (checkingPreview && connectionPreview);
        const bool previewChanged = listenPreview != preview || connectionPreview != connection;
        connectionPreview = connection;
        listenPreview = preview;
        offerSelectionOnly = route == FirstRoute::connect;
        selectOnly.setVisible(!foldedConnection() && offerSelectionOnly && usesInlineRoute());
        const bool useInstalled = ingressName.isNotEmpty();
        // The input field already opens the complete, verified menu. Give a
        // separate button only to an action that the field cannot perform.
        const bool shortcutVisible = !connection && !checkingPreview && !needsOutput && !queryingOutput
            && (useInstalled || offerIngressHelp);
        const auto inputAction = u(offerIngressHelp ? (knownIngressUnavailable ? "检查已安装入口…" : "添加系统入口…")
            : quickOutputName.isNotEmpty() ? (preview ? (presetAvailable ? "用预设开始监听" : "用直通开始监听")
                : ingressAlreadyInUse ? "沿用当前接线" : "选用入口与输出")
            : ingressAlreadyInUse ? "沿用 Windows 入口" : "选用已安装入口");
        findInput.setButtonText(inputAction);
        findInput.setTitle(inputAction);
        findInput.setTooltip(offerIngressHelp ? u(knownIngressUnavailable ? "在 Windows 声音面板检查现有入口，再回到接线页刷新。"
            : "查看可用的虚拟入口及安装后如何刷新。")
            : !useInstalled ? juce::String()
            : quickOutputName.isNotEmpty() ? ingressName + u(" → ") + quickOutputName
                + (preview ? (presetAvailable ? u(" · ") + presetName + u(" · ") + presetLevel : u(" · 直通 −30 dB")) : juce::String())
            : u(ingressAlreadyInUse ? "沿用当前 Windows 播放入口 · " : "选择已安装的系统声音入口 · ") + ingressName);
        if (findInput.isVisible() != shortcutVisible) repaint();
        findInput.setVisible(shortcutVisible);
        if (renderCatalogFailed)
        {
            nextControl = &physical;
            issue = u("未能查询 Windows 播放设备。请点「刷新设备」重试。");
        }
        else if (!source)
        {
            nextControl = needsOutput || queryingOutput ? static_cast<juce::Component*>(&physical)
                : shortcutVisible ? static_cast<juce::Component*>(&findInput) : &input;
            issue = needsInput ? (previewInput ? u("接线已变化，请重新选择输入。") : u("选一个入口接收电脑声音。接通前仍从原设备播放。"))
                : needsOutput ? u("Windows 已接到入口。请选择听音设备。")
                : queryingOutput ? u("正在查询所选设备的输出格式和缓冲…")
                : inputSearchPending ? u("正在查找音频入口…")
                : useInstalled
                ? quickRole.isNotEmpty() ? u("仅处理 Windows ") + quickRole + u("声音")
                : connection ? u("接通 Windows 会切换默认输出。") + (presetAvailable ? presetLevel : u("直通 −30 dB"))
                : preview ? u("Windows 已接到入口。") + (presetAvailable ? presetLevel : u("直通以 −30 dB 开始"))
                    + u("。\n停止后，送入机架的声音会中断。")
                : previewWiring ? u(ingressAlreadyInUse ? "接线待确认" : "确认入口与听音设备。")
                    : u(ingressAlreadyInUse ? "当前入口 · " : "已安装入口 · ") + ingressName
                : offerIngressHelp ? u(knownIngressUnavailable ? "已识别到虚拟驱动，当前没有可确认的入口。"
                    : "未识别到已安装的系统声音入口。")
                : chooseInstalledInput ? u(output ? "选择虚拟声卡接收电脑声音。已选的输出会保留。"
                    : "输入选虚拟声卡，输出选耳机、音箱或声卡。接通前不会切换播放设备。")
                : inputUnavailable.isNotEmpty() ? inputUnavailable + u("\n重新连接后刷新设备，或选择其他输入。")
                : output ? u("请选择系统声音入口，例如虚拟声卡。\n已选的听音设备会保留在「输出」。")
                : u("请选择系统声音入口，例如虚拟声卡。\n在右侧「输出」选择耳机、音箱或声卡。");
        }
        else if (playbackOffline)
        {
            nextControl = &playback;
            issue = offlinePlayback + u("。重新连接后点「刷新设备」，再准备接线。");
        }
        else if (captureInput && targetId == 0 && !outputIsPlaybackTarget)
        {
            nextControl = &playback;
            issue = u("请选择 Windows 播放端。\n虚拟播放端和接收端要属于同一条虚拟线缆。");
        }
        else if (!output)
        {
            nextControl = offerOutput ? static_cast<juce::Component*>(&useCurrentOutput) : &physical;
            issue = outputUnavailable.isNotEmpty() ? outputUnavailable + u(offerOutput
                ? "\n可以选用当前可用的听音设备。"
                : "\n重新连接原设备，或在「输出」中选择其他听音设备。")
                : u("在「输出」中选择耳机、扬声器或 DAC。");
        }
        else if (silentSinkIds.contains(juce::String(output->id.c_str()), true))
        {
            nextControl = &physical;
            issue = u("YourRack 虚拟设备只用于输入。请选择实际听音的耳机、扬声器或 DAC。");
        }
        else if (outputIsPlaybackTarget || juce::String(source->id.c_str()).equalsIgnoreCase(juce::String(output->id.c_str())))
        {
            nextControl = &physical;
            issue = u(captureInput ? "声音会回送到当前线缆。请把「输出」改为耳机、扬声器或 DAC。"
                : "输入与输出是同一设备，会形成反馈。请在「输出」中选择另一台设备。");
        }
        else if (outputModeMissing)
        {
            nextControl = &outputMode;
            issue = u("请选择输出模式：共享、独占或共享 RAW。");
        }
        else if (!presetAvailable && !directOnPrepare)
        {
            nextControl = &choosePreset;
            issue = u("请先选择声音预设。");
        }
        // Keep the next step on the panel when a previous operation also left a notice.
        const bool needsChoice = editable && !prepared && issue.isNotEmpty();
        const bool primaryRepair = editable && !prepared && issue.isEmpty() && repairStatus.isNotEmpty();
        const bool actionLayoutChanged = primaryRepair != repairIsPrimary;
        repairIsPrimary = primaryRepair;
        const auto shown = needsChoice ? issue : primaryRepair ? repairStatus : state;
        const bool includeDetail = (primaryRepair || (needsChoice && explicitNotice)) && state.isNotEmpty() && state != shown;
        input.setEnabled(editable && !checkingPreview);
        for (auto* combo : {&physical, &playback, &outputMode}) combo->setEnabled(editable && !checkingPreview);
        prepare.setEnabled(editable && issue.isEmpty() && !repairIsPrimary);
        choosePreset.setEnabled(editable && !checkingPreview);
        routeInput.setEnabled(input.isEnabled());
        routePlayback.setEnabled(playback.isEnabled());
        routeOutput.setEnabled(physical.isEnabled());
        if (!checkingPreview)
        {
            const auto presetLabel = presetAvailable && presetName.isNotEmpty() ? presetName
                : u(preview ? "直通" : directOnPrepare ? "直通（无效果）" : "选择声音预设");
            choosePreset.setButtonText(presetLabel + u("  ▾"));
            if (!chain.isVisible()) choosePreset.useReadout(false);
        }
        choosePreset.setTooltip((presetAvailable ? presetName + "\n" : juce::String())
            + u("可选择声音预设，也可打开含设备接线的听音配置。"));
        const bool useDirect = !presetAvailable && directOnPrepare;
        prepare.setTooltip((editable && issue.isNotEmpty() ? issue + "\n" : juce::String())
            + (useDirect ? u("建立低音量的直通预设，开始监听后可用输出旋钮调整。") : juce::String()) + preparationHelp);
        prepare.setButtonText(u(preparing ? "正在准备接线…" : prepared ? "重新准备接线"
            : useDirect ? "检查接线" : "准备接线"));
        prepare.setTitle(prepare.getButtonText());
        const bool modeVisibilityChanged = modeNeedsChoice != outputModeMissing;
        modeNeedsChoice = outputModeMissing;
        updateFormatPresentation(geometryChanged || modeVisibilityChanged || outputVisibilityChanged
            || actionLayoutChanged || pairActionMoved || previewChanged);
        return {shown, includeDetail ? shown + "\n" + state : shown};
    }

    void focusNextControl()
    {
        auto* target = cueControl ? cueControl : nextControl;
        if (target && target->isShowing() && target->isEnabled())
            target->grabKeyboardFocus();
    }
    void focusNextControlAfterChoice()
    {
        // A held selection key must not repeat into the listening action.
        if (!juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::returnKey)
            && !juce::KeyPress::isKeyCurrentlyDown(juce::KeyPress::spaceKey))
            focusNextControl();
    }
    juce::Rectangle<int> nextControlCueBounds() const
    {
        if (playerHasCue()) return playerOnly.getBounds().expanded(3);
        return cueControl ? cueControl->getBounds().expanded(3) : juce::Rectangle<int>{};
    }
    void showNextControlCue(bool active, bool offerPreparationRetry = false)
    {
        auto* target = nextControl != &useCurrentOutput && nextControl != &physical
            && !(offerPreparationRetry && nextControl == &prepare)
            && repair.isVisible() && repair.isEnabled()
            ? static_cast<juce::Component*>(&repair) : nextControl;
        if (listen.isVisible()) target = &listen;
        if (connectAndListen.isVisible()) target = &connectAndListen;
        // If Windows would send silence, direct the next key to the mixer
        // before offering to change the default playback device.
        if (target == &connectAndListen && showsConnectionPreview()
            && inputVolumeAlert.isVisible() && inputVolumeAlert.isEnabled()) target = &inputVolumeAlert;
        if (previewCable.isVisible()) target = &previewCable;
        if (!active || !target || !target->isVisible() || !target->isEnabled()) target = nullptr;
        if (target == cueControl) return;
        // The read-only Windows level can arrive a tick after the preview
        // was focused. Move that focus off the default-device action only,
        // leaving a user who has already moved to a different control alone.
        const bool redirect = target == &inputVolumeAlert && cueControl == &connectAndListen
            && connectAndListen.hasKeyboardFocus(false) && !inputVolumeAlert.isCurrentlyBlockedByAnotherModalComponent();
        const auto old = nextControlCueBounds();
        cueControl = target;
        if (!old.isEmpty()) repaint(old);
        const auto current = nextControlCueBounds();
        if (!current.isEmpty()) repaint(current);
        if (usesSelectorRow()) repaint(selectorLampBounds());
        if (redirect) focusNextControlAfterChoice();
    }
    void setReceptionView(const juce::String& caption, const juce::String& detail, bool editable, const juce::String& rateCaption)
    {
        reception.setButtonText(caption); reception.setTooltip(detail); reception.setDescription(detail);
        reception.setEnabled(editable);
        const bool separateRate = rateCaption.isNotEmpty();
        const bool layoutChanged = separateRate != showReceptionRate;
        showReceptionRate = separateRate;
        receptionRate.setButtonText(rateCaption);
        receptionRate.setEnabled(editable && separateRate);
        if (layoutChanged) updateFormatPresentation();
    }
    void resized() override
    {
        const int margin = 44, gap = 28, column = juce::jmax(1, (getWidth() - 2 * margin - gap) / 2);
        const auto placeSpeakerKey = [this]
        {
            speakerCheck.setBounds(physical.getRight() - 106, physical.getY() - 32, 106, 26);
        };
        selectOnly.setVisible(!foldedConnection() && offerSelectionOnly && usesInlineRoute());
        previewCable.setVisible(offerPreview && usesInlineRoute());
        const bool brief = foldedConnection();
        // Only an existing recommendation can enter this view. Keep the
        // Windows end visible as a readout. Its actual selector stays in
        // More Options, with the same ID and deferred selection callback.
        input.setVisible(!brief);
        connectionEntry.setVisible(brief);
        stopPlaybackPolicy.setInline(brief);
        updateConnectionLabel();
        const bool showPlayer = !brief && offerPlayer && getWidth() >= 690;
        choosePreset.setVisible(!brief);
        formatSettings.setVisible(!brief && offerFormats());
        if (playerOnly.isVisible() != showPlayer)
        {
            playerOnly.setVisible(showPlayer);
            refreshStatus();
        }
        chain.setVisible(!usesInlineRoute() && !usesSelectorRow());
        if (!chain.isVisible())
        {
            layoutRouteKeys(false);
            const int width = getWidth() - 2 * margin;
            if (brief)
            {
                // Lead with the one device a listener actually hears. Keep
                // the warning and the stop behaviour next to confirmation.
                const int top = 53;
                physical.setBounds(margin, top, width, 50);
                placeSpeakerKey();
                stopPlaybackPolicy.setBounds(physical.getRight() - 376, top + 60, 376, 60);
                connectionEntry.setBounds(margin, stopPlaybackPolicy.getY() + 24,
                    stopPlaybackPolicy.getX() - margin - 12, 30);
                // A second press on the opening power key must never connect.
                connectAndListen.setBounds(physical.getRight() - 232, getHeight() - 85, 232, 50);
                status.setBounds(margin + 10, connectAndListen.getY() - 10, width - 272, 70);
                return;
            }
            const bool split = playback.isVisible();
            const int preset = juce::jlimit(120, 182, width / 5);
            const int devices = split ? 3 : 2;
            const int device = (width - preset - devices * gap) / devices;
            const bool selected = usesSelectedConnectionLayout();
            const int top = usesInlineRoute() || selected || getHeight() == connectionHeight ? getHeight() / 2 - 43 : 104;
            if (split) playback.setBounds(margin, top, device, 42);
            input.setBounds(split ? playback.getRight() + gap : margin, top, device, 42);
            inputVolumeAlert.setBounds(input.getRight() - 148, top - 32, 148, 26);
            choosePreset.setBounds(input.getRight() + gap, top, preset, 42);
            physical.setBounds(choosePreset.getRight() + gap, top, getWidth() - margin - choosePreset.getRight() - gap, 42);
            placeSpeakerKey();
            formatSettings.setBounds(physical.getRight() - 146, 10, 146, 30);
            if (usesSelectorRow() && !selected)
            {
                outputMode.setBounds(formatSettings.getX() - 188, 10, 180, 30);
                const bool shortRow = getHeight() <= 300;
                prepare.setBounds(margin, getHeight() - (shortRow ? 58 : 64), 270, 40);
                const int statusTop = input.getBottom() + (shortRow ? 16 : 22);
                status.setBounds(margin + 10, statusTop, width - 20, prepare.getY() - statusTop - (shortRow ? 18 : 26));
                layoutActions();
                const int shortcut = juce::jmin(214, device - 48);
                findInput.setBounds(suggestedPairInActionRow ? prepare.getBounds()
                    : juce::Rectangle<int>(input.getRight() - shortcut, top - 38, shortcut, 32));
                useCurrentOutput.setBounds(physical.getRight() - shortcut, top - 38, shortcut, 32);
                return;
            }
            stopPlaybackPolicy.setBounds(formatSettings.getX() - 250, 10, 240, 30);
            if (selected)
            {
                const int end = stopPlaybackPolicy.getX() - 8;
                const int start = juce::jmax(margin + 116, end - 180);
                outputMode.setBounds(start, 10, end - start, 30);
            }
            const int action = juce::jmin(226, width / 3);
            findInput.setBounds(getWidth() - margin - action, getHeight() - 90, action, 48);
            const int playerWidth = playerOnly.isVisible() ? juce::jlimit(128, 180, width / 5) : 0;
            playerOnly.setBounds(findInput.getX() - playerWidth - 12, findInput.getY(), playerWidth, findInput.getHeight());
            // Preview stays left of both start buttons, including after a rapid second click.
            previewCable.setBounds(margin, findInput.getY(), action, findInput.getHeight());
            status.setBounds(previewCable.isVisible() ? previewCable.getRight() + 34 : margin + 10,
                             findInput.getY() - 5, width - action - 44
                - (playerWidth > 0 ? playerWidth + 12 : 0), 58);
            prepare.setBounds(findInput.getBounds());
            connectAndListen.setBounds(prepare.getBounds());
            selectOnly.setBounds(findInput.getX(), findInput.getBottom() + 8, action, 28);
            cancelPreparation.setBounds(prepare.getBounds());
            return;
        }
        const int right = margin + column + gap;
        const int deviceTop = spacingForHeight(46, 54);
        input.setBounds(margin, deviceTop, column, 36); physical.setBounds(right, deviceTop, column, 36);
        placeSpeakerKey();
        inputVolumeAlert.setBounds(input.getRight() - 148, deviceTop - 32, 148, 26);
        playback.setBounds(margin, spacingForHeight(108, 132), column, 36); loopbackTarget.setBounds(playback.getBounds());
        auto outputOptions = juce::Rectangle<int>(right, spacingForHeight(94, 100), column, 32);
        if (!formatsExpanded && outputMode.isVisible())
        {
            outputMode.setBounds(outputOptions.removeFromLeft(outputOptions.getWidth() * 3 / 5));
            outputOptions.removeFromLeft(8);
        }
        formatSettings.setBounds(outputOptions);
        const int formatTop = spacingForHeight(150, playback.isVisible() || formatsExpanded ? 190 : 160);
        const int rateWidth = showReceptionRate ? juce::jmin(124, column / 3) : 0;
        reception.setBounds(margin, formatTop, column - rateWidth - (showReceptionRate ? 8 : 0), 38);
        receptionRate.setBounds(margin + column - rateWidth, formatTop, rateWidth, 38);
        if (formatsExpanded) outputMode.setBounds(right, formatTop, column, 36);
        const int summaryTop = formatsExpanded ? outputFormatControlBounds().back().getBottom() + spacingForHeight(8, 12)
            : playback.isVisible() ? playback.getBottom() + 16 : juce::jmax(146, outputOptions.getBottom() + 10);
        summaryY = summaryTop;
        const int chainTop = summaryTop + 28 + spacingForHeight(6, 10);
        const int displayGap = spacingForHeight(8, 10), statusHeight = spacingForHeight(42, 58);
        const int buttonGap = spacingForHeight(10, 24), bottomMargin = spacingForHeight(10, 20);
        constexpr int buttonHeight = 38;
        const int spaceAfterChain = displayGap + statusHeight + buttonGap + buttonHeight + bottomMargin;
        const int chainHeight = juce::jlimit(1, 56, getHeight() - chainTop - spaceAfterChain);
        chain.setBounds(margin + 12, chainTop, getWidth() - 2 * margin - 24, chainHeight);
        const bool keys = chain.getWidth() >= 320 && chain.getHeight() >= 22;
        layoutRouteKeys(keys);
        if (!keys) choosePreset.setBounds(getWidth() - margin - 196, summaryTop, 196, 28);
        status.setBounds(margin + 12, chain.getBottom() + displayGap, chain.getWidth(), statusHeight);
        prepare.setBounds(margin, status.getBottom() + buttonGap, juce::jmin(270, getWidth() - 2 * margin), buttonHeight);
        layoutActions();
        const int shortcutTop = spacingForHeight(8, 14);
        findInput.setBounds(suggestedPairInActionRow ? prepare.getBounds()
            : juce::Rectangle<int>(input.getRight() - 208, shortcutTop, 208, 32));
        useCurrentOutput.setBounds(right + juce::jmin(150, column / 2), shortcutTop, column - juce::jmin(150, column / 2), 32);
    }
private:
    // A minimum 844-wide desk reserves 44 on either side. The remaining
    // 756 still fits two 239-wide devices and a 133-wide preset, or a
    // separate Windows playback endpoint when the pair is unconfirmed.
    static constexpr int selectorWidth = 756, connectionHeight = 292;
    void layoutActions()
    {
        constexpr int margin = 44;
        if (playerOnly.isVisible())
            prepare.setSize(juce::jmin(270, (getWidth() - 2 * margin - 24) * 36 / 100), prepare.getHeight());
        repair.setBounds(repairIsPrimary ? prepare.getBounds()
            : juce::Rectangle<int>(prepare.getRight() + 12, prepare.getY(), 196, prepare.getHeight()));
        listen.setBounds(prepare.getBounds());
        connectAndListen.setBounds(prepare.getBounds());
        cancelPreparation.setBounds(prepare.getBounds());
        windowsPlayback.setBounds(prepare.getRight() + 12, prepare.getY(), 196, prepare.getHeight());
        const int space = getWidth() - margin - prepare.getRight() - 12;
        const int stopPolicyWidth = juce::jlimit(0, 240, playerOnly.isVisible() ? space - 156 : space);
        stopPlaybackPolicy.setBounds(getWidth() - margin - stopPolicyWidth, prepare.getY(), stopPolicyWidth, prepare.getHeight());
        playerOnly.setBounds(prepare.getRight() + 12, prepare.getY(),
            juce::jlimit(0, 210, space - stopPolicyWidth - 12), prepare.getHeight());
    }
public:
    void paint(juce::Graphics& g) override
    {
        fascia.paint(g, getLocalBounds(), true, [this](juce::Graphics& surface)
        {
            hifi::machineShell(surface, getLocalBounds().reduced(2), hifi::MachineFinish::pewter, float(getHeight()));
        });
        const juce::Colour legend(0xff303630);
        const int x = physical.getX(), left = input.getX();
        if (usesInlineRoute() || usesSelectorRow())
        {
            const int first = playback.isVisible() ? playback.getX() : left;
            const int right = physical.getRight();
            if (foldedConnection())
            {
                hifi::label(g, u("播放设备"), {x, physical.getY() - 35, 192, 30}, 20, legend);
                hifi::label(g, u("Windows 声音入口"),
                            {x, stopPlaybackPolicy.getY() + 3, connectionEntry.getWidth(), 21}, 14.f, legend);
                hifi::lacquerGlass(g, status.getBounds().expanded(10, 4).toFloat());
                return;
            }
            hifi::label(g, u("系统接线"), {first, 14, 122, 30}, 20, legend);
            const auto rule = [&](int from, int to, int y)
            {
                g.setColour(legend.withAlpha(.32f)); g.drawHorizontalLine(y, float(from), float(to));
                g.setColour(juce::Colours::white.withAlpha(.5f)); g.drawHorizontalLine(y + 1, float(from), float(to));
            };
            rule(first + 108, showsConnectionPreview() && stopPlaybackPolicy.isVisible() ? stopPlaybackPolicy.getX() - 12
                : outputMode.isVisible() ? outputMode.getX() - 12
                : formatSettings.isVisible() ? formatSettings.getX() - 12 : right, 29);
            const auto caption = [&](const juce::Component& field, const char* text, int reserve = 0)
            { hifi::label(g, u(text), field.getBounds().translated(0, -30).withHeight(24).withTrimmedRight(reserve), 14, legend); };
            const int shortcut = usesSelectorRow() && findInput.isVisible() && !suggestedPairInActionRow
                ? findInput.getWidth() + 6 : inputVolumeAlert.isVisible() ? inputVolumeAlert.getWidth() + 6 : 0;
            if (playback.isVisible()) caption(playback, "Windows 播放端");
            caption(input, input.getWidth() - shortcut < 156 ? "输入"
                : playback.isVisible() ? "输入 · 接收端"
                : showsConnectionPreview() && previewInput && connectAndListen.isVisible() ? "输入 · 接线预览"
                : showsConnectionPreview() ? "输入 · 待接通"
                : usesInlineRoute() ? "输入 · Windows 当前播放" : "输入 · 接收电脑声音", shortcut);
            caption(choosePreset, "声音预设");
            const int suggestion = speakerCheck.isVisible() ? speakerCheck.getWidth() + 6
                : usesSelectorRow() && useCurrentOutput.isVisible() ? useCurrentOutput.getWidth() + 6 : 0;
            caption(physical, physical.getWidth() - suggestion < 118 ? "输出" : "输出 · 听音设备", suggestion);
            for (auto* field : std::array<const juce::Component*, 3>{&playback, &input, &choosePreset})
            {
                if (!field->isVisible()) continue;
                const float cx = float(field->getRight() + 14), cy = float(field->getBounds().getCentreY());
                juce::Path arrow;
                arrow.startNewSubPath(cx - 3, cy - 5); arrow.lineTo(cx + 2, cy); arrow.lineTo(cx - 3, cy + 5);
                g.setColour(legend.withAlpha(.72f)); g.strokePath(arrow, juce::PathStrokeType(1.8f));
            }
            hifi::lacquerGlass(g, status.getBounds().expanded(10, 4).toFloat());
            // A repeated click here must not open another control.
            if (usesSelectedConnectionLayout())
                hifi::glowText(g, u("设备已选 · 监听未启动"), selectOnly.getBounds(), juce::Font(juce::FontOptions(14.f)),
                               legend, juce::Justification::centred);
            return;
        }
        const int labelTop = spacingForHeight(14, 20);
        const bool shortcutBesideInput = findInput.isVisible() && !suggestedPairInActionRow;
        const int captionSpace = input.getWidth() - (shortcutBesideInput ? 220 : inputVolumeAlert.isVisible() ? 156 : 0);
        hifi::label(g, u(captionSpace < 118 ? "输入" : "INPUT / 系统入口"), {left, labelTop, juce::jmax(1, captionSpace), 24}, 13, legend);
        const int outputSpace = speakerCheck.isVisible() ? speakerCheck.getX() - x - 4
            : useCurrentOutput.isVisible() ? useCurrentOutput.getX() - x - 4 : physical.getWidth();
        hifi::label(g, u(outputSpace < 118 ? "输出" : "OUTPUT / 听音设备"), {x, labelTop, outputSpace, 24}, 13, legend);
        if (playback.isVisible() || loopbackTarget.isVisible())
            hifi::label(g, u(captureInput ? "WINDOWS / 配对播放端" : "WINDOWS / 回采同一播放端"),
                {left, playback.getY() - 25, input.getWidth(), 22}, 12, legend);
        if (formatsExpanded)
            hifi::label(g, u("输出模式"), {x, outputMode.getY() - 24, physical.getWidth(), 22}, 12, legend);
        if (outputFormatControlsVisible())
        {
            const auto fields = outputFormatControlBounds();
            const std::array<const char*, 3> text{"输出采样率", "输出位深", "输出周期（缓冲）"};
            for (size_t i = 0; i < fields.size(); ++i)
                hifi::label(g, u(text[i]), fields[i].translated(0, -20).withHeight(18), 12, legend);
        }
        hifi::label(g, u("系统声音路线"), {left, summaryY + 4, getWidth() - 2 * left - 212, 24}, 11, legend);
        hifi::lacquerGlass(g, chain.getBounds().expanded(8, 4).toFloat());
        hifi::lacquerGlass(g, status.getBounds().expanded(8, 4).toFloat());
        if (loopbackTarget.isVisible()) hifi::lacquerGlass(g, loopbackTarget.getBounds().toFloat());
    }
private:
    juce::Rectangle<int> selectorLampBounds() const noexcept
    {
        return status.getBounds().withHeight(6).translated(0, -2);
    }
    void paintSelectorLamp(juce::Graphics& g)
    {
        const auto strip = selectorLampBounds();
        if (strip.isEmpty() || !g.clipRegionIntersects(strip)) return;
        // Point to the choice described below. The real focus ring moves
        // immediately. Only a thin glint travels, never an action key.
        auto* field = cueControl == &useCurrentOutput ? &physical : cueControl;
        const bool choosing = !playerHasCue() && (field == &input || field == &physical || field == &playback);
        const auto target = choosing ? float(field->getBounds().getCentreX() - strip.getX()) / float(strip.getWidth()) : -1.f;
        const auto pose = hifi::controlPose(*this, false, false, target, strip);
        if (!choosing) return;
        const auto x = strip.getX() + float(strip.getWidth()) * juce::jmin(pose.position, pose.trailing);
        const auto span = float(strip.getWidth()) * std::abs(pose.position - pose.trailing);
        juce::Graphics::ScopedSaveState clipped(g);
        g.reduceClipRegion(strip);
        const juce::Rectangle<float> light(x - 30.f, float(strip.getCentreY()) - 1.f, 60.f + span, 2.f);
        g.setColour(hifi::copper.withAlpha(.22f));
        g.fillRoundedRectangle(light.expanded(3.f, 1.5f), 2.5f);
        g.setColour(hifi::copper.brighter(.4f));
        g.fillRoundedRectangle(light, 1.f);
        g.setColour(hifi::ink.withAlpha(.64f));
        g.fillRect(light.reduced(1.f, .5f));
    }
public:
    void paintOverChildren(juce::Graphics& g) override
    {
        if (usesSelectorRow()) paintSelectorLamp(g);
        const auto cue = nextControlCueBounds().toFloat().reduced(.5f);
        if (cue.isEmpty() || !g.clipRegionIntersects(cue.getSmallestIntegerContainer())) return;
        g.setColour(juce::Colour(playerHasCue() ? 0xff214c42 : 0xff5b3a22));
        g.drawRoundedRectangle(cue, 6.f, 2.f);
        g.setColour(playerHasCue() ? juce::Colour(0xff82e7c6) : hifi::copper);
        g.drawRoundedRectangle(cue.reduced(.5f), 5.5f, 1.f);
    }

    std::function<void(const juce::String&, EndpointFlow)> onInput;
    std::function<void(const juce::String&)> onOutput, onPlayback;
    std::function<void(const juce::String&, WiringOutputSuggestion::Source)> onSuggestedOutput;
    std::function<void(int)> onMode;
    std::function<void()> onPrepare, onFindInput, onChoosePreset, onReception, onReceptionRate, onFormatsChanged;
    InputDeviceSelector input;
    juce::Label connectionEntry;
    bool connectionMuted = false;
    InputVolumeAlert inputVolumeAlert;
    std::shared_ptr<PlaybackVolumeWatch> volumeWatch;
    juce::ComboBox physical, playback, outputMode;
    PrepareButton prepare{u("准备接线")};
    ListenButton cancelPreparation{u("取消检查")};
    juce::TextButton repair;
    ListenButton listen{u("开始监听")};
    ListenButton connectAndListen{u("接通 Windows 并监听")};
    EndpointButton previewCable{u("预览推荐接线")};
    EndpointButton selectOnly{u("只选设备，暂不接通")};
    PlayerButton playerOnly{u("只接播放器")};
    juce::TextButton windowsPlayback{u("Windows 播放设置…")};
    StopDestination stopPlaybackPolicy;
    PrepareButton findInput{u("沿用 Windows 入口")};
    juce::TextButton useCurrentOutput;
    SpeakerButton speakerCheck;
    RouteKey choosePreset{u("选择声音预设  ▾")}, routeInput, routePlayback, routeOutput;
    juce::TextButton formatSettings;
    juce::Label loopbackTarget;
    StatusDisplay status;
    RouteDisplay chain;
    ReceptionDisplay reception, receptionRate;
private:
    bool offerSelectionOnly = false, offerPreview = false;
    bool selectedConnectionLayout = false;
    bool reviewAvailable = false, fullConnection = false;
    bool offerFormats() const noexcept
    {
        return showsListenPreview() ? connectionPreview || projectedOutput != 0 : (hasSelectedEndpoint || formatsExpanded);
    }
    bool offerPlayer = false;
    bool previewPlayer = false;
    bool playerHasCue() const noexcept
    { return previewPlayer && (cueControl == &connectAndListen || cueControl == &listen || cueControl == &prepare); }
    StatusText standardStatus, playerStatus;
    int summaryY = 0;
    juce::String routeEntryCaption, routeEntryName, routeReceiverName;
    void layoutRouteKeys(bool active)
    {
        const bool split = playback.isVisible();
        routePlayback.setVisible(active && split);
        routeInput.setVisible(active);
        routeOutput.setVisible(active);
        choosePreset.useReadout(active);
        if (!active) chain.layoutStages({});
        else if (split) chain.layoutStages({&routePlayback, &routeInput, &choosePreset, &routeOutput});
        else chain.layoutStages({&routeInput, &choosePreset, &routeOutput});
    }
    int spacingForHeight(int compact, int full) const noexcept
    {
        const int compactHeight = formatsExpanded ? 420 : showsListenPreview() ? 230 : 360;
        const int fullHeight = faceHeight(0); // Spacing for the stacked controls only.
        const auto available = juce::jlimit(compactHeight, fullHeight, getHeight());
        return compact + juce::roundToInt(float(full - compact) * (available - compactHeight) / (fullHeight - compactHeight));
    }

    void updateFormatPresentation(bool geometryChanged = true)
    {
        input.setPlaybackCaption(projectedInput, formatsExpanded ? juce::String() : pairedPlaybackName);
        formatSettings.setVisible(!foldedConnection() && offerFormats());
        formatSettings.setButtonText(u(foldPairedPlayback
            ? (formatsExpanded ? "收起接口设置  ▴" : "接口设置  ▾")
            : (formatsExpanded ? "收起格式设置  ▴" : "格式设置  ▾")));
        formatSettings.setTitle(u(foldPairedPlayback ? "显示或收起播放端与输入输出格式" : "显示或收起接收与输出格式"));
        // A freshly attached panel can receive its bounds before the first
        // device projection. Reclaim the playback column on that first frame
        // even when the projected capture state was already false.
        const bool showPlayback = !showsListenPreview() && captureInput && (!foldPairedPlayback || formatsExpanded);
        geometryChanged |= playback.isVisible() != showPlayback;
        playback.setVisible(showPlayback);
        routeInput.setReadout(playback.isVisible() ? u("接收端") : routeEntryCaption,
            playback.isVisible() ? routeReceiverName : routeEntryName);
        loopbackTarget.setVisible(formatsExpanded && !captureInput);
        outputMode.setVisible(!showsListenPreview() && (formatsExpanded || modeNeedsChoice || projectedOutput != 0));
        reception.setVisible(formatsExpanded);
        receptionRate.setVisible(formatsExpanded && showReceptionRate);
        if (geometryChanged) { resized(); repaint(); }
    }
    juce::Component* nextControl = nullptr;
    juce::Component* cueControl = nullptr;
    juce::String pairedPlaybackName;
    int projectedInput = 0, projectedOutput = 0, projectedPlayback = 0, projectedMode = 0;
    static juce::String u(const char* text) { return juce::String::fromUTF8(text); }
    struct EndpointItem { int itemId; juce::String nativeId; EndpointFlow flow; bool active; };
    const EndpointItem* activeItem(int id) const
    { for (const auto& item : endpointItems) if (item.itemId == id && item.active) return &item; return nullptr; }
    void commitEndpointChoice(juce::ComboBox& box, const int& projected, auto apply)
    {
        const int choice = box.getSelectedId();
        juce::Component::SafePointer<SystemWiringPanel> safe(this);
        if (box.isEnabled() && choice != projected)
            if (const auto* item = activeItem(choice)) apply(EndpointItem(*item));
        if (safe) box.setSelectedId(projected, juce::dontSendNotification);
    }
    // Popup callbacks can outlive a catalog refresh. IDs are never reassigned
    // to another endpoint, and removed entries stop dispatching immediately.
    std::vector<EndpointItem> endpointItems;
    int nextItemId = 1;
    struct DeviceMenuInputs
    {
        std::vector<AudioEndpoint> devices;
        int input = -1, output = -1;
        juce::String current, playback;
        juce::StringArray virtuals, returns, silentSinks;
        std::array<juce::String, 2> roles;
    } catalog;
    juce::String preparationHelp, suggestedOutputId;
    EditorFaceCache<bool> fascia;
    bool hasSelectedEndpoint = false;
    bool captureInput = false, formatsExpanded = false, modeNeedsChoice = false;
    bool foldPairedPlayback = false;
    bool showReceptionRate = false, repairIsPrimary = false, suggestedPairInActionRow = false, listenPreview = false;
    bool connectionPreview = false;
    juce::String volumeDeviceName;
    WiringOutputSuggestion::Source suggestedOutputOrigin = WiringOutputSuggestion::Source::previous;
};
}
