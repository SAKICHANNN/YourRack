#pragma once
#include "HifiLookAndFeel.h"
#include <array>
#include <functional>

namespace aura
{
// Optional, read-only tour of the stopped amplifier. Point at the mounted
// controls, never replicas. Moving the highlight cannot operate the device.
class ListeningGuide final : public juce::Component
{
public:
    using Area = juce::Rectangle<int>;
    using Target = std::function<Area(int)>; // 0 = help key, then 1..3
    using Finish = std::function<void(bool)>;

    static bool open(juce::Component& owner, Target target, Finish finish, bool unbound, bool empty)
    {
        if (!owner.isShowing() || owner.getWidth() < 960 || owner.getHeight() < 660
            || juce::Component::getCurrentlyModalComponent()) return false;
        for (int i = 0; i <= 3; ++i)
            if (target(i).isEmpty()) return false;
        const auto anchor = target(0);
        auto guide = std::make_unique<ListeningGuide>(std::move(target), std::move(finish), unbound, empty);
        auto& shade = guide->shade;
        auto& next = guide->next;
        shade.setInterceptsMouseClicks(false, false);
        shade.setAccessible(false);
        shade.setBounds(owner.getLocalBounds());
        owner.addAndMakeVisible(shade);
        auto& callout = juce::CallOutBox::launchAsynchronously(std::move(guide), anchor, &owner);
        shade.dialog = &callout;
        callout.setAlwaysOnTop(true);
        callout.setDismissalMouseClicksAreAlwaysConsumed(true);
        next.grabKeyboardFocus();
        return true;
    }

    ListeningGuide(Target target, Finish complete, bool unbound, bool empty) : finish(std::move(complete))
    {
        shade.target = std::move(target);
        pages[0] = {"先调低音量", "上下拖动主音量，或点下方数字输入。", "播放时双击会回到 0 dB，音量可能变大。"};
        pages[1] = unbound
            ? Page{"连接系统声音", "选择耳机、音箱或声卡，核对停止后的去向。", "确认接通后，Windows 会切换默认输出。"}
            : Page{"开始和停止", "先核对播放设备，再从这里开始处理。", "停止前调低硬件音量，直出可能更响。"};
        pages[2] = empty
            ? Page{"添加第一个效果", "点「＋ 添加效果」，挑一台试试。", "保存并返回后，点效果名就能继续调节。"}
            : Page{"调节已有的效果", "点效果名调节这一台，点「效果架」看全部。", "在效果架里拖动左侧把手可以调整顺序。"};
        setComponentID("listening-guide");
        setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        setOpaque(true);
        auto add = [this](juce::TextButton& key, const char* id, const char* name, int order)
        {
            addAndMakeVisible(key);
            key.setComponentID(id);
            key.setButtonText(u(name));
            key.setWantsKeyboardFocus(true);
            key.setExplicitFocusOrder(order);
            key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        };
        add(next, "tour-next", "下一步", 1);
        add(previous, "tour-previous", "上一步", 2);
        add(details, "tour-details", "接线排查", 3);
        add(close, "tour-close", "关闭", 4);
        next.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff845432));
        next.onClick = [this] { advance(); };
        previous.onClick = [this] { setPage(page - 1); };
        close.onClick = [this] { leave(false); };
        details.onClick = [this] { leave(true); };
        setSize(398, 184);
        setPage(0);
    }
    void resized() override
    {
        close.setBounds(getWidth() - 82, 12, 64, 30);
        auto row = getLocalBounds().reduced(18, 14).removeFromBottom(36);
        next.setBounds(row.removeFromRight(100)); row.removeFromRight(8);
        previous.setBounds(row.removeFromRight(82));
        details.setBounds(row.removeFromLeft(106));
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff141617));
        g.setColour(juce::Colour(0xff70604b));
        g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.5f), 5.f, 1.f);
        const auto& step = pages[size_t(page)];
        hifi::screenLabel(g, u(step.title), {20, 9, 222, 34}, 19.f, hifi::ink);
        for (int i = 0; i < int(pages.size()); ++i)
        {
            const float x = 254.f + 16.f * i;
            hifi::screenBar(g, {x, 25.f, 12.f, 3.f}, i == page ? hifi::copper : hifi::muted.withAlpha(.35f));
        }
        g.setColour(juce::Colours::white.withAlpha(.12f)); g.drawHorizontalLine(50, 18, float(getWidth() - 18));
        hifi::screenText(g, u(step.action), {20, 59, 358, 28}, 16.f, hifi::ink);
        hifi::screenText(g, u(step.note), {20, 87, 358, 28}, 15.f, hifi::muted);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        const auto code = key.getKeyCode();
        if (code == juce::KeyPress::escapeKey || code == juce::KeyPress::F1Key) { leave(false); return true; }
        if (code == juce::KeyPress::leftKey) { setPage(page - 1); return true; }
        if (code == juce::KeyPress::rightKey) { advance(); return true; }
        return false;
    }
private:
    struct Page { const char* title; const char* action; const char* note; };
    static juce::String u(const char* s) { return juce::String::fromUTF8(s); }
    void advance()
    {
        if (page + 1 == int(pages.size())) leave(false);
        else setPage(page + 1);
    }
    void setPage(int index)
    {
        page = juce::jlimit(0, int(pages.size()) - 1, index);
        const auto& step = pages[size_t(page)];
        setTitle(juce::String(page + 1) + " / 3   " + u(step.title));
        setDescription(u(step.action) + " " + u(step.note));
        next.setButtonText(u(page == 2 ? "完成" : "下一步"));
        if (!page && previous.hasKeyboardFocus(false)) next.grabKeyboardFocus();
        previous.setVisible(page > 0);
        shade.step = page + 1;
        shade.repaint();
        repaint();
    }
    void leave(bool troubleshoot)
    {
        auto* box = findParentComponentOfClass<juce::CallOutBox>();
        if (!box || !box->isCurrentlyModal() || !finish) return;
        auto callback = std::move(finish);
        finish = {};
        box->dismiss();
        juce::MessageManager::callAsync([callback = std::move(callback), troubleshoot] { callback(troubleshoot); });
    }

    struct Spotlight final : juce::Component
    {
        int step = 1;
        Target target;
        juce::Component::SafePointer<juce::CallOutBox> dialog;
        void paint(juce::Graphics& g) override
        {
            const auto focus = target(step);
            const auto area = focus.isEmpty() ? Area() : focus.expanded(7).getIntersection(getLocalBounds());
            {
                juce::Graphics::ScopedSaveState save(g);
                if (!area.isEmpty()) g.excludeClipRegion(area.reduced(1));
                g.fillAll(juce::Colour(0xa0030506));
            }
            if (area.isEmpty()) return;
            const auto edge = area.toFloat().reduced(1.f);
            g.setColour(hifi::copper.withAlpha(.2f)); g.drawRoundedRectangle(edge, 5.f, 5.f);
            g.setColour(juce::Colour(0xffebbd86)); g.drawRoundedRectangle(edge, 5.f, 1.65f);
        }
        void parentSizeChanged() override
        {
            auto* root = getParentComponent();
            if (!root) return;
            setBounds(root->getLocalBounds());
            if (!dialog) return;
            const auto key = target(0);
            if (key.isEmpty()) dialog->dismiss();
            else dialog->updatePosition(key, getLocalBounds());
        }
    } shade;
    Finish finish;
    std::array<Page, 3> pages{};
    int page = 0;
    juce::TextButton previous, next, details, close;
};
}
