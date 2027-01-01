#pragma once
#include "HifiLookAndFeel.h"
#include <array>

namespace aura
{
// A readout for the six everyday selectors. It has no actions and never
// queries hardware. Running, recovery and expanded views own their usual
// status screens and detach these listeners.
class DeviceSetupDisplay final : public juce::Label, private juce::FocusChangeListener
{
    enum Slot { input, output, mode, rate, format, period, none };
    using Fields = std::array<juce::ComboBox*, none>;

public:
    explicit DeviceSetupDisplay(Fields controls) : fields(controls)
    {
        setComponentID("settings-device-guide");
        setInterceptsMouseClicks(false, false);
        setWantsKeyboardFocus(false);
        setTitle(u("设备设置提示"));
    }

    ~DeviceSetupDisplay() override { hide(); }

    void hide()
    {
        if (watching)
        {
            watching = false;
            juce::Desktop::getInstance().removeFocusChangeListener(this);
            for (auto* field : fields) field->removeMouseListener(this);
        }
        pointer = focus = none;
        setVisible(false);
    }

    void show(const juce::String& purpose, const juce::String& action, bool checking)
    {
        modeHint = purpose;
        guideKey = action.trimCharactersAtEnd(u("…"));
        looking = checking;
        if (!watching)
        {
            watching = true;
            focus = identify(getCurrentlyFocusedComponent());
            for (auto* field : fields) field->addMouseListener(this, true);
            juce::Desktop::getInstance().addFocusChangeListener(this);
            setVisible(true);
        }
        update();
    }

    void paint(juce::Graphics& g) override
    {
        const auto track = getLocalBounds().withHeight(7);
        if (g.clipRegionIntersects(track))
        {
            const auto pose = hifi::controlPose(*this, false, false, anchor, track);
            if (anchor >= 0.f)
            {
                const auto x = float(getWidth());
                const auto left = x * juce::jmin(pose.position, pose.trailing);
                const auto right = x * juce::jmax(pose.position, pose.trailing);
                const juce::Rectangle<float> line(left - 22.f, 2.5f, right - left + 44.f, 2.f);
                g.setColour(hifi::copper.withAlpha(.16f));
                g.fillRoundedRectangle(line.expanded(2.f, 1.5f), 2.5f);
                g.setColour(hifi::copper);
                g.fillRoundedRectangle(line, 1.f);
            }
            if (track.contains(g.getClipBounds())) return;
        }
        hifi::screenText(g, getText(), getLocalBounds().reduced(0, 6), 16.f, hifi::ink,
                         juce::Justification::centred, 2);
    }

    void mouseEnter(const juce::MouseEvent& e) override
    {
        pointer = identify(e.originalComponent);
        update();
    }

    void mouseExit(const juce::MouseEvent& e) override
    {
        if (pointer == none || identify(e.originalComponent) != pointer) return;
        pointer = none;
        update();
    }

private:
    static juce::String u(const char* value) { return juce::String::fromUTF8(value); }

    Slot identify(juce::Component* current) const
    {
        if (current)
            for (int n = 0; n < none; ++n)
                if (fields[n] == current || fields[n]->isParentOf(current)) return Slot(n);
        return none;
    }

    void globalFocusChanged(juce::Component* current) override
    {
        const auto next = identify(current);
        if (focus == next) return;
        focus = next;
        if (focus != none) pointer = none;
        update();
    }

    juce::String message(Slot slot) const
    {
        const auto guide = [&]
        {
            return guideKey.isEmpty() ? u("可使用虚拟声卡的接收端。")
                 : u("不确定时可打开「") + guideKey + u("」。");
        };
        switch (slot)
        {
            case input: return u("输入接收电脑或播放器送来的声音。") + guide();
            case output: return u("选你实际使用的耳机、音箱或声卡。可用的采样率和缓冲周期随设备变化。");
            case rate: return fields[output]->getSelectedId() <= 0
                ? u("先选播放设备，再看它支持哪些采样率。")
                : u("这里设置送往播放设备的采样率。可用选项取决于设备和输出模式。");
            case format: return u("这里选择送往播放设备的位深和格式。")
                + (fields[format]->getNumItems() > 0 && fields[format]->getItemText(0).contains(u("自动")) ? u("不确定时保留「自动」。") : juce::String());
            case period: return fields[output]->getSelectedId() <= 0
                ? u("先选播放设备，才能设置输出缓冲周期。")
                : u("周期越短，留给处理的时间越少。遇到断音时，可试着调大一档。");
            default: return modeHint;
        }
    }

    void update()
    {
        if (!watching) return;
        auto slot = pointer != none ? pointer : focus;
        if (slot != none && !fields[slot]->isVisible()) slot = none;
        const bool waiting = looking && slot == none;
        if (!waiting && slot == none)
        {
            // Keep the explicit exclusive/RAW warning at rest.
            if (fields[mode]->getSelectedId() > 1) slot = mode;
            else if (fields[input]->getSelectedId() <= 0) slot = input;
            else if (fields[output]->getSelectedId() <= 0) slot = output;
            else slot = mode;
        }
        const auto next = slot != none && fields[slot]->isVisible() && getWidth() > 80
            ? juce::jlimit(.1f, .9f, float(fields[slot]->getBounds().getCentreX() - getX()) / float(getWidth())) : -1.f;
        if (anchor != next) { anchor = next; repaint(); }
        const auto note = waiting ? u("正在核对可用设备…") : message(slot);
        if (getText() != note) setText(note, juce::dontSendNotification);
    }

    const Fields fields;
    juce::String modeHint, guideKey;
    Slot pointer = none, focus = none;
    float anchor = -1.f;
    bool watching = false, looking = false;
};
}
