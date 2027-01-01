#pragma once
#include "HifiLookAndFeel.h"
#include "EffectSwitchFace.h"
#include "EffectShelf.h"
#include <array>
#include <cmath>
#include <vector>

namespace aura
{
// Identical mouse, keyboard and cancellation behavior for the display and its keys.
class ProgrammeButton : public juce::Button
{
public:
    using juce::Button::Button;
    void mouseDown(const juce::MouseEvent& e) override
    {
        primaryPress=isEnabled() && e.mods.isLeftButtonDown() && !e.mods.isAnyModifierKeyDown();
        if(primaryPress) juce::Button::mouseDown(e); else setState(juce::Button::buttonNormal);
    }
    void mouseDrag(const juce::MouseEvent& e) override
    {
        if(!primaryPress) return;
        if(e.mods.isAnyModifierKeyDown() || !e.mods.isLeftButtonDown())
        {primaryPress=false;setState(juce::Button::buttonNormal);return;}
        juce::Button::mouseDrag(e);
    }
    void mouseUp(const juce::MouseEvent& e) override
    {
        const bool accepted=primaryPress;primaryPress=false;
        if(!accepted || e.mouseWasDraggedSinceMouseDown() || e.mods.isAnyModifierKeyDown()
            || !getLocalBounds().toFloat().contains(e.position)) setState(juce::Button::buttonNormal);
        juce::Button::mouseUp(e);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if(key.getModifiers().isAnyModifierKeyDown()) return false;
        if(isEnabled() && key.isKeyCode(juce::KeyPress::spaceKey)) { triggerClick(); return true; }
        return juce::Button::keyPressed(key);
    }
    void focusGained(FocusChangeType cause) override { juce::Button::focusGained(cause); }
    void focusLost(FocusChangeType cause) override { primaryPress=false;juce::Button::focusLost(cause); }
    void enablementChanged() override { if(!isEnabled()) primaryPress=false;juce::Button::enablementChanged(); }
    void visibilityChanged() override { if(!isVisible()) primaryPress=false;juce::Button::visibilityChanged(); }
private:
    bool primaryPress=false;
};

// Display only confirmed inventory. The owner validates every gesture against
// the live worker; neither the keys nor their lamps maintain a second graph.
class ProgrammeReadout final : public ProgrammeButton
{
public:
    enum class Source { none, saved, live, waiting, draft };
    struct Target
    {
        int lane = -1, slot = -1;
        bool operator==(const Target&) const = default;
    };
    struct Machine
    {
        juce::String name;
        bool bypassed = false;
        Target target{};
        juce::String savedInstance, savedBuiltin;
        // A read-only machine still has timing data. Only target can open
        // an editor or toggle a switch, independent of the displayed order.
        Target liveSlot{};
        bool operator==(const Machine&) const = default;
    };
    struct Row
    {
        juce::String name;
        std::vector<Machine> machines;
        bool master = false, muted = false, solo = false, orderedOutput = false;
        int channelNumber = 0;
        bool routed = false;
        bool operator==(const Row&) const = default;
        juce::String stripLabel() const
        {
            if (master) return juce::String::fromUTF8("主输出");
            if (channelNumber <= 0) return name;
            const auto number = juce::String(channelNumber);
            const bool named = name.isNotEmpty() && !name.equalsIgnoreCase("CHANNEL " + number)
                && !name.equalsIgnoreCase("CH " + number);
            return juce::String::fromUTF8("通道 ") + number + (named ? "  " + name : juce::String());
        }
    };
    struct Data
    {
        Source source = Source::none;
        juce::String title, status;
        // Confirmed whole-graph DSP latency at the prepared output clock; live only.
        juce::String latency, latencyDetail;
        std::vector<Row> rows;
        bool reference = false;
        juce::String presetDetail;
        juce::String devicePeriod;
        bool firstEffectAvailable = false;
        bool editSingleLiveEffect = false;
        bool chooseLiveEffect = false;
        juce::String singleSavedBuiltin;
        juce::String resumeLiveEffect;
        uint64_t effectEpoch = 0;
        Target lastEffect{};
        bool appendAtOutput = false, singleStereoInsert = false;
        juce::String sourcePresetName;
        bool directOutputPair = false;
        bool hasListeningControls = false;
        juce::String pendingEffect;
        uint64_t starterEpoch = 0;
        bool draftSearch = false;
        bool savedVoicing() const noexcept
        {
            return source == Source::saved && singleSavedBuiltin == "intuitive-voicing"
                && rows.size() == 1 && rows.front().machines.size() == 1;
        }
        bool canFindStoppedFader() const noexcept
        {
            return savedVoicing() || (rows.empty() && (source == Source::none
                || (source == Source::saved && firstEffectAvailable)));
        }
        bool savedSeries() const noexcept
        {
            return source == Source::saved && rows.size() == 1 && rows.front().orderedOutput
                && !rows.front().machines.empty();
        }
        bool savedChain() const noexcept { return savedSeries() && rows.front().machines.size() > 1; }
        bool singleSavedInsert() const noexcept { return savedSeries() && rows.front().machines.size() == 1; }
        bool savedGroups = false;
        bool hasSavedFinder() const noexcept
        {
            return source == Source::saved && (savedGroups || savedChain());
        }
        bool operator==(const Data&) const = default;
    };
    ProgrammeReadout() : ProgrammeButton(juce::String::fromUTF8("打开机柜"))
    {
        setComponentID("programme-readout"); setWantsKeyboardFocus(true);
        setTitle(juce::String::fromUTF8("声音组合 · 打开机柜"));
        setMouseClickGrabsKeyboardFocus(true); setRepaintsOnMouseActivity(true);
    }
    const Data& data() const noexcept { return observed; }
    std::function<void(juce::Component&)> onTiming;
    std::function<void(uint64_t)> onSearch;
    std::function<void()> onDraftSearch;
    std::function<void(juce::String)> onSavedEffect;
    std::function<void(juce::String, juce::Component&)> onSavedStrip;
    juce::Component& searchAnchor() { return searchKey && searchKey->isVisible() ? static_cast<juce::Component&>(*searchKey) : *this; }
    std::function<void(uint64_t, Target)> onEffect;
    std::function<void(uint64_t, Target, bool)> onBypass;
    void setPowerContext(bool comparing, bool matched)
    {
        if (comparison == comparing && levelMatched == matched) return;
        comparison = comparing;
        levelMatched = matched;
        refreshPowerKeys();
    }
    std::function<void(uint64_t)> onAppend;
    std::function<void()> onSavedAppend;
    void setAppendAvailable(bool available)
    {
        appendEnabled = available;
        if (appendKey) appendKey->setEnabled(available);
    }
    void setSimpleStart(bool value)
    {
        if (simpleStart == value) return;
        simpleStart = value;
        layoutEffects(true);
        layoutTiming();
        repaint();
    }
    void resized() override { layoutEffects(true); layoutTiming(); }
    const juce::String& getText() const noexcept { return inventory; }
    bool offersFirstEffect() const noexcept
    {
        return observed.source == Source::none || (observed.rows.empty() && observed.firstEffectAvailable
            && (observed.source == Source::saved || observed.source == Source::live));
    }
    juce::Rectangle<int> actionScreenBounds() const { return localAreaToGlobal(actionBounds()); }
    juce::String actionCaption() const
    {
        return juce::String::fromUTF8(offersFirstEffect() ? "添加效果"
            : observed.source == Source::live && observed.resumeLiveEffect.isNotEmpty() ? "继续调音"
            : ((observed.source == Source::live && observed.editSingleLiveEffect)
                || observed.singleSavedInsert()
                || (observed.source == Source::saved && observed.singleSavedBuiltin.isNotEmpty())) ? "调节效果"
            : observed.source == Source::live && observed.chooseLiveEffect ? "选择效果"
            : observed.source == Source::draft ? "继续调音" : "打开效果架");
    }
    void setNavigationAvailable(bool available)
    {
        setEnabled(available);
        setMouseCursor(available ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
        auto tip = baseTooltip;
        if (available) tip += juce::String::fromUTF8("\n点击或按 Enter / Space ") + actionCaption();
        if (available && observed.effectEpoch && (observed.chooseLiveEffect || observed.editSingleLiveEffect))
            tip += juce::String::fromUTF8("\nCtrl+F  按效果名、听感或通道查找");
        if (available && observed.starterEpoch)
            tip += juce::String::fromUTF8("\nCtrl+F  按听感找推子，确认添加前保持直通");
        if (available && observed.draftSearch)
            tip += juce::String::fromUTF8(observed.hasSavedFinder()
                ? "\nCtrl+F  查找已保存的效果和听感推子" : observed.savedVoicing()
                ? "\nCtrl+F  在已保存的直觉调音中查找推子" : "\nCtrl+F  查找听感并添加到草稿，不启动播放");
        setTooltip(tip);
    }
    void update(Data value)
    {
        if (value.source != Source::live || value.latency.trim().isEmpty())
        { value.latency = {}; value.latencyDetail = {}; value.devicePeriod = {}; }
        // A retained editor is not a fresh inventory observation. Never show
        // the old saved/live machines as if they belonged to the current draft.
        if (value.source == Source::draft) { value.rows.clear(); value.reference = false; value.presetDetail = {}; }
        if (value.source != Source::live || !value.rows.empty() || value.reference) value.directOutputPair = false;
        if (!value.directOutputPair || !value.firstEffectAvailable) value.starterEpoch = 0;
        if (!value.canFindStoppedFader() && !value.hasSavedFinder()) value.draftSearch = false;
        if (observed == value && getText().isNotEmpty()) return;
        const bool refreshKeys = observed.effectEpoch != value.effectEpoch || observed.starterEpoch != value.starterEpoch
            || observed.draftSearch != value.draftSearch || !sameKeyLayout(observed.rows, value.rows)
            || observed.savedGroups != value.savedGroups || (value.hasSavedFinder() && observed.rows != value.rows)
            || observed.source != value.source || observed.lastEffect != value.lastEffect
            || observed.editSingleLiveEffect != value.editSingleLiveEffect
            || observed.chooseLiveEffect != value.chooseLiveEffect || observed.appendAtOutput != value.appendAtOutput
            || observed.singleStereoInsert != value.singleStereoInsert || observed.hasListeningControls != value.hasListeningControls;
        const bool refreshLamps = observed.rows != value.rows || observed.reference != value.reference;
        const bool refreshTiming = observed.effectEpoch != value.effectEpoch || observed.latency != value.latency
            || observed.devicePeriod != value.devicePeriod || observed.latencyDetail != value.latencyDetail;
        const bool reflow = simpleStart && (refreshKeys || observed.status != value.status);
        if (observed.status != value.status)
        {
            // Keep the pilot beside its caption, including short live states.
            // The text and its measured width are independent of window size.
            statusCaption = fit(value.status, 11, 158);
            statusWidth = juce::jlimit(0, 158, int(std::ceil(width(statusCaption, 11))) + 3);
        }
        if (refreshKeys)
        {
            rememberShelf();
            if (value.source == Source::none)
            {
                savedAnchor.clear();
                savedSelection.clear();
                beforeAppend.clear();
            }
            else if (value.source == Source::saved && !beforeAppend.empty())
            {
                // Only follow an actual extension of this exact order. A
                // cancelled picker or another preset cannot invent a tail.
                if (value.savedChain())
                {
                    const auto& chain = value.rows.front().machines;
                    if (chain.size() > beforeAppend.size()
                        && std::equal(beforeAppend.begin(), beforeAppend.end(), chain.begin(),
                            [](const auto& id, const auto& m) { return id.isNotEmpty() && m.savedInstance == id; }))
                        savedSelection = chain.back().savedInstance;
                }
                beforeAppend.clear();
            }
        }
        observed = std::move(value);
        if (refreshTiming) timingKey.reset();
        if (refreshTiming || reflow) layoutTiming();
        if (refreshKeys) layoutEffects();
        else if (simpleStart && refreshTiming && observed.source == Source::live) { layoutEffects(true); refreshPowerKeys(); }
        else if (refreshLamps) refreshPowerKeys();
        setTitle(juce::String::fromUTF8("声音组合 · ") + actionCaption());
        auto full = observed.title + "\n" + observed.status;
        if (observed.latency.isNotEmpty()) full += "\n" + observed.latency;
        if (observed.devicePeriod.isNotEmpty()) full += "\n" + observed.devicePeriod;
        if (observed.latencyDetail.isNotEmpty()) full += "\n" + observed.latencyDetail;
        if (observed.source == Source::saved)
            full += juce::String::fromUTF8("\n已保存的机器清单；尚未运行，未核验插件是否可用。");
        else if (observed.source == Source::live)
            full += juce::String::fromUTF8("\n来自已确认的运行中处理器。");
        if (observed.reference) full += juce::String::fromUTF8("\n原声对照：机器仍处理，处理声不送主输出。");
        // A template description can survive substantial tuning. Keep it in
        // Data for the explicit preset-origin action, outside current state.
        auto tip = observed.title.replaceCharacters("\r\n\t", "   ").substring(0, 80) + "\n" + observed.status;
        if (observed.sourcePresetName.isNotEmpty() && !observed.rows.empty())
        {
            const auto source = juce::String::fromUTF8("\n原预设名  ")
                + observed.sourcePresetName.replaceCharacters("\r\n\t", "   ").substring(0, 80);
            full += source;
            tip += source;
        }
        if (observed.latency.isNotEmpty()) tip += juce::String::fromUTF8(" · ") + observed.latency;
        if (observed.devicePeriod.isNotEmpty()) tip += juce::String::fromUTF8(" · ") + observed.devicePeriod;
        if (observed.latencyDetail.isNotEmpty()) tip += "\n" + observed.latencyDetail;
        if (observed.reference) tip += juce::String::fromUTF8("\n原声对照：机器仍在处理");
        if (observed.resumeLiveEffect.isNotEmpty())
        {
            const auto lastEffect = juce::String::fromUTF8("\n上次调节 · ") + observed.resumeLiveEffect;
            full += lastEffect;
            tip += lastEffect;
        }
        juce::StringArray preview;
        const Machine* firstMachine = nullptr;
        int machineCount = 0, bypassed = 0, muted = 0, solo = 0;
        for (const auto& row : observed.rows)
        {
            muted += int(row.muted); solo += int(row.solo);
            full += "\n" + (row.routed ? row.stripLabel() : row.name);
            if (row.muted) full += juce::String::fromUTF8(" · 静音");
            if (row.solo) full += juce::String::fromUTF8(" · 独听");
            for (const auto& machine : row.machines)
            {
                if (firstMachine == nullptr) firstMachine = &machine;
                const auto prefix = row.orderedOutput ? juce::String(machineCount + 1).paddedLeft('0', 2) + " " : juce::String();
                full += "\n  " + prefix + machine.name + (machine.bypassed ? juce::String::fromUTF8(" [已关闭，信号旁通]") : juce::String());
                ++machineCount;
                bypassed += int(machine.bypassed);
                if (preview.size() < 4)
                    preview.add((row.routed && !row.orderedOutput ? row.stripLabel() + " / " : juce::String())
                        + prefix + machine.name.replaceCharacters("\r\n\t", "   ").substring(0, 40)
                        + juce::String::fromUTF8(machine.bypassed ? " [已关闭]" : "")
                        + juce::String::fromUTF8(row.muted ? " [静音]" : "")
                        + juce::String::fromUTF8(row.solo ? " [独听]" : ""));
            }
        }
        if (observed.source == Source::waiting)
        {
            const auto line = "\n" + waitingCaption();
            tip += line;
            full += line;
        }
        else if (observed.source == Source::draft) tip += juce::String::fromUTF8("\n调音与接线保留在机柜中，尚未应用。");
        else if (observed.directOutputPair)
        {
            const auto path = juce::String::fromUTF8("\n输入 → 直通 → 输出。未添加效果，仍受主音量控制。");
            tip += path;
            full += path;
        }
        else if (observed.source != Source::none && !machineCount) tip += juce::String::fromUTF8("\n尚未添加效果");
        else if (machineCount)
        {
            tip += juce::String::fromUTF8("\n效果清单 · ") + juce::String(machineCount)
                + juce::String::fromUTF8(" 台：") + preview.joinIntoString(juce::String::fromUTF8("、"));
            if (machineCount > preview.size()) tip += juce::String::fromUTF8(" · 另 ") + juce::String(machineCount - preview.size()) + juce::String::fromUTF8(" 台");
        }
        juce::StringArray states;
        if (bypassed) states.add(juce::String::fromUTF8("已关闭 ") + juce::String(bypassed) + juce::String::fromUTF8(" 台"));
        if (muted) states.add(juce::String::fromUTF8("静音 ") + juce::String(muted) + juce::String::fromUTF8(" 组"));
        if (solo) states.add(juce::String::fromUTF8("独听 ") + juce::String(solo) + juce::String::fromUTF8(" 组"));
        if (!states.isEmpty()) tip += "\n" + states.joinIntoString(juce::String::fromUTF8(" · "));
        summary = juce::String::fromUTF8("效果 ") + juce::String(machineCount) + juce::String::fromUTF8(" 台");
        if (bypassed)
            summary += juce::String::fromUTF8(" · 已关闭 ") + juce::String(bypassed) + juce::String::fromUTF8(" 台");
        singleMachineName = machineCount == 1 ? firstMachine->name.replaceCharacters("\r\n\t", "   ").trim() : juce::String();
        singleMachineBypassed = machineCount == 1 && firstMachine->bypassed;
        if (machineCount)
            full += juce::String::fromUTF8("\n效果顺序见混音台，分支见接线。");
        inventory=full; baseTooltip=tip;
        setDescription(full); setNavigationAvailable(isEnabled()); repaint();
    }
    void paintButton(juce::Graphics& g, bool highlighted, bool down) override
    {
        const auto w = getWidth();
        if (w < 220 || getHeight() < 80) return;
        if (simpleDraftRow())
        {
            const auto key = actionBounds();
            const auto label = getLocalBounds().withRight(key.getX() - 14);
            const auto middle = label.getCentreY();
            hifi::screenText(g, fit(observed.title, 19, label.getWidth()), label.withY(middle - 26).withHeight(25), 19.f, hifi::ink);
            hifi::screenText(g, observed.status, label.withY(middle + 2).withHeight(22), 14.f, hifi::copper);
            paintActionKey(g, key, highlighted, down);
            return;
        }
        if (simpleDirect())
        {
            const auto key = actionBounds();
            paintActionKey(g, key, highlighted, down);
            const auto end = timingKey ? timingKey->getX() - 12 : w;
            const auto room = getLocalBounds().withRight(end).withLeft(key.getRight() + 20);
            if (room.getWidth() >= 38)
            {
                const auto caption = juce::String::fromUTF8(room.getWidth() >= 148 ? "直通  ·  未添加效果" : "直通");
                hifi::screenText(g, caption, room, 14.f, hifi::muted, juce::Justification::centredLeft);
            }
            return;
        }
        if (observed.source == Source::none)
        {
            if (simpleStart && w >= 330)
            {
                const auto key = actionBounds();
                paintActionKey(g, key, highlighted, down);
                const auto area = getLocalBounds().withLeft(key.getRight() + 24);
                const auto words = juce::String::fromUTF8(area.getWidth() >= 266
                    ? "均衡  ·  音色  ·  空间  ·  插件" : "音色  ·  空间");
                hifi::screenText(g, words, area, 14.f, hifi::muted, juce::Justification::centredLeft);
                return;
            }
            if (w >= 330)
            {
                if (!searchKey)
                {
                    const auto line = observed.status.isEmpty() ? juce::String::fromUTF8("尚未添加效果") : observed.status;
                    hifi::screenText(g, line, {0, actionBounds().getY(), w - 146, actionBounds().getHeight()}, 16, hifi::ink);
                }
                paintActionKey(g, actionBounds(), highlighted, down);
            }
            else paintActionKey(g, {0, (getHeight() - 46) / 2, 184, 46}, highlighted, down);
            return;
        }
        const auto colour = observed.source == Source::live ? hifi::ink : juce::Colour(0xffd7c5a1);
        const bool showLatency = observed.source == Source::live && observed.latency.isNotEmpty();
        const int right = statusWidth;
        const bool compact = w < 330;
        const int keyWidth = compact ? 106 : 130;
        constexpr int keyGap = 12;
        const int timingWidth = w - keyWidth - keyGap;
        const bool stoppedFind = observed.draftSearch && searchKey && searchKey->isVisible();
        const int readoutWidth = stoppedFind ? searchKey->getX() - 8
            : appendKey ? appendKey->getX() - 6 : (compact ? w : timingWidth);
        const int titleWidth = timingKey && timingByTitle() ? timingKey->getX() - 14 : w - right - 26;
        hifi::screenText(g, fit(observed.title, 20, titleWidth), {0, 0, titleWidth, 26}, 20, hifi::ink);
        hifi::screenText(g, statusCaption, {w - right, 4, right, 18}, 11, colour, juce::Justification::centredRight);
        const auto dot = juce::Rectangle<float>(float(w - right - 12), 10.f, 6.f, 6.f);
        // A display status symbol emits the same ink as its neighbouring text.
        // Keep the hollow non-live symbol hollow beneath a weak optical edge.
        g.setColour(colour.withAlpha(.05f)); g.drawEllipse(dot.expanded(1.1f), 1.8f);
        g.setColour(colour.withAlpha(.10f)); g.drawEllipse(dot.expanded(.45f), 1.2f);
        g.setColour(colour.withAlpha(.7f));
        if (observed.source == Source::live) g.fillEllipse(dot);
        else g.drawEllipse(dot, 1.f);
        g.setColour(hifi::ink.withAlpha(.12f)); g.drawHorizontalLine(32, 0, float(w));
        if (observed.source == Source::draft)
            hifi::screenText(g, juce::String::fromUTF8("机柜编辑中"), {0, 38, readoutWidth, 22}, 14, colour);
        else if (observed.source == Source::waiting)
            hifi::screenText(g, fit(waitingCaption(), 14, readoutWidth), {0, 38, readoutWidth, 22}, 14,
                observed.pendingEffect.isEmpty() ? hifi::muted : hifi::copper);
        else if (observed.directOutputPair)
            paintDirectPair(g, {0, 38, searchKey ? searchKey->getX() - 8 : readoutWidth, 22});
        else if (observed.singleSavedInsert() && appendKey)
        {
            // The whole left key still edits the named effect. Adding a
            // second one never takes over that click or the Enter key.
            auto key = actionBounds().withLeft(0).withRight(readoutWidth);
            drawKey(g, *this, key, {}, false, highlighted, down);
            key = key.reduced(8, 2).translated(0, down ? 1 : 0);
            const bool wide = key.getWidth() >= 176;
            const auto action = key.removeFromRight(wide ? 64 : 40);
            hifi::screenText(g, juce::String::fromUTF8(wide ? "调节  ›" : "调节"), action, 13.f, hifi::copper,
                             juce::Justification::centredRight);
            if (singleMachineBypassed)
                hifi::screenText(g, juce::String::fromUTF8(wide ? "已关闭" : "关"), key.removeFromRight(wide ? 48 : 18),
                                 13.f, hifi::muted, juce::Justification::centred);
            hifi::screenText(g, fit(singleMachineName, 14, key.getWidth()), key, 14,
                             singleMachineBypassed ? hifi::muted : colour);
        }
        else if (observed.source != Source::none && observed.rows.empty())
        {
            if (!stoppedFind && !(simpleStart && observed.source == Source::live && observed.status == juce::String::fromUTF8("未添加效果")))
                hifi::screenText(g, juce::String::fromUTF8("尚未添加效果"), {0, 38, readoutWidth, 22}, 14, colour);
        }
        else if (observed.source != Source::none && effectKeys.empty() && stripKeys.empty() && liveKeys.empty())
        {
            auto reading = juce::Rectangle<int>{0, 38, readoutWidth, 22};
            if (observed.resumeLiveEffect.isNotEmpty() && singleMachineName.isEmpty())
                hifi::screenText(g, fit(juce::String::fromUTF8("上次 · ") + observed.resumeLiveEffect, 14, reading.getWidth()),
                    reading, 14, colour);
            else if (singleMachineName.isEmpty())
                hifi::screenText(g, fit(summary, 14, reading.getWidth()), reading, 14, colour);
            else
            {
                // The name confirms what the user just added. Keep bypass
                // visible even when the plugin name needs truncation.
                if (singleMachineBypassed)
                    hifi::screenText(g, juce::String::fromUTF8("已关闭"), reading.removeFromRight(58), 13,
                        hifi::muted, juce::Justification::centredRight);
                hifi::screenText(g, fit(singleMachineName, 14, reading.getWidth() - 8), reading, 14, colour);
            }
        }
        if (showLatency && !timingKey)
        {
            auto timing = observed.latency;
            const auto pair = timing + juce::String::fromUTF8("  /  ") + observed.devicePeriod;
            if (observed.devicePeriod.isNotEmpty() && width(pair, 13) <= float(timingWidth)) timing = pair;
            hifi::screenText(g, fit(timing, 13, timingWidth), {0, 62, timingWidth, 22}, 13, hifi::copper);
        }
        if (appendKey && appendKey->isPrimaryAdd())
        {
            // The machine name is already an editor key. Preserve the
            // parent focus cue for Enter/Space without a second caption.
            if (hasKeyboardFocus(false) && observed.savedChain())
            {
                g.setColour(hifi::copper);
                g.drawRoundedRectangle(actionBounds().withLeft(0).withRight(appendKey->getX() - 10).toFloat(), 3.f, 1.5f);
            }
            if (hasKeyboardFocus(false) && liveShelf)
            {
                g.setColour(hifi::copper);
                g.drawRoundedRectangle(liveShelf->getBounds().toFloat(), 3.f, 1.5f);
            }
            else if (hasKeyboardFocus(false) && !liveKeys.empty())
            {
                auto keys = liveKeys.front().name->getBounds();
                if (moreKey) keys = keys.getUnion(moreKey->getBounds());
                for (const auto& pair : liveKeys)
                {
                    if (!pair.name) break;
                    if (pair.power->target == observed.lastEffect) { keys = pair.name->getBounds(); break; }
                    keys = keys.getUnion(pair.name->getBounds());
                }
                g.setColour(hifi::copper);
                g.drawRoundedRectangle(keys.toFloat().expanded(.5f), 3.f, 1.5f);
            }
            return;
        }
        auto action = actionBounds();
        if (searchKey && searchKey->isVisible() && action.intersects(searchKey->getBounds())) action.setRight(searchKey->getX() - 2);
        paintActionKey(g, action, highlighted, down);
    }
private:
    juce::String waitingCaption() const
    {
        return observed.pendingEffect.isEmpty() ? juce::String::fromUTF8("机器清单待确认")
            : juce::String::fromUTF8("正在接入  ") + observed.pendingEffect + juce::String::fromUTF8("…");
    }
    bool simpleDirect() const noexcept
    {
        // Only the verified, actionable stereo pass-through shares the
        // empty rack face. Keep warnings and uncertain routes on display.
        return simpleStart && getWidth() >= 440 && observed.source == Source::live
            && observed.directOutputPair && observed.starterEpoch && (observed.latency.isEmpty() || onTiming);
    }
    bool timingByTitle() const noexcept
    {
        return simpleStart && getWidth() >= 520 && observed.source == Source::live
            && !observed.rows.empty() && (observed.latency.isEmpty() || onTiming);
    }
    bool simpleDraftRow() const noexcept
    {
        return simpleStart && observed.source == Source::draft && getWidth() >= 300;
    }
    juce::Rectangle<int> actionBounds() const
    {
        if (simpleDraftRow()) return getLocalBounds().withSizeKeepingCentre(136, 42).withRightX(getWidth());
        const bool compact = getWidth() < 330;
        if (simpleStart && !compact && (observed.source == Source::none || simpleDirect()))
            return {0, (getHeight() - 42) / 2, 186, 42};
        const int w = compact ? 106 : 130;
        const int y = observed.source == Source::none && !compact ? (getHeight() - 36) / 2 : compact ? 61 : 41;
        return {getWidth() - w, y, w, juce::jmin(36, getHeight() - y)};
    }
    class SearchKey final : public ProgrammeButton
    {
    public:
        explicit SearchKey(bool draft = false)
            : ProgrammeButton(juce::String::fromUTF8(draft ? "查找听感" : "查找效果")), forDraft(draft)
        {
            setComponentID("programme-find");
            setTitle(juce::String::fromUTF8("查找效果与听感推子"));
            setTooltip(juce::String::fromUTF8("按效果名、听感或通道查找    Ctrl+F"));
            setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void showSavedGroups()
        {
            savedCaption = juce::String::fromUTF8("查找效果");
            compactCount.clear();
            setTitle(juce::String::fromUTF8("按通道、效果名或听感查找"));
            setTooltip(getTitle() + juce::String::fromUTF8("    Ctrl+F"));
        }
        void showCount(int count, int shown, bool live = false)
        {
            const auto total = juce::String::fromUTF8("全部 ") + juce::String(count) + juce::String::fromUTF8(" 台");
            savedCaption = count > shown ? total : juce::String::fromUTF8("查找效果");
            compactCount = !live && count > shown ? "+" + juce::String(count - shown) : juce::String();
            setTitle(juce::String::fromUTF8(live ? "查找运行中的效果 · " : "查找已保存的效果 · ") + total);
            setTooltip(getTitle() + juce::String::fromUTF8("    Ctrl+F"));
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const bool focus = hasKeyboardFocus(false);
            const auto tint = !isEnabled() ? hifi::muted : over || focus ? hifi::ink : hifi::copper;
            const auto frame = getLocalBounds().toFloat();
            hifi::lacquerGlass(g, frame, 4.f);
            const auto cap = frame.reduced(2.f).withTrimmedBottom(2.f).translated(0, down ? 1.5f : 0.f);
            g.setColour(tint.withAlpha(down ? .24f : over ? .16f : .08f));
            g.fillRoundedRectangle(cap, 3.f);
            g.setColour(tint.withAlpha(focus ? 1.f : .55f));
            g.drawRoundedRectangle(cap, 3.f, focus ? 1.5f : 1.f);
            const bool labelled = getWidth() >= 94;
            if (!labelled && compactCount.isNotEmpty())
                return hifi::screenText(g, compactCount, cap.getSmallestIntegerContainer(), 13.f, tint, juce::Justification::centred);
            const auto centre = labelled ? juce::Point<float>{16.f, cap.getCentreY()} : cap.getCentre();
            const float r = juce::jmin(5.5f, cap.getHeight() * .26f);
            const auto lens = juce::Rectangle<float>(2*r, 2*r).withCentre(centre.translated(-.35f*r, -.35f*r));
            const auto tail = juce::Line<float>(centre.translated(.35f*r, .35f*r), centre.translated(1.35f*r, 1.35f*r));
            g.setColour(tint.withAlpha(.16f)); g.drawEllipse(lens, 3.6f); g.drawLine(tail, 3.6f);
            g.setColour(tint); g.drawEllipse(lens, 1.6f); g.drawLine(tail, 1.8f);
            if (forDraft && getWidth() >= 260)
            {
                auto legend = getLocalBounds().reduced(10, 0).withTrimmedLeft(19).translated(0, down ? 1 : 0);
                hifi::screenText(g, juce::String::fromUTF8("查找听感"), legend.removeFromLeft(82), 14.f,
                                 isEnabled() ? hifi::ink : hifi::muted);
                hifi::screenText(g, juce::String::fromUTF8("低音  ·  人声  ·  声场"), legend, 13.f, hifi::muted);
            }
            else if (labelled)
                hifi::screenText(g, savedCaption.isNotEmpty() ? savedCaption : juce::String::fromUTF8("查找听感"), cap.withTrimmedLeft(25.f).getSmallestIntegerContainer(),
                                 13.f, tint, juce::Justification::centred);
        }
    private:
        const bool forDraft;
        juce::String savedCaption, compactCount;
    };
    bool simpleStart = false;
    std::unique_ptr<SearchKey> searchKey;
    class TimingKey final : public ProgrammeButton
    {
    public:
        TimingKey() : ProgrammeButton(juce::String::fromUTF8("延迟明细"))
        {
            setComponentID("programme-timing");
            setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const bool lit = over || down || hasKeyboardFocus(false);
            if (lit)
            {
                g.setColour(hifi::copper.withAlpha(down ? .23f : .12f));
                g.fillRoundedRectangle(getLocalBounds().toFloat(), 3.f);
            }
            const auto ink = lit ? hifi::ink : hifi::copper;
            auto bounds = getLocalBounds().reduced(2, 0);
            const bool wide = bounds.getWidth() >= 220;
            const auto cue = bounds.removeFromRight(wide ? 50 : 14);
            hifi::screenText(g, label, bounds, 13, ink);
            hifi::screenText(g, juce::String::fromUTF8(wide ? "明细 ▾" : "▾"), cue, 13, ink, juce::Justification::centredRight);
        }
        juce::String label;
    };
    std::unique_ptr<TimingKey> timingKey;
    void layoutTiming()
    {
        if (!onTiming || observed.latency.isEmpty() || observed.source != Source::live || getWidth() < 220 || getHeight() < 80)
        { timingKey.reset(); return; }
        if (!timingKey)
        {
            timingKey = std::make_unique<TimingKey>();
            timingKey->setTitle(observed.latency + "  " + observed.devicePeriod + juce::String::fromUTF8(" · 查看延迟明细"));
            timingKey->setTooltip(observed.latencyDetail + juce::String::fromUTF8("\n点击查看各效果的延迟和设备缓冲。"));
            timingKey->onClick = [this]
            {
                if (timingKey && timingKey->isShowing() && timingKey->isEnabled() && onTiming) onTiming(*timingKey);
            };
            addAndMakeVisible(*timingKey);
        }
        if (simpleDirect() || timingByTitle())
        {
            timingKey->label = fit(observed.latency, 13, 154);
            const int w = juce::roundToInt(width(timingKey->label, 13)) + 26;
            const bool alone = simpleDirect();
            timingKey->setBounds(getWidth() - w - (alone ? 0 : statusWidth + 30),
                                 alone ? (getHeight() - 32) / 2 : 0, w, alone ? 32 : 26);
            return;
        }
        const int available = getWidth() - (getWidth() < 330 ? 118 : 142);
        const int cue = available >= 224 ? 50 : 14;
        const auto pair = observed.latency + juce::String::fromUTF8("  /  ") + observed.devicePeriod;
        auto reading = observed.devicePeriod.isNotEmpty() && width(pair, 13) + cue + 10 <= available ? pair : observed.latency;
        if (width(reading, 13) + cue + 10 > available) reading = reading.fromFirstOccurrenceOf(" ", false, false);
        timingKey->label = fit(reading, 13, available - cue - 6);
        timingKey->setBounds(0, 62, juce::jmin(available, juce::roundToInt(width(timingKey->label, 13)) + cue + 14),
            juce::jmin(24, getHeight() - 62));
    }
    // Each key belongs to one displayed slot, even if two plugins have the same name.
    // Replacing the components invalidates queued JUCE clicks from an older graph.
    class ShelfButton : public ProgrammeButton
    {
    public:
        using ProgrammeButton::ProgrammeButton;
        void focusGained(FocusChangeType cause) override
        {
            ProgrammeButton::focusGained(cause);
            if (cause != focusChangedByMouseClick)
                if (auto* shelf = findParentComponentOfClass<EffectShelf>()) shelf->reveal(*this);
        }
        bool keyPressed(const juce::KeyPress& press) override
        {
            if (auto* shelf = findParentComponentOfClass<EffectShelf>())
            {
                if (shelf->navigate(*this, press)) return true;
                if (!press.getModifiers().isAnyModifierKeyDown()
                    && (press.isKeyCode(juce::KeyPress::spaceKey) || press.isKeyCode(juce::KeyPress::returnKey))
                    && !shelf->includes(*this))
                {
                    // A wheel gesture can move the focused switch out of
                    // sight. Show it first; never toggle an invisible insert.
                    shelf->reveal(*this);
                    return true;
                }
            }
            return ProgrammeButton::keyPressed(press);
        }
    };
    class EffectKey final : public ShelfButton
    {
    public:
        EffectKey(const juce::String& title, juce::String caption, bool bypass, bool recent, bool primary = false)
            : ShelfButton(title), label(std::move(caption)), bypassed(bypass), last(recent), primaryAdd(primary)
        {
            setTitle(title); setTooltip(title); setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void showState(const juce::String& title, const juce::String& caption, bool bypass)
        {
            if (getTitle() == title && bypassed == bypass && label == caption) return;
            setTitle(title); setTooltip(title);
            label = caption;
            bypassed = bypass;
            repaint();
        }
        void setSavedPosition(int slot) { savedPosition = juce::String(slot).paddedLeft('0', 2); }
        void showChannel(juce::String caption, int pixels, bool muted, bool solo)
        {
            if (channel == caption && channelWidth == pixels && channelMuted == muted && channelSolo == solo) return;
            channel = std::move(caption);
            channelWidth = pixels;
            channelMuted = muted;
            channelSolo = solo;
            repaint();
        }
        void showAdd(bool primary, int w)
        {
            const auto title = juce::String::fromUTF8(primary ? "添加效果" : "在输出端添加效果");
            primaryAdd = primary;
            showState(title, juce::String::fromUTF8(primary ? "+ 添加效果"
                : w == 100 ? "+ 输出效果" : w == 66 ? "+ 效果" : "+"), false);
            setButtonText(title);
            setTooltip(juce::String::fromUTF8("在输出音量之前添加效果。标有「添加并试听」的效果点选后直接接入。"));
        }
        bool isPrimaryAdd() const noexcept { return primaryAdd; }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            if (primaryAdd) { drawKey(g, *this, getLocalBounds(), label, true, over, down); return; }
            if (savedPosition.isNotEmpty())
            {
                const int drop = drawKey(g, *this, getLocalBounds(), {}, false, over, down);
                auto captionArea = getLocalBounds().reduced(6, 4).translated(0, drop);
                const auto number = captionArea.removeFromLeft(24);
                const auto accent = isEnabled() && !bypassed ? hifi::copper : hifi::muted;
                hifi::screenText(g, savedPosition, number, 13.f, accent, juce::Justification::centred);
                g.setColour(accent.withAlpha(.38f));
                g.fillRect(captionArea.removeFromLeft(1).reduced(0, 4));
                if (bypassed)
                    hifi::screenText(g, juce::String::fromUTF8("关"), captionArea.removeFromRight(18), 13.f,
                                     hifi::muted, juce::Justification::centred);
                hifi::screenText(g, label, captionArea.withTrimmedLeft(4), 13.f,
                    isEnabled() && !bypassed ? hifi::ink : hifi::muted, juce::Justification::centred);
                return;
            }
            const int drop = drawKey(g, *this, getLocalBounds(), {}, last, over, down);
            if (last)
            {
                g.setColour(hifi::copper);
                g.fillRoundedRectangle(5.f, 6.f + float(drop), 2.f, float(getHeight() - 14), 1.f);
            }
            auto words = getLocalBounds().withTrimmedLeft(last ? 8 : 4).withTrimmedRight(4).translated(0, drop);
            if (channelWidth)
            {
                const auto group = words.removeFromLeft(channelWidth);
                const auto colour = channelMuted ? juce::Colour(0xfff39d83)
                    : channelSolo ? juce::Colour(0xff98e2b9) : hifi::copper;
                hifi::screenText(g, channel, group.withTrimmedRight(6), 13.f, colour,
                    juce::Justification::centred);
                g.setColour(colour.withAlpha(.4f));
                g.fillRect(group.getRight() - 3, 6, 1, getHeight() - 12);
            }
            hifi::screenText(g, label, words, 13.f,
                !isEnabled() || bypassed ? hifi::muted : hifi::ink, juce::Justification::centred);
        }
    private:
        juce::String label, savedPosition, channel;
        int channelWidth = 0;
        bool channelMuted = false, channelSolo = false;
        bool bypassed, last, primaryAdd;
    };
    // Acknowledgements change the lamp and caption in place. Do not destroy
    // the focused button (or a neighbour under the pointer) on a level change.
    static bool sameKeyLayout(const std::vector<Row>& a, const std::vector<Row>& b)
    {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const Row& x, const Row& y)
        {
            return x.name == y.name && x.master == y.master && x.orderedOutput == y.orderedOutput
                && x.channelNumber == y.channelNumber && x.routed == y.routed
                && std::equal(x.machines.begin(), x.machines.end(), y.machines.begin(), y.machines.end(),
                    [](const Machine& l, const Machine& r) { return l.target == r.target && l.name == r.name; });
        });
    }
    class PowerKey final : public ShelfButton
    {
    public:
        static constexpr int iconWidth = 28, shortWidth = 52, fullWidth = 100;
        PowerKey(ProgrammeReadout& display, Target position, EffectKey& key, juce::String description, juce::String caption,
                 juce::String strip, juce::String shortStrip)
            : ShelfButton(description), target(position), readout(display), nameKey(key), detail(std::move(description)),
              label(std::move(caption)), channel(std::move(strip)), abbreviation(std::move(shortStrip))
        {
            setComponentID("programme-power-" + juce::String(target.lane) + "-" + juce::String(target.slot));
            setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void showState(bool bypass, bool comparing, bool matched, const Row& row)
        {
            const bool muted = row.routed && row.channelNumber > 0 && row.muted;
            const bool solo = row.routed && row.channelNumber > 0 && row.solo;
            const auto state = juce::String::fromUTF8(muted ? "静音" : solo ? "独听" : "");
            const auto context = state.isEmpty() ? juce::String() : juce::String::fromUTF8("  ·  通道") + state;
            const auto off = bypass ? juce::String::fromUTF8(" 已关闭") : juce::String();
            const auto available = nameKey.getWidth() - 11;
            // The illuminated switch always reflects the processor. Make
            // room for the separate channel state before hiding its name.
            const auto suffix = state.isNotEmpty() && available < 120 ? juce::String{} : off;
            const bool editHint = readout.appendKey && readout.appendKey->isPrimaryAdd() && readout.observed.editSingleLiveEffect;
            const auto hint = editHint && available >= 140 ? juce::String::fromUTF8("    调节 ›") : juce::String();
            int space = available - int(readout.width(suffix + hint, 13));
            if (abbreviation.isNotEmpty())
            {
                // A channel name is useful only while there is still room
                // to recognise the effect. Narrow keys use the rack number.
                const auto note = state.isEmpty() ? juce::String{} : " " + state;
                const auto budget = state.isEmpty() ? space * .46f : juce::jmin(space - 36.f, space * .63f);
                auto badge = channel.isNotEmpty() && readout.width(channel + note, 13) + 10 <= budget
                    ? channel + note : abbreviation + note;
                if (!state.isEmpty() && readout.width(badge, 13) + 42 > space) badge = state;
                const auto needed = int(std::ceil(readout.width(badge, 13))) + 10;
                const auto reserved = needed + (state.isEmpty() ? 32 : 22) <= space ? needed : 0;
                nameKey.showChannel(badge, reserved, muted, solo);
                space -= reserved;
            }
            const auto caption = readout.fit(label, 13, space) + suffix + hint;
            nameKey.showState(juce::String::fromUTF8("调节 ") + detail + off + context, caption, bypass);
            setEnabled(!comparing);
            setToggleState(!bypass, juce::dontSendNotification);
            setButtonText(getWidth() == iconWidth ? detail : juce::String::fromUTF8(getWidth() == fullWidth
                ? (bypass ? "开启此效果" : "关闭此效果") : (bypass ? "开启" : "关闭")));
            const auto action = juce::String::fromUTF8(bypass ? "开启 " : "关闭 ") + detail + context;
            setTitle(action);
            setTooltip(comparing ? juce::String::fromUTF8("切回处理声后可单独开关效果。")
                : matched ? action + juce::String::fromUTF8("。切换会解除整链响度匹配。") : action);
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const bool lit = getToggleState();
            // Like the rack and editor, show current state on the switch.
            // The accessible title and tooltip describe the action.
            if (getWidth() != iconWidth)
            {
                const auto alpha = isEnabled() ? 1.f : .53f;
                auto box = getLocalBounds().translated(0, down ? 1 : 0);
                if (getWidth() == fullWidth)
                    hifi::screenText(g, juce::String::fromUTF8("此效果"), box.removeFromLeft(40), 12.f,
                        hifi::ink.withMultipliedAlpha(alpha), juce::Justification::centred);
                const auto contact = hifi::controlPose(*this, false, false, lit ? 1.f : 0.f);
                hifi::effectSwitchFace(g, box, lit, false, alpha, contact.position);
                if (hasKeyboardFocus(false) || (over && isEnabled()))
                {
                    g.setColour(hifi::copper.withAlpha(hasKeyboardFocus(false) ? 1.f : .72f));
                    g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1), 3.f, 1.25f);
                }
                return;
            }
            const auto contact = hifi::controlPose(*this, over, down, lit ? 1.f : 0.f);
            const auto face = getLocalBounds().toFloat();
            const auto bounds = face.reduced(2.f).withTrimmedBottom(2.f).translated(0.f, 1.5f * contact.press);
            const auto centre = bounds.getCentre();
            const auto ink = (lit ? juce::Colour(0xff93dfb2) : hifi::muted).withMultipliedAlpha(isEnabled() ? 1.f : .53f);
            const bool focus = hasKeyboardFocus(false);
            hifi::lacquerGlass(g, face, 4.f);
            g.setColour(ink.withMultipliedAlpha(.055f + .04f * contact.position + .09f * contact.light + .08f * contact.press));
            g.fillRoundedRectangle(bounds, 3.f);
            g.setColour(focus ? hifi::copper : ink.withMultipliedAlpha(.40f + .42f * contact.light));
            g.drawRoundedRectangle(bounds, 3.f, focus ? 1.5f : 1.f);
            juce::Path icon;
            icon.addCentredArc(centre.x, centre.y + 1.f, 6.f, 6.f, 0.f, .66f,
                juce::MathConstants<float>::twoPi - .66f, true);
            icon.startNewSubPath(centre.x, centre.y - 7.f);
            icon.lineTo(centre.x, centre.y);
            if (lit)
            {
                g.setColour(ink.withMultipliedAlpha(.15f));
                g.strokePath(icon, juce::PathStrokeType(4.f));
            }
            g.setColour(ink);
            g.strokePath(icon, juce::PathStrokeType(1.7f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        const Target target;
    private:
        ProgrammeReadout& readout;
        EffectKey& nameKey;
        const juce::String detail, label, channel, abbreviation;
    };
    // A switch refers to its neighbouring name. Keep the two controls together
    // when a recent effect moves between the first row and the overflow.
    struct LivePair
    {
        std::unique_ptr<EffectKey> name;
        std::unique_ptr<PowerKey> power;
    };
    void refreshPowerKeys()
    {
        for (auto& pair : liveKeys)
        {
            if (!pair.power) break;
            for (const auto& row : observed.rows)
                for (const auto& machine : row.machines)
                    if (machine.target == pair.power->target)
                        pair.power->showState(machine.bypassed, comparison || observed.reference, levelMatched, row);
        }
    }
    template <class Keys>
    void trimSavedKeys(Keys& keys, int shown)
    {
        while (int(keys.size()) > shown)
        {
            if (keys.back()->hasKeyboardFocus(false) && searchKey->isShowing() && searchKey->isEnabled())
                searchKey->grabKeyboardFocus();
            keys.pop_back();
        }
    }
    void rememberShelf()
    {
        if (!savedShelf || !observed.savedChain()) return;
        const auto& chain = observed.rows.front().machines;
        if (chain.size() != effectKeys.size()) return;
        const auto start = size_t(savedShelf->firstSlot());
        if (start < chain.size()) savedAnchor = chain[start].savedInstance;
        for (size_t i = 0; i < chain.size(); ++i)
            if (chain[i].savedInstance == savedSelection && savedShelf->includes(*effectKeys[i])) return;
        savedSelection.clear();
    }
    void layoutSavedChain(juce::Rectangle<int> room)
    {
        // A direct edit for every visible effect is enough on the listening
        // face. Keep the finder for hidden slots and individual voicing faders.
        const auto& machines = observed.rows.front().machines;
        const int count = int(machines.size());
        const bool direct = simpleStart && appendKey && onSavedEffect
            && std::all_of(machines.begin(), machines.end(), [](const auto& m) { return m.savedInstance.isNotEmpty(); });
        const bool allExposed = direct && room.getWidth() + 8 >= 114 * count
            && std::none_of(machines.begin(), machines.end(), [](const auto& m) {
                return m.savedBuiltin == "intuitive-voicing";
            });
        if (allExposed && searchKey->hasKeyboardFocus(false) && isShowing() && isEnabled())
            grabKeyboardFocus();
        searchKey->setVisible(!allExposed);
        if (allExposed) searchKey->setBounds({});
        else
        {
            // The full legend must still leave two key widths and both
            // arrows. Growing the window must never cost a visible slot.
            const int findWidth = direct ? EffectShelf::lookupWidth(room.getWidth()) : (room.getWidth() >= 326 ? 110 : 36);
            searchKey->setBounds(room.removeFromRight(findWidth));
            room.removeFromRight(8);
        }
        const int slots = (room.getWidth() + 8) / 114;
        const bool slide = direct && slots < count;
        const int shown = !onSavedEffect ? 0 : direct ? count : juce::jmin(count, 4, slots);
        // Keep a magnifier, not a misleading "+N" counter, when the
        // user can already move to either end without opening the list.
        searchKey->showCount(count, slide && searchKey->getWidth() >= 94 ? slots : shown);
        const bool returning = slide && !savedShelf;
        if (!slide) rememberShelf();
        trimSavedKeys(effectKeys, shown);
        if (shown <= 0) { savedShelf.reset(); return; }
        if (slide)
        {
            if (!savedShelf)
            {
                savedShelf = std::make_unique<EffectShelf>();
                addAndMakeVisible(*savedShelf);
            }
            savedShelf->arrange(room, count);
        }
        const int pitch = slide ? savedShelf->keyWidth() + 8 : (room.getWidth() + 8) / shown;
        juce::Component::SafePointer<juce::Component> focused;
        for (auto& key : effectKeys)
            if (key->hasKeyboardFocus(false)) focused = key.get();
        for (int i = 0; i < shown; ++i)
        {
            const auto& m = machines[size_t(i)];
            const auto number = juce::String(i + 1).paddedLeft('0', 2) + "  ";
            const auto status = m.bypassed ? juce::String::fromUTF8(" · 已关闭") : juce::String();
            const auto title = number + m.name + status;
            const auto caption = fit(m.name, 13, pitch - (m.bypassed ? 69 : 51));
            if (i == int(effectKeys.size()))
            {
                auto& key = *effectKeys.emplace_back(std::make_unique<EffectKey>(title, caption, m.bypassed, false));
                key.setSavedPosition(i + 1);
                key.setComponentID("programme-saved-" + juce::String(i));
                key.onClick = [this, id = m.savedInstance]
                {
                    if (isShowing() && isEnabled() && observed.savedChain() && observed.draftSearch && onSavedEffect)
                    {
                        savedSelection = id;
                        onSavedEffect(id);
                    }
                };
            }
            auto& key = *effectKeys[size_t(i)];
            key.showState(title, caption, m.bypassed);
            if (slide) savedShelf->place(key, i);
            else
            {
                if (key.getParentComponent() != this) addAndMakeVisible(key);
                key.setBounds(room.removeFromLeft(pitch - 8));
                room.removeFromLeft(8);
            }
        }
        if (!slide) savedShelf.reset();
        else if (returning && !focused)
        {
            for (size_t i = 0; i < machines.size(); ++i)
                if (machines[i].savedInstance == savedAnchor) savedShelf->startAt(*effectKeys[i]);
            for (size_t i = 0; i < machines.size(); ++i)
                if (machines[i].savedInstance == savedSelection) savedShelf->reveal(*effectKeys[i]);
        }
        if (focused && focused->isShowing() && !focused->hasKeyboardFocus(false)) focused->grabKeyboardFocus();
    }
    class SavedStripKey final : public ProgrammeButton
    {
    public:
        SavedStripKey(ProgrammeReadout& display, const Row& row)
            : ProgrammeButton(row.name), readout(display), heading(row.stripLabel()), subdued(row.muted)
        {
            const auto& first = row.machines.front();
            multiple = row.machines.size() > 1;
            const auto what = multiple ? juce::String(int(row.machines.size())) + juce::String::fromUTF8(" 台效果器") : first.name;
            const auto state = row.muted ? juce::String::fromUTF8("静音  ") : row.solo ? juce::String::fromUTF8("独听  ")
                : !multiple && first.bypassed ? juce::String::fromUTF8("旁通  ") : juce::String();
            description = state + what;
            const auto title = heading + "  /  " + description;
            setTitle(title);
            setTooltip(title + (multiple ? juce::String::fromUTF8(" · 查看效果") : juce::String::fromUTF8(" · 打开面板")));
            setWantsKeyboardFocus(true);
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
        }
        void resized() override
        {
            const int room = getWidth() - (multiple ? 31 : 18);
            name = readout.fit(heading, 13, room);
            detail = readout.fit(description, 13, room);
        }

        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            drawKey(g, *this, getLocalBounds(), {}, false, over, down);
            auto body = getLocalBounds().reduced(9, 3).translated(0, down ? 1 : 0);
            const auto colour = isEnabled() && !subdued ? hifi::copper : hifi::muted;
            if (multiple)
            {
                const auto tip = body.removeFromRight(13).toFloat().getCentre();
                g.setColour(colour);
                g.drawLine(tip.x - 2.f, tip.y - 4.f, tip.x + 2.f, tip.y, 1.5f);
                g.drawLine(tip.x + 2.f, tip.y, tip.x - 2.f, tip.y + 4.f, 1.5f);
            }
            hifi::screenText(g, name, body.removeFromTop(body.getHeight() / 2), 13.f, colour);
            hifi::screenText(g, detail, body, 13.f, isEnabled() && !subdued ? hifi::ink : hifi::muted);
        }
    private:
        ProgrammeReadout& readout;
        juce::String heading, description, name, detail;
        bool subdued, multiple;
    };
    void layoutSavedStrips(juce::Rectangle<int> room)
    {
        // These are physical strips, not a numbered series of processors.
        // Even at minimum width the finder can reach every omitted strip.
        searchKey->setBounds(room.removeFromRight(room.getWidth() >= 256 ? 110 : 36));
        const int shown = onSavedStrip ? juce::jmin(3, int(observed.rows.size()), room.getWidth() / 132) : 0;
        trimSavedKeys(stripKeys, shown);
        if (shown < int(observed.rows.size()))
        {
            int count = 0, visible = 0;
            for (size_t i = 0; i < observed.rows.size(); ++i)
            {
                count += int(observed.rows[i].machines.size());
                if (i < size_t(shown)) visible = count;
            }
            searchKey->showCount(count, visible);
        }
        else searchKey->showSavedGroups();
        if (shown <= 0) return;
        const int pitch = room.getWidth() / shown;
        for (int i = 0; i < shown; ++i)
        {
            const auto& row = observed.rows[size_t(i)];
            if (row.machines.empty() || row.machines.front().savedInstance.isEmpty()) break;
            if (i == int(stripKeys.size()))
            {
                auto& key = *stripKeys.emplace_back(std::make_unique<SavedStripKey>(*this, row));
                key.setComponentID("programme-strip-" + juce::String(i));
                key.onClick = [this, id = row.machines.front().savedInstance, anchor = juce::Component::SafePointer<SavedStripKey>(&key)]
                {
                    if (anchor && anchor->isShowing() && anchor->isEnabled() && observed.source == Source::saved
                        && observed.savedGroups && observed.draftSearch && onSavedStrip)
                        onSavedStrip(id, *anchor);
                };
                addAndMakeVisible(key);
            }
            stripKeys[size_t(i)]->setBounds(room.removeFromLeft(pitch - 8));
            room.removeFromLeft(8);
        }
    }
    void layoutSavedAppend()
    {
        if (!observed.savedSeries() || !observed.appendAtOutput || !onSavedAppend
            || getWidth() < 330 || getHeight() < 80) return;
        if (!appendKey)
        {
            appendKey = std::make_unique<EffectKey>(juce::String::fromUTF8("添加效果"), juce::String{}, false, false);
            appendKey->setComponentID("programme-append-saved");
            appendKey->setEnabled(appendEnabled);
            appendKey->onClick = [this]
            {
                if (appendKey && appendKey->isShowing() && appendKey->isEnabled()
                    && observed.savedSeries() && observed.appendAtOutput && onSavedAppend)
                {
                    beforeAppend.clear();
                    for (const auto& m : observed.rows.front().machines) beforeAppend.push_back(m.savedInstance);
                    onSavedAppend();
                }
            };
            appendKey->showAdd(true, 130);
            appendKey->setTooltip(juce::String::fromUTF8("在最后一台效果之后添加。保存前保留原机架。"));
            addAndMakeVisible(*appendKey);
        }
        appendKey->setBounds(actionBounds());
    }
    void layoutEffects(bool resizing = false)
    {
        // Keep focus and a pending press on the same saved machine while
        // resizing. Inventory changes still take the full rebuild below.
        if (resizing && getWidth() >= 330 && getHeight() >= 80
            && (observed.savedSeries() || observed.hasSavedFinder())
            && (!observed.draftSearch || (onDraftSearch && searchKey)))
        {
            layoutSavedAppend();
            if (!searchKey) return;
            const auto add = actionBounds();
            const auto room = add.withLeft(0).withRight(add.getX() - 12);
            if (observed.savedChain()) layoutSavedChain(room);
            else if (observed.savedGroups) layoutSavedStrips(room);
            else layoutSavedVoicingSearch(room);
            return;
        }
        if (resizing && observed.source == Source::live && getWidth() >= 220 && getHeight() >= 80)
        {
            layoutLiveEffects();
            return;
        }
        if (resizing) rememberShelf();
        liveKeys.clear();
        liveShelf.reset();
        moreKey.reset();
        effectKeys.clear();
        savedShelf.reset();
        stripKeys.clear();
        appendKey.reset();
        searchKey.reset();
        if (simpleStart && observed.source == Source::none) return;
        layoutSavedAppend();
        if (observed.draftSearch && onDraftSearch && getWidth() >= 330 && getHeight() >= 80)
        {
            searchKey = std::make_unique<SearchKey>(!observed.hasSavedFinder());
            addAndMakeVisible(*searchKey);
            const auto add = actionBounds();
            auto room = add.withLeft(0).withRight(add.getX() - 12);
            if (observed.savedChain()) layoutSavedChain(room);
            else if (observed.savedGroups) layoutSavedStrips(room);
            else
            {
                searchKey->setBounds(room);
                if (observed.savedVoicing()) layoutSavedVoicingSearch(room);
                searchKey->setTitle(juce::String::fromUTF8(observed.savedVoicing()
                    ? "在直觉调音中查找推子" : "查找听感并添加到草稿"));
                searchKey->setTooltip(juce::String::fromUTF8("按听感找推子，不启动播放或切换设备。  Ctrl+F"));
            }
            searchKey->onClick = [this]
            {
                if (searchKey && searchKey->isShowing() && searchKey->isEnabled() && observed.draftSearch && onDraftSearch)
                    onDraftSearch();
            };
            return;
        }
        if (observed.source != Source::live || getWidth() < 220 || getHeight() < 80) return;
        layoutLiveEffects();
    }
    void layoutSavedVoicingSearch(juce::Rectangle<int> room)
    {
        const int spare = room.getWidth() - 148;
        room.setLeft(room.getRight() - (spare >= 94 ? juce::jmin(128, spare) : 36));
        searchKey->setBounds(room);
    }
    void removeSearchKey()
    {
        if (searchKey && searchKey->hasKeyboardFocus(false) && isShowing() && isEnabled()) grabKeyboardFocus();
        searchKey.reset();
    }
    void layoutLiveEffects()
    {
        if (observed.starterEpoch)
        {
            // Keep the search contact in the same place as on a populated
            // rack. The main Add key still opens every starter and the library.
            if (simpleDirect() || !onSearch || getWidth() < 410) { removeSearchKey(); return; }
            if (!searchKey)
            {
                searchKey = std::make_unique<SearchKey>();
                searchKey->setTitle(juce::String::fromUTF8("按听感找推子"));
                searchKey->setTooltip(juce::String::fromUTF8("从人声、低音或声场开始。确认添加前保持直通。  Ctrl+F"));
                searchKey->onClick = [this, epoch = observed.starterEpoch]
                {
                    if (searchKey && searchKey->isShowing() && searchKey->isEnabled() && epoch == observed.starterEpoch && onSearch)
                        onSearch(epoch);
                };
                addAndMakeVisible(*searchKey);
            }
            searchKey->setBounds(actionBounds().getX() - 118, 35, 110, 26);
            return;
        }
        if (!observed.effectEpoch) return;
        int space = getWidth() < 330 ? getWidth() : getWidth() - 142;
        constexpr int gap = 6, keyWidth = 104, maxKeyWidth = 206;
        int count = 0;
        for (const auto& row : observed.rows)
            for (const auto& machine : row.machines)
                if (machine.target.lane >= 0) ++count;
        const bool serial = observed.rows.size() == 1 && observed.rows.front().orderedOutput && count >= 2;
        const bool primaryAdd = observed.appendAtOutput && getWidth() >= 330 && (serial
            || (observed.singleStereoInsert && observed.editSingleLiveEffect && count == 1));
        if (observed.appendAtOutput && !observed.rows.empty())
        {
            // Shorten the add caption before relegating an existing effect
            // to the menu. Keep the same hit area per effect and power key.
            const int spare = space - count * (keyWidth + gap);
            const int w = count >= 2 && count <= 4 && spare >= 36 && spare < 100
                ? (spare >= 66 ? 66 : 36) : space >= 300 ? 100 : space >= 240 ? 66 : 36;
            if (!appendKey)
            {
                appendKey = std::make_unique<EffectKey>(juce::String::fromUTF8("添加效果"), juce::String{}, false, false);
                appendKey->setComponentID("programme-append-output");
                appendKey->setEnabled(appendEnabled);
                appendKey->onClick = [this, epoch = observed.effectEpoch]
                {
                    if (isShowing() && appendKey && appendKey->isEnabled() && epoch == observed.effectEpoch && onAppend)
                        onAppend(epoch);
                };
                addAndMakeVisible(*appendKey);
            }
            appendKey->showAdd(primaryAdd, w);
            appendKey->setBounds(primaryAdd ? actionBounds() : juce::Rectangle<int>{space - w, 35, w, 26});
            if (!primaryAdd) space -= w + gap;
        }
        if (!observed.chooseLiveEffect && !observed.editSingleLiveEffect) return;
        if (!count) return;
        const bool singleRow = primaryAdd && timingByTitle();
        const int keyY = singleRow ? actionBounds().getY() : 35;
        const int keyHeight = singleRow ? actionBounds().getHeight() : 26;
        juce::Rectangle<int> findBounds;
        if (onSearch && !primaryAdd && actionBounds().getHeight() >= 24)
            findBounds = actionBounds().removeFromRight(getWidth() < 330 ? 28 : 36);
        const int moreWidth = space < 190 ? 44 : 60;
        const bool complete = simpleStart && primaryAdd && serial && onSearch
            && size_t(count) == observed.rows.front().machines.size();
        const bool crowded = space + gap < count * (keyWidth + gap);
        const bool slide = complete && crowded;
        const bool overflow = !complete && (count > 4 || crowded);
        const bool arriving = slide && !liveShelf;
        if (slide)
        {
            const int findWidth = EffectShelf::lookupWidth(space);
            findBounds = {space - findWidth, keyY, findWidth, keyHeight};
            if (!liveShelf)
            {
                liveShelf = std::make_unique<EffectShelf>();
                addAndMakeVisible(*liveShelf);
            }
            liveShelf->arrange({0, keyY, findBounds.getX() - 8, keyHeight}, count);
        }
        const int available = space - (overflow ? moreWidth + gap : 0);
        const int shown = overflow ? juce::jlimit(1, 3, (available + gap) / (keyWidth + gap)) : count;
        const int widthPerKey = slide ? liveShelf->keyWidth()
                                     : juce::jmin(maxKeyWidth, (available + gap) / shown - gap);
        // Only spend space beyond the original full-size name keys. The pair
        // shares one caption size and a wider gap, independent of lamp state.
        constexpr int pairGap = 10;
        const int room = primaryAdd && count <= 2 && !overflow
            ? (available - (count - 1) * pairGap) / count - maxKeyWidth + PowerKey::iconWidth : 0;
        const int powerWidth = room >= PowerKey::fullWidth ? PowerKey::fullWidth
            : room >= PowerKey::shortWidth ? PowerKey::shortWidth : PowerKey::iconWidth;
        int x = 0;
        const auto makeName = [&](Target position, const juce::String& title)
        {
            auto key = std::make_unique<EffectKey>(title, juce::String{}, false,
                position.lane >= 0 && position == observed.lastEffect);
            key->setComponentID(position.lane < 0 ? "programme-effects-more"
                : "programme-effect-" + juce::String(position.lane) + "-" + juce::String(position.slot));
            key->onClick = [this, position, epoch = observed.effectEpoch]
            {
                if (isEnabled() && isShowing() && onEffect && epoch == observed.effectEpoch)
                    onEffect(epoch, position);
            };
            if (!slide) addAndMakeVisible(*key);
            return key;
        };
        struct Entry { const Row* row; const Machine* machine; int number; };
        std::vector<Entry> choices;
        choices.reserve(size_t(count));
        for (const auto& row : observed.rows)
        {
            int position = 0;
            for (const auto& machine : row.machines)
            {
                ++position;
                if (machine.target.lane >= 0)
                    choices.push_back({&row, &machine, row.routed || row.orderedOutput ? position : machine.target.slot + 1});
            }
        }
        const auto recent = std::find_if(choices.begin(), choices.end(), [&](const auto& e)
            { return e.machine->target == observed.lastEffect; });
        // Use leftover pixels for longer names first. Keep the slot geometry
        // independent of bypass, meters and keyboard focus.
        std::vector<int> widths(size_t(shown), widthPerKey);
        if (!slide && !overflow && shown > 1 && widthPerKey < maxKeyWidth)
        {
            std::vector<int> preferred(size_t(shown), 0);
            int spare = available + gap;
            for (int i = 0; i < shown; ++i)
            {
                const auto& label = choices[size_t(i)].machine->name;
                const int need = PowerKey::iconWidth + 12 + int(std::ceil(width(label, 13))) + (serial ? 22 : 0);
                preferred[size_t(i)] = juce::jmax(keyWidth, need);
                spare -= preferred[size_t(i)] + gap;
            }
            if (spare >= 0)
                for (int i = 0; i < shown; ++i)
                    widths[size_t(i)] = juce::jmin(maxKeyWidth, preferred[size_t(i)] + spare / shown);
        }
        juce::Component::SafePointer<juce::Component> focused;
        for (auto& pair : liveKeys)
        {
            if (pair.name->hasKeyboardFocus(false)) focused = pair.name.get();
            if (pair.power->hasKeyboardFocus(false)) focused = pair.power.get();
        }
        auto previous = std::move(liveKeys);
        liveKeys.resize(size_t(shown));
        for (int i = 0; i < shown; ++i)
        {
            // Keep the resumed plugin visible when it would fall behind More.
            const auto& entry = i + 1 == shown && recent != choices.end() && recent >= choices.begin() + shown
                ? *recent : choices[size_t(i)];
            const auto& m = *entry.machine;
            auto& pair = liveKeys[size_t(i)];
            // Match the processor, never its current position on screen. A
            // queued click must not be redirected when the last key moves.
            const auto found = std::find_if(previous.begin(), previous.end(), [&](const auto& item)
                { return item.power && item.power->target == m.target; });
            if (found != previous.end()) pair = std::move(*found);
            else
            {
                const auto clean = m.name.replaceCharacters("\r\n\t", "   ").trim();
                const auto name = clean.isEmpty() ? juce::String::fromUTF8("效果") : clean;
                const auto& row = *entry.row;
                const auto channel = row.stripLabel();
                const auto number = juce::String(entry.number).paddedLeft('0', 2);
                const bool repeated = std::any_of(choices.begin(), choices.end(), [&](const auto& other)
                    { return other.machine != &m && other.machine->name == m.name && (!row.routed || other.row == &row); });
                const auto prefix = row.orderedOutput || (row.routed && repeated) ? number + " "
                    : repeated ? (row.master ? juce::String("M") : juce::String(m.target.lane + 1)) + "." + number + " " : juce::String();
                juce::String badge, compact;
                if (row.routed && !row.orderedOutput && (observed.rows.size() > 1 || !row.master))
                {
                    compact = row.master ? juce::String::fromUTF8("主") : row.channelNumber > 0
                        ? juce::String(row.channelNumber).paddedLeft('0', 2) : channel;
                    const bool duplicate = std::any_of(observed.rows.begin(), observed.rows.end(), [&](const auto& other)
                        { return &other != &row && other.name.equalsIgnoreCase(row.name); });
                    if (row.master) badge = channel;
                    else if (!duplicate && row.channelNumber > 0 && channel.endsWith("  " + row.name)) badge = row.name;
                }
                const auto detail = name + "  ·  " + channel + " / " + number;
                pair.name = makeName(m.target, detail);
                pair.power = std::make_unique<PowerKey>(*this, m.target, *pair.name, detail, prefix + name, badge, compact);
                auto& power = *pair.power;
                power.onClick = [this, &power, epoch = observed.effectEpoch]
                {
                    if (isShowing() && power.isEnabled() && epoch == observed.effectEpoch && onBypass)
                        onBypass(epoch, power.target, power.getToggleState());
                };
            }
            if (slide)
                liveShelf->place(*pair.name, i, pair.power.get(), PowerKey::iconWidth);
            else
            {
                if (pair.name->getParentComponent() != this) addAndMakeVisible(*pair.name);
                if (pair.power->getParentComponent() != this) addAndMakeVisible(*pair.power);
                pair.name->setBounds(x, keyY, widths[size_t(i)] - PowerKey::iconWidth, keyHeight);
                pair.power->setBounds(pair.name->getRight(), keyY, powerWidth, keyHeight);
                x = pair.power->getRight() + (powerWidth > PowerKey::iconWidth ? pairGap : gap);
            }
            pair.power->showState(m.bypassed, comparison || observed.reference, levelMatched, *entry.row);
        }
        if (!slide) liveShelf.reset();
        else if (arriving && !focused && recent != choices.end())
            liveShelf->reveal(*liveKeys[size_t(recent - choices.begin())].name);
        if (focused && focused->isShowing() && focused->isEnabled() && !focused->hasKeyboardFocus(false))
            focused->grabKeyboardFocus();
        if (overflow)
        {
            const auto title = juce::String::fromUTF8("全部效果");
            if (!moreKey) moreKey = makeName({}, title);
            moreKey->showState(title, "+" + juce::String(count - shown) + juce::String::fromUTF8(" ▾"), false);
            moreKey->setBounds(x, keyY, moreWidth, keyHeight);
            x += moreWidth + gap;
        }
        else if (moreKey)
        {
            if (moreKey->hasKeyboardFocus(false) && isShowing() && isEnabled())
                liveKeys[size_t(shown - 1)].name->grabKeyboardFocus();
            moreKey.reset();
        }
        if (moreKey && isShowing() && isEnabled())
            for (const auto& old : previous)
                if (old.name && (old.name->hasKeyboardFocus(false) || old.power->hasKeyboardFocus(false)))
                    moreKey->grabKeyboardFocus();
        // A direct Add key occupies the usual search position. Use only
        // genuinely spare width after laying out the effects and power keys.
        // Ctrl+F remains available when the display has no room for a label.
        if (!slide && primaryAdd && onSearch && observed.hasListeningControls && space - x >= 94)
        {
            const int w = juce::jmin(112, space - x);
            findBounds = {space - w, keyY, w, keyHeight};
        }
        if (findBounds.isEmpty()) { removeSearchKey(); return; }
        if (!searchKey)
        {
            searchKey = std::make_unique<SearchKey>();
            searchKey->onClick = [this, epoch = observed.effectEpoch]
            {
                if (searchKey && searchKey->isShowing() && searchKey->isEnabled() && epoch == observed.effectEpoch && onSearch)
                    onSearch(epoch);
            };
            addAndMakeVisible(*searchKey);
        }
        if (complete) searchKey->showCount(count, slide ? 0 : count, true);
        searchKey->setBounds(findBounds);
    }
    juce::String savedAnchor, savedSelection;
    std::vector<juce::String> beforeAppend;
    std::unique_ptr<EffectShelf> savedShelf;
    std::vector<std::unique_ptr<EffectKey>> effectKeys;
    std::vector<std::unique_ptr<SavedStripKey>> stripKeys;
    std::unique_ptr<EffectShelf> liveShelf;
    std::vector<LivePair> liveKeys;
    std::unique_ptr<EffectKey> moreKey;
    bool comparison = false, levelMatched = false;
    std::unique_ptr<EffectKey> appendKey;
    bool appendEnabled = false;
    static void paintDirectPair(juce::Graphics& g, juce::Rectangle<int> area)
    {
        // A wiring diagram, not a live level indicator. Keep it independent
        // from the action to add a machine and the timing key underneath.
        constexpr int labelWidth = 34;
        const auto ink = hifi::ink;
        if (area.getWidth() < 146)
        {
            hifi::screenText(g, juce::String::fromUTF8("立体声直通"), area, 14, ink);
            return;
        }
        area.setWidth(std::min(218, area.getWidth()));
        const auto input = area.removeFromLeft(labelWidth);
        const auto output = area.removeFromRight(labelWidth);
        const auto through = area.withSizeKeepingCentre(labelWidth, area.getHeight());
        for (const auto& [box, text] : {std::pair{input, "输入"}, std::pair{through, "直通"}, std::pair{output, "输出"}})
            hifi::screenText(g, juce::String::fromUTF8(text), box, 14, ink, juce::Justification::centred);
        const auto link = [&](int left, int right)
        {
            const auto y = float(area.getCentreY()) + .5f;
            const auto x = float(right) - 4.f;
            juce::Path p;
            p.startNewSubPath(float(left) + 4.f, y); p.lineTo(x, y);
            p.startNewSubPath(x - 3.f, y - 3.f); p.lineTo(x, y); p.lineTo(x - 3.f, y + 3.f);
            g.setColour(hifi::copper.withAlpha(.12f)); g.strokePath(p, juce::PathStrokeType(3.f));
            g.setColour(hifi::copper.withAlpha(.9f)); g.strokePath(p, juce::PathStrokeType(1.25f));
        };
        link(input.getRight(), through.getX());
        link(through.getRight(), output.getX());
    }
    void paintActionKey(juce::Graphics& g, juce::Rectangle<int> area, bool highlight, bool down)
    {
        const bool first = offersFirstEffect();
        const bool opensChooser = observed.chooseLiveEffect && observed.resumeLiveEffect.isEmpty();
        const auto label = first ? juce::String::fromUTF8("+ ") + actionCaption()
            : actionCaption() + juce::String::fromUTF8(opensChooser ? " ▾" : area.getWidth() < 100 ? "" : " ›");
        const bool secondary = observed.source == Source::none && observed.status.isNotEmpty();
        drawKey(g, *this, area, label, first && !secondary, highlight, down);
    }
    static int drawKey(juce::Graphics& g, juce::Button& button, juce::Rectangle<int> area,
                        const juce::String& label, bool first, bool highlight, bool down)
    {
        const bool active = button.isEnabled();
        const bool focus = active && button.hasKeyboardFocus(false);
        const auto touch = hifi::controlPose(button, highlight, down, -1.f, area);
        const auto surround = area.toFloat();
        const auto cap = surround.reduced(2.f).withTrimmedBottom(2.f).translated(0, 1.5f * touch.press);
        const auto rim = hifi::muted.interpolatedWith(hifi::copper, active && (first || focus) ? 1.f : touch.light);
        hifi::lacquerGlass(g, surround, 4.f);
        const float glow = (first ? .14f : .09f) + .10f * touch.light + .065f * touch.press;
        g.setColour(rim.withAlpha(active ? glow : .03f));
        g.fillRoundedRectangle(cap, 3.f);
        g.setColour(rim.withAlpha(focus ? 1.f : active ? .50f + .35f * touch.light : .28f));
        g.drawRoundedRectangle(cap, 3.f, focus ? 1.5f : 1.f);
        const int drop = juce::roundToInt(touch.press);
        if (label.isNotEmpty())
            hifi::screenText(g, label, area.reduced(area.getWidth() < 100 ? 4 : 8, 2).translated(0, drop),
                area.getHeight() >= 46 ? 18.f : 14.f, active ? hifi::ink : hifi::muted, juce::Justification::centred);
        return drop;
    }
    // Raw widths used by the lamp, timing and column layout repeat on
    // every resize. Keep them separate from the changing ellipsis cuts.
    struct Measurement { juce::String text; float size = 0, pixels = 0; };
    std::array<Measurement, 16> measurements{};
    size_t nextMeasurement = 0;
    float width(const juce::String& line, float size)
    {
        if (line.isEmpty()) return 0;
        for (const auto& entry : measurements)
            if (entry.size == size && entry.text == line) return entry.pixels;
        auto& slot = measurements[nextMeasurement++ % measurements.size()];
        slot = {line, size, measure(line, size)};
        return slot.pixels;
    }
    static float measure(const juce::String& text, float size)
    {
        const bool cjk = std::any_of(text.begin(), text.end(), [](juce::juce_wchar c) { return c >= 0x2e80; });
        const auto font = juce::Font(juce::FontOptions(cjk ? juce::Font::getDefaultSansSerifFontName()
            : juce::Font::getDefaultMonospacedFontName(), juce::jmax(cjk ? 13.f : 8.f, size), juce::Font::bold));
        return juce::GlyphArrangement::getStringWidth(font, text);
    }
    // Keep measurements on this display. A saved preset can contain a long
    // mixture of Latin and CJK glyphs, and on resize the key components are
    // transient. Only measure new cuts, never scan back from the full name
    // on each pixel of a drag or on every repaint of an unchanged label.
    struct Caption
    {
        juce::String source, full, visible;
        float size = 0, fullWidth = 0;
        int lastWidth = 0;
        std::vector<float> cuts;
    };
    std::array<Caption, 16> captions;
    size_t nextCaption = 0;

