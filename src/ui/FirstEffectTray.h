#pragma once
#include "StarterEffects.h"
#include "ListeningBanks.h"
#include "StarterEffectSymbol.h"
#include "ListeningStart.h"
#include <functional>

namespace aura
{
// A short choice on the listening face. No machine discovery, graph creation
// or audio control is performed until a choice has actually been accepted.
class FirstEffectTray final : public juce::Component
{
public:
    enum class Kind { dismiss, builtin, find, library };
    struct Choice { Kind kind; juce::String id, request{}; };
    using Submit = std::function<void(Choice)>;

    using Anchor = std::function<juce::Rectangle<int>()>;

    static bool open(juce::Component& desk, Anchor position,
                     bool running, bool searchable, const juce::String& after, Submit action)
    {
        const auto anchor = position();
        if (desk.getWidth() < 760 || desk.getHeight() < 470 || anchor.isEmpty()
            || !desk.isShowing() || !action || juce::Component::getCurrentlyModalComponent()) return false;
        auto pane = std::make_unique<FirstEffectTray>(running, searchable, after, std::move(action));
        auto& first = pane->banks.front().front();
        auto* query = pane->search.get();
        auto& veil = pane->shade;
        veil.position = std::move(position);
        veil.setInterceptsMouseClicks(false, false);
        veil.setAccessible(false);
        veil.setBounds(desk.getLocalBounds());
        desk.addAndMakeVisible(veil);
        auto& box = juce::CallOutBox::launchAsynchronously(std::move(pane), anchor, &desk);
        veil.box = &box;
        box.setAlwaysOnTop(true);
        box.setDismissalMouseClicksAreAlwaysConsumed(true);
        if (query) query->focusQuery();
        else first.grabKeyboardFocus();
        return true;
    }

    FirstEffectTray(bool running, bool searchable, const juce::String& after, Submit action)
        : submit(std::move(action)), live(running)
    {
        setComponentID("listening-effects");
        setTitle(u(running ? "添加效果并试听" : "添加效果"));
        juce::String previous;
        if (after.isEmpty())
            placement = u(running ? "播放中  ·  选择后试听，可撤销" : "未播放  ·  保存后可启用");
        else
        {
            const auto name = after.replaceCharacters("\r\n\t", "   ").trim();
            previous = name.length() > 12 ? name.substring(0, 11) + u("…") : name;
            placement = u("接在「") + previous
                + u(running ? "」后  ·  可撤销" : "」后  ·  保存后可启用");
        }
        setDescription(placement);
        setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        setOpaque(true);
        // Each contact keeps one identity for the life of the chooser. A
        // delayed button callback can never add the next page's effect.
        const auto wire = [this, running](Key& key, const StarterEffect& effect, size_t row, bool repeat)
        {
            key.effect = &effect;
            key.bank = int(row / 2);
            key.setOpaque(true);
            key.setComponentID("listening-add-" + juce::String(effect.id) + (repeat ? "-eq" : ""));
            key.setButtonText(u(effect.title));
            key.setTitle(key.getButtonText());
            key.setDescription(u(effect.purpose) + u(running ? "。添加并试听。" : "。只加入草稿。"));
            key.setTooltip(key.getDescription());
            key.setWantsKeyboardFocus(true);
            key.setExplicitFocusOrder(int(row) + 2);
            key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            key.onClick = [this, &key]
            {
                if (key.isShowing() && key.isEnabled()) choose({Kind::builtin, key.effect->id});
            };
            addChildComponent(key);
        };
        for (size_t p = 0; p < (searchable ? banks.size() : 1); ++p)
            for (size_t i = 0; i < banks[p].size(); ++i)
                if (const auto* effect = ListeningBanks::effect(p, i))
                    wire(banks[p][i], *effect, i, p == 1 && i == 0);
        auto add = [this](juce::TextButton& key, const char* id, const char* text, int order, Kind kind)
        {
            key.setComponentID(id);
            key.setButtonText(u(text));
            key.setTitle(key.getButtonText());
            key.setWantsKeyboardFocus(true);
            key.setExplicitFocusOrder(order);
            key.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            key.onClick = [this, kind] { choose({kind, {}}); };
            addAndMakeVisible(key);
        };
        if (searchable)
        {
            search = std::make_unique<ListeningStart>([this](const ListeningStart::Option& target)
            {
                choose({Kind::find, target.id, target.request});
            }, live ? ListeningStart::Destination::live : ListeningStart::Destination::newDraft,
            [this](bool active)
            {
                showContacts(!active);
                library.setVisible(!active);
                find.setVisible(!active);
                resized();
            }, [this](const StarterEffect& effect) { choose({Kind::builtin, effect.id}); },
            [this](const juce::String& query) { choose({Kind::library, {}, query}); }, previous);
            search->focusEffects = [this](bool forward)
            {
                auto& key = forward ? banks[sections.active()].front() : banks[sections.active()].back();
                if (key.isShowing()) key.grabKeyboardFocus();
            };
            addAndMakeVisible(*search);
            add(find, "listening-find", "听感示例", 8, Kind::find);
            find.onClick = [this] { search->showExamples(); };
            sections.onChange = [this] { showContacts(true); };
            sections.onUp = [this] { banks[sections.active()][4].grabKeyboardFocus(); };
            sections.setExplicitFocusOrder(9);
            addChildComponent(sections);
        }
        add(library, "listening-library", "全部效果和插件  ›", 12, Kind::library);
        add(cancel, "listening-cancel", "取消", 13, Kind::dismiss);
        showContacts(true);
        setSize(600, searchable ? 364 : 308);
    }

    void resized() override
    {
        auto room = getLocalBounds().reduced(14, 10);
        cancel.setBounds(room.removeFromTop(32).removeFromRight(76));
        room.removeFromTop(9);
        if (search)
        {
            const bool results = search->viewingResults();
            auto field = room.withHeight(50);
            search->setBounds(results ? room : field);
            find.setBounds(field.removeFromRight(106).reduced(8, 9));
            room.removeFromTop(56);
        }
        const auto controls = room.removeFromBottom(36).reduced(1, 0);
        library.setBounds(search ? sections.fit(controls, 9) : controls);
        room.removeFromBottom(8);
        const int w = room.getWidth() / 2, h = room.getHeight() / 3;
        for (auto& bank : banks)
            for (int i = 0; i < int(bank.size()); ++i)
                bank[size_t(i)].setBounds(room.getX() + (i % 2) * w, room.getY() + i / 2 * h, w, h);
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colour(0xff141617));
        const auto face = getLocalBounds().toFloat().reduced(.5f);
        g.setColour(juce::Colour(0xff635c4f)); g.drawRoundedRectangle(face, 5.f, 1.f);
        hifi::screenLabel(g, u("添加效果"), {20,10,114,32}, 19.f, hifi::ink);
        hifi::screenText(g, placement,
            {142,10,340,32}, 14.f, live ? hifi::copper : hifi::muted, juce::Justification::centredLeft);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        const auto code = key.getKeyCode();
        if (code == juce::KeyPress::escapeKey)
        {
            if (search && search->viewingResults()) return search->keyPressed(key);
            choose({Kind::dismiss, {}});
            return true;
        }
        if (search && key.getModifiers().isCtrlDown() && code == 'F')
        { search->focusQuery(); return true; }
        if (sections.keyPressed(key)) return true;
        auto& keys = banks[sections.active()];
        for (int i = 0; i < int(keys.size()); ++i)
        {
            if (!keys[size_t(i)].hasKeyboardFocus(false)) continue;
            int next = i;
            if (code == juce::KeyPress::rightKey) ++next;
            else if (code == juce::KeyPress::leftKey) --next;
            else if (code == juce::KeyPress::upKey) next -= 2;
            else if (code == juce::KeyPress::downKey) next += 2;
            else return false;
            if (juce::isPositiveAndBelow(next, int(keys.size()))) keys[size_t(next)].grabKeyboardFocus();
            else if (next >= int(keys.size())) (search ? sections.selectedKey() : library).grabKeyboardFocus();
            else if (search) search->focusQuery();
            return true;
        }
        return false;
    }

private:
    static juce::String u(const char* text) { return juce::String::fromUTF8(text); }
    struct Key final : juce::TextButton
    {
        const StarterEffect* effect = nullptr;
        int bank = 0;
        bool introduced = false;
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            g.fillAll(juce::Colour(0xff141617));
            if (!effect) return;
            const auto face = getLocalBounds().reduced(3);
            // Bring the engraved legends to rest in reading order. Contacts
            // stay visible and clickable at their final positions throughout.
            if (!std::exchange(introduced, true))
                if (auto* skin = dynamic_cast<hifi::LookAndFeel*>(&getLookAndFeel()))
                    skin->motion.read(*this, over, down, 0.f, true);
            const auto touch = hifi::controlPose(*this, over, down, 1.f);
            const float lag = .095f * float(bank);
            const float entering = juce::jlimit(0.f, 1.f, (1.f - touch.position) / (1.f - lag));
            const float light = hasKeyboardFocus(false) ? 1.f : touch.light;
            hifi::inset(g, face);
            const auto bezel = face.toFloat().reduced(1.f);
            if (light > 0 || touch.press > 0)
            {
                g.setColour(hifi::copper.withAlpha(.09f * light + .12f * touch.press));
                g.fillRoundedRectangle(bezel, 4.f);
                g.setColour(hifi::copper.withAlpha(.82f * light)); g.drawRoundedRectangle(bezel, 4.f, 1.4f);
            }
            auto body = face.translated(juce::roundToInt(3.f * touch.light - 8.f * entering),
                                        juce::roundToInt(touch.press + 2.f * entering));
            paintStarterSymbol(g, body.removeFromLeft(56), effect->id, true);
            body.removeFromRight(8);
            hifi::screenLabel(g, getButtonText(), body.withHeight(27).translated(0, 5), 16.f, hifi::ink);
            hifi::screenText(g, u(effect->shortPurpose), body.withTrimmedTop(29).withTrimmedBottom(5),
                13.f, hifi::muted.interpolatedWith(hifi::accent, light), juce::Justification::centredLeft);
        }
    };
    void choose(Choice result)
    {
        auto* box = findParentComponentOfClass<juce::CallOutBox>();
        if (!box || !submit || !isShowing() || !isEnabled() || !box->isCurrentlyModal()) return;
        auto accept = std::move(submit);
        submit = {};
        box->dismiss();
        if (result.kind != Kind::dismiss)
            juce::MessageManager::callAsync([accept = std::move(accept), result] { accept(result); });
    }
    // Lifetime follows this one chooser, including Escape and clicks outside.
    // Keep dismissal in JUCE's modal path so no press reaches a power key.
    struct Shade final : juce::Component
    {
        Anchor position;
        juce::Component::SafePointer<juce::CallOutBox> box;
        void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0x8c050607)); }
        void parentSizeChanged() override
        {
            auto* desk = getParentComponent();
            if (!desk) return;
            setBounds(desk->getLocalBounds());
            if (!box || !position) return;
            const auto anchor = position();
            if (anchor.isEmpty()) box->dismiss();
            else box->updatePosition(anchor, getLocalBounds());
        }
    } shade;
    Submit submit;
    const bool live;
    juce::String placement;
    std::array<std::array<Key, ListeningBanks::slots>, ListeningBanks::count> banks;
    ListeningBanks sections;
    juce::TextButton cancel, library, find;
    std::unique_ptr<ListeningStart> search;

    void showContacts(bool visible)
    {
        for (size_t p = 0; p < banks.size(); ++p)
        {
            for (auto& key : banks[p])
            {
                const bool shown = visible && p == sections.active() && key.effect;
                if (!shown) key.introduced = false;
                key.setVisible(shown);
            }
        }
        sections.setVisible(visible && search != nullptr);
    }
};
}