    void lookAndFeelChanged() override
    {
        ProgrammeButton::lookAndFeelChanged();
        for (auto& caption : captions) caption = {};
        for (auto& entry : measurements) entry = {};
    }

    juce::String fit(const juce::String& sourceText, float size, int available)
    {
        if (available <= 0 || sourceText.isEmpty()) return {};
        const auto slot = std::find_if(captions.begin(), captions.end(), [&](const auto& caption)
        { return caption.size == size && caption.source == sourceText; });
        auto& caption = slot == captions.end() ? captions[nextCaption++ % captions.size()] : *slot;
        if (slot == captions.end())
        {
            caption.source = sourceText;
            caption.full = sourceText.replaceCharacters("\r\n\t", "   ").trim().substring(0, 256);
            caption.size = size;
            caption.fullWidth = measure(caption.full, size);
            caption.lastWidth = 0;
            caption.cuts.clear();
        }
        if (caption.fullWidth <= available) return caption.full;
        if (caption.lastWidth == available) return caption.visible;
        const auto dots = juce::String::fromUTF8("…");
        const auto length = caption.full.length();
        if (caption.cuts.empty()) caption.cuts.resize(size_t(length), -1.f);
        int lo = 0, hi = length;
        while (lo < hi)
        {
            const int mid = lo + (hi - lo) / 2;
            auto& measured = caption.cuts[size_t(mid)];
            if (measured < 0) measured = measure(caption.full.substring(0, mid) + dots, size);
            if (measured <= available) lo = mid + 1;
            else hi = mid;
        }
        caption.lastWidth = available;
        caption.visible = lo > 0 ? caption.full.substring(0, lo - 1) + dots : juce::String();
        return caption.visible;
    }
    Data observed;
    juce::String statusCaption;
    int statusWidth = 0;
    juce::String inventory, baseTooltip, summary, singleMachineName;
    bool singleMachineBypassed = false;
};
}
