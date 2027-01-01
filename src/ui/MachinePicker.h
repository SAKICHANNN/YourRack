#pragma once
#include "BrowseList.h"
#include "LibraryKey.h"
#include "ChassisGlass.h"
#include "audio/GraphicEqText.h"
#include "audio/HeadphoneProfiles.h"
#include "audio/PluginLibrary.h"
#include "audio/PluginDiscovery.h"
#include "ListeningControlSearch.h"
#include "HifiLookAndFeel.h"
#include "GraphicEqPhaseControl.h"
#include "audio/LinearParametricEq.h"
#include "MachineDrawer.h"
#include "StarterEffects.h"
#include "StarterEffectSymbol.h"
#include <algorithm>
#include <array>
#include <utility>

namespace aura
{
// An immutable choice snapshot, displayed inside the current cabinet. Filtering
// never loads a provider; the owner performs the existing guarded insertion.
class MachinePicker final : public juce::Component, private juce::ListBoxModel, private juce::KeyListener
{
public:
    enum class Group { none, all, equalizer, tone, space, dynamics, tools, plugins, starter };
    struct Choice
    {
        juce::String builtin, name; PluginRecord plugin; juce::String keywords, purpose, credit;
        Group group = Group::none;
        std::optional<MachineOpeningPointer> opening;
        bool applyAfterInsert = false, importedThisTime = false;
        juce::StringArray searchAliases;
        // One-shot editor navigation. Never stored in a session or the catalogue.
        juce::String listeningControl, listeningQuery;
    };
    static bool matchesSearchName(const juce::String& name, const juce::String& query)
    {
        const auto key = compactName(query);
        if (key.length() >= 3) return compactName(name).contains(key);
        return key.length() == 2 && name.upToFirstOccurrenceOf(" ", false, false).equalsIgnoreCase(key);
    }
    // Presentation metadata only. Unknown builtins remain discoverable as tools;
    // third-party category strings are searchable, never treated as authoritative.
    static Group groupForBuiltin(const juce::String& id)
    {
        if (id == "intuitive-voicing" || id == "intuitive-tone" || id == "Warmth" || id.startsWith("harmonic-color-")) return Group::tone;
        if (id == "crossfeed" || id == "stereo-field" || id == "matrix-ir") return Group::space;
        if (id == "stereo-compressor" || id == "peak-limiter" || id.startsWith("spectral-resonance")) return Group::dynamics;
        if (id.contains("eq") || id == "High-pass" || id == "band-limit" || id.startsWith("low-q-shelf") || id.startsWith("high-q-shelf")
            || id == "__headphone_profiles__" || id.startsWith("__curve_")) return Group::equalizer;
        return Group::tools;
    }
    MachinePicker(juce::String heading, juce::String context, std::vector<Choice> snapshot)
        : title(std::move(heading)), detail(std::move(context)), choices(ordered(std::move(snapshot)))
    {
        theme.setColour(juce::ScrollBar::thumbColourId, hifi::muted.withAlpha(.55f));
        theme.setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff0b0c0a));
        theme.setColour(juce::TextEditor::textColourId, hifi::ink);
        // The painted glass bezel is the field's seat; a grey outline would read as a form box.
        theme.setColour(juce::TextEditor::outlineColourId, juce::Colours::black.withAlpha(.5f));
        theme.setColour(juce::TextEditor::focusedOutlineColourId, hifi::copper.withAlpha(.6f));
        theme.setColour(juce::TextEditor::highlightColourId, hifi::copper.withAlpha(.28f));
        setLookAndFeel(&theme); setWantsKeyboardFocus(true);
        // The rack remains mounted under the library. Tab within this layer
        // rather than focusing a covered fader or toolbar button.
        setFocusContainerType(FocusContainerType::keyboardFocusContainer);
        addAndMakeVisible(plate);
        addAndMakeVisible(search); addAndMakeVisible(list); addAndMakeVisible(add);
        addAndMakeVisible(cancel); addAndMakeVisible(import); addAndMakeVisible(purpose);
        addAndMakeVisible(clearSearch);
        addChildComponent(browseAll);
        browseAll.setComponentID("machinePickerBrowseAll");
        browseAll.onClick = [this]
        {
            if (suggestedDestination.isEmpty()) return;
            setSuggestedFace(!firstEffects);
            if (isShowing() && !firstEffects) search.grabKeyboardFocus();
        };
        clearSearch.setComponentID("machinePickerClearSearch");
        clearSearch.setTitle(juce::String::fromUTF8("清空搜索"));
        clearSearch.setTooltip(juce::String::fromUTF8("清空搜索，返回刚才浏览的效果（Esc）"));
        // TextEditor::clear() does not send onTextChange. Clear both the field
        // and its active filter in the same action, including excluded selection.
        clearSearch.onClick = [this]
        {
            const auto back = search.getText() == refinedQuery ? broaderQuery : juce::String();
            search.setText(back, false);
            searchChanged();
            if (isShowing()) search.grabKeyboardFocus();
        };
        search.setBorder(juce::BorderSize<int>(0, 0, 0, 58));
        for (size_t i = 0; i < hearingKeys.size(); ++i)
        {
            auto& key = hearingKeys[i];
            key.setComponentID("machinePickerHearing" + juce::String(int(i)));
            key.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff373c3a));
            key.setColour(juce::TextButton::textColourOffId, hifi::ink);
            key.setWantsKeyboardFocus(true);
            key.onClick = [this, i] { refineListeningSearch(i); };
            addChildComponent(key);
        }
        addChildComponent(groupLamp);
        for (size_t i = 0; i < groups.size(); ++i)
        {
            auto& key = groups[i]; const auto group = Group(int(i) + int(Group::all));
            key.setButtonText(groupName(group)); key.setTitle(juce::String::fromUTF8("分类：") + groupName(group));
            key.setComponentID("machinePickerGroup" + juce::String(int(group)));
            key.setClickingTogglesState(true); key.setRadioGroupId(0x7150);
            key.onClick = [this, group] { setGroup(group); };
            key.navigate = [this, i](int code) { return navigateGroup(i, code); };
            addChildComponent(key);
        }
        purpose.setTitle(juce::String::fromUTF8("所选机器用途"));
        purpose.setFont(juce::Font(juce::FontOptions(13)));
        purpose.setColour(juce::Label::textColourId, hifi::ink);
        purpose.setColour(juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        purpose.setColour(juce::Label::outlineColourId, juce::Colours::transparentBlack);
        purpose.setBorderSize(juce::BorderSize<int>(4, 12, 4, 12));
        purpose.getProperties().set("auraPixelDisplay", true);
        purpose.setJustificationType(juce::Justification::centredLeft);
        search.setTitle(juce::String::fromUTF8("搜索效果名称或用途"));
        search.onTextChange = [this] { searchChanged(); };
        search.onReturnKey = [this] { if (!search.isComposing()) choose(); };
        search.onEscapeKey = [this] { if (!search.isComposing()) escapeSearchOrCancel(); };
        search.addKeyListener(this);
        // Transparent so the painted tray and the per-row glass slots show through.
        list.setModel(this); list.setRowHeight(rowHeight);
        list.setColour(juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
        list.setColour(juce::ListBox::outlineColourId, juce::Colours::transparentBlack);
        list.setTitle(juce::String::fromUTF8("效果列表"));
        add.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff815230));
        add.onClick = [this] { choose({}, true); };
        cancel.onClick = [this] { if (onCancel) onCancel(); };
        import.onClick = [this] { if (onImport) onImport(); };
        searchIndex.reserve(choices.size());
        for (const auto& choice : choices)
        {
            // The visible descriptions can mention limits and unsupported
            // features. Only names and affirmative catalog metadata are indexed.
            juce::String starterTerms;
            for (const auto& effect : starterEffects)
                if (choice.builtin == effect.id)
                {
                    starterTerms << " " << juce::String::fromUTF8(effect.title) << " " << juce::String::fromUTF8(effect.shortPurpose)
                        << " " << juce::String::fromUTF8(effect.purpose) << " " << juce::String::fromUTF8(effect.searchAlias);
                    break;
                }
            searchIndex.push_back({choice.name + " " + choice.builtin + " " + choice.keywords + starterTerms + " "
                + choice.plugin.category + " " + choice.plugin.pluginFormatName + " " + choice.plugin.manufacturerName
                + " " + groupName(choice.group)
                + (choice.builtin.isNotEmpty() ? juce::String::fromUTF8(" 内置 Internal") : juce::String()),
                compactName(choice.name), compactName(choice.builtin), listeningCaption(choice)});
        }
        filter();
    }
    ~MachinePicker() override
    {
        if (pluginLookup) pluginLookup->store(true, std::memory_order_relaxed);
        if (headphonePreview) headphonePreview->store(true, std::memory_order_relaxed);
        search.removeKeyListener(this); list.setModel(nullptr); setLookAndFeel(nullptr);
    }
    std::function<void(Choice)> onChoose;
    std::function<void()> onCancel, onImport;
    juce::Label purpose;
    struct SearchField final : juce::TextEditor
    {
        SearchField()
        {
            setJustification(juce::Justification::centredLeft);
            setHints({"效果名或听感，例如「低音轰头」「人声听不清」", "例如「人声听不清」", "如「低音轰头」", "搜听感"});
        }

        void setHints(std::initializer_list<const char*> options)
        {
            hints.clear();
            for (const auto* option : options) hints.add(juce::String::fromUTF8(option));
            fitHint();
        }
        void resized() override
        {
            juce::TextEditor::resized();
            fitHint();
        }

        bool isComposing() const noexcept { return composing; }
        juce::String focusedHint() const
        {
            if (!hasKeyboardFocus(false) || isReadOnly() || composing || getTotalNumChars() != 0) return {};
            return getTextToShowWhenEmpty();
        }

        void paint(juce::Graphics& g) override
        {
            // Draw behind the native text and caret. Never insert a hint into
            // the search value or intercept keyboard, selection or IME events.
            juce::TextEditor::paint(g);
            if (const auto hint = focusedHint(); hint.isNotEmpty())
            {
                g.setFont(getFont());
                g.setColour(hifi::muted);
                g.drawText(hint, hintBounds(), getJustificationType(), false);
            }
        }
        void setTemporaryUnderlining(const juce::Array<juce::Range<int>>& ranges) override
        {
            composing = !ranges.isEmpty();
            juce::TextEditor::setTemporaryUnderlining(ranges);
        }
        void focusLost(FocusChangeType cause) override
        {
            composing = false;
            juce::TextEditor::focusLost(cause);
        }
    private:
        juce::Rectangle<int> hintBounds() const
        {
            auto area = getBorder().subtractedFrom(getLocalBounds()).withTrimmedTop(getTopIndent());
            return area.withLeft(juce::jmax(area.getX() + getLeftIndent(), getCaretRectangleForCharIndex(0).getRight() + 4));
        }
        // JUCE paints the unfocused hint. Give it the same complete phrase
        // as the focused field, including the caret and clear-key insets.
        void fitHint()
        {
            const auto width = float(getWidth() - getBorder().getLeftAndRight() - getLeftIndent() - 8);
            juce::String result;
            for (const auto& hint : hints)
                if (juce::GlyphArrangement::getStringWidth(getFont(), hint) <= width) { result = hint; break; }
            setTextToShowWhenEmpty(result, hifi::muted);
        }
        juce::StringArray hints;
        bool composing = false;
    } search;
    BrowseList list;
    juce::TextButton add{juce::String::fromUTF8("装入机器")}, cancel{juce::String::fromUTF8("取消")},
        import{juce::String::fromUTF8("导入插件…")};
    void setActionCaption(juce::String caption)
    {
        defaultCaption = std::move(caption);
        updateActionCaption(selectedChoice());
    }
    const juce::String& actionCaption() const { return defaultCaption; }
    void enableLocalFileSearch(std::function<void(LocalPluginFiles)> ready)
    {
        offersLocalFiles = true;
        import.setButtonText(juce::String::fromUTF8("查找本机插件…"));
        import.setTitle(juce::String::fromUTF8("按名称查找本机插件"));
        import.setTooltip(juce::String::fromUTF8("只列出常用安装目录中的文件。选好插件后再单独导入。"));
        localFilesReady = std::move(ready);
        import.onClick = [this]
        {
            if (pluginLookup || !isEnabled()) return;
            auto cancelled = pluginLookup = std::make_shared<std::atomic<bool>>(false);
            import.setEnabled(false);
            import.setButtonText(juce::String::fromUTF8("正在查找…"));
            juce::Component::SafePointer<MachinePicker> safe(this);
            static juce::ThreadPool pool(juce::ThreadPool::Options{}.withThreadName("YourRack file search")
                .withNumberOfThreads(1).withDesiredThreadPriority(juce::Thread::Priority::low));
            pool.addJob([safe, cancelled]
            {
                if (cancelled->load(std::memory_order_relaxed)) return;
                auto result = listLocalPluginFiles(installedPluginLocations(), *cancelled);
                if (cancelled->load(std::memory_order_relaxed)) return;
                juce::MessageManager::callAsync([safe, cancelled, files = std::move(result)]() mutable
                {
                    if (!safe || safe->pluginLookup != cancelled) return;
                    safe->pluginLookup.reset();
                    safe->import.setEnabled(true);
                    safe->import.setButtonText(juce::String::fromUTF8("查找本机插件…"));
                    // Keep owner actions on the message thread. The handoff
                    // may synchronously replace this picker with its results.
                    const auto handoff = safe->localFilesReady;
                    if (handoff) handoff(std::move(files));
                });
            });
        };
    }
    bool cancelLocalFileSearch()
    {
        if (!pluginLookup) return false;
        pluginLookup->store(true, std::memory_order_relaxed);
        pluginLookup.reset();
        import.setEnabled(true);
        import.setButtonText(juce::String::fromUTF8("查找本机插件…"));
        return true;
    }
    void useLocalFileList(const juce::String& query)
    {
        fileList = true;
        list.setTitle(juce::String::fromUTF8("待导入的插件文件"));
        purpose.setTitle(juce::String::fromUTF8("所选插件文件位置"));
        search.setTitle(juce::String::fromUTF8("搜索本机插件文件"));
        search.setHints({"输入插件名或格式", "搜插件"});
        import.setButtonText(juce::String::fromUTF8("其他位置…"));
        import.setTooltip(juce::String::fromUTF8("选择插件文件、插件包或文件夹"));
        cancel.setButtonText(juce::String::fromUTF8("返回"));
        setActionCaption(juce::String::fromUTF8("导入所选"));
        search.setText(query, false);
        filter();
    }
    bool isLocalFileList() const noexcept { return fileList; }
    bool isSuggestionPage() const noexcept { return firstEffects; }
    void showHeadphonePhaseSelector(double processingRate)
    {
        using PhaseMode = GraphicEqDesign::PhaseMode;
        setupGraphicEqPhaseChoices(headphonePhase, PhaseMode::minimumPhase);
        headphoneProcessingRate = processingRate;
        headphonePhase.setComponentID("headphoneProfilePhase");
        headphonePhase.setTooltip(juce::String::fromUTF8("最小相位延迟较低。线性相位可能前振铃；短延迟模式按曲线复杂度延长滤波器。"));
        headphonePhase.onChange = [this] { refreshSelectionDetails(); };
        import.setVisible(false);
        addAndMakeVisible(headphonePhase);
        refreshSelectionDetails();
        resized();
    }
    GraphicEqDesign::PhaseMode selectedHeadphonePhase() const
    { return static_cast<GraphicEqDesign::PhaseMode>(headphonePhase.getSelectedId() - 1); }
    void enableEqPhaseChoices(double processingRate)
    {
        setupGraphicEqPhaseChoices(eqPhase, GraphicEqDesign::PhaseMode::minimumPhase);
        eqPhase.setTitle(juce::String::fromUTF8("均衡器相位"));
        eqPhase.setComponentID("machinePickerEqPhase");
        eqPhase.setTooltip(juce::String::fromUTF8("选择均衡器相位。线性相位 FIR 可能前振铃，实际延迟取决于滤波器。"));
        eqPhase.onChange = [this]
        {
            refreshSelectionDetails();
            if (const int row = list.getSelectedRow(); row >= 0) list.repaintRow(row);
        };
        eqProcessingRate = processingRate;
        addChildComponent(eqPhase);
        refreshSelectionDetails();
    }
    Group currentGroup() const { return firstEffects ? Group::starter : browsingGroup; }
    const juce::String& suggestedTarget() const { return suggestedDestination; }
    enum class Suggestion { add, apply, replace };
    Suggestion suggestionAction() const noexcept { return suggestion; }
    bool offersDirectApply() const noexcept { return suggestion == Suggestion::apply; }
    bool replacing() const noexcept { return suggestion == Suggestion::replace; }
    void enableSuggestedEffects(juce::String destination, bool openSuggestions, Suggestion mode = Suggestion::add)
    {
        if (!hasStarterChoices || destination.isEmpty()) return;
        suggestedDestination = std::move(destination);
        suggestion = mode;
        if (replacing()) setDescription(juce::String::fromUTF8("更换 ") + suggestedDestination + juce::String::fromUTF8(" · ") + detail);
        setSuggestedFace(openSuggestions);
        if (isShowing() && firstEffects) search.grabKeyboardFocus();
    }
    void setGroup(Group group)
    {
        browsingGroup = group >= Group::all && group <= Group::starter
            && (group != Group::starter || hasStarterChoices) ? group : Group::all;
        filter();
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(juce::Colours::black.withAlpha(.64f));
    }
private:
    // Let JUCE occlude the live rack only under the solid metal rectangle.
    // The surrounding veil remains translucent and accepts no control input.
    struct Plate final : juce::Component
    {
        explicit Plate(MachinePicker& picker) : owner(picker)
        {
            setOpaque(true);
            setInterceptsMouseClicks(false, false);
            setAccessible(false);
        }
        void paint(juce::Graphics& g) override
        {
            g.fillAll(juce::Colour(0xff050707));
            g.setOrigin(-getX(), -getY());
            owner.paintPlate(g);
        }
        MachinePicker& owner;
    };
    void paintPlate(juce::Graphics& g)
    {
        if (face.isEmpty()) return;
        const auto shell = shellBounds();
        const float scale = cacheScale(g);
        if (shell.getWidth() >= 100 && shell.getHeight() >= 100)
            g.drawImage(cached(faceCache, shell.getWidth(), shell.getHeight(), scale, [this, shell](juce::Graphics& ig)
            {
                ig.addTransform(juce::AffineTransform::translation(float(-shell.getX()), float(-shell.getY())));
                paintCabinet(ig, shell);
            }), shell.toFloat());
        else
        {
            hifi::controlFascia(g, face, false);
            hifi::screenLabel(g, title, face.withTrimmedLeft(26).withTrimmedTop(20).withHeight(26), 19);
        }
        if (const auto action = emptySearchAction(); !action.isEmpty())
        {
            const auto message = fileList ? (searching ? "没有匹配的插件文件" : "常用目录中没有找到插件")
                : searching ? "内置效果和已导入的插件中没有匹配项" : "还没有导入插件";
            hifi::screenText(g, juce::String::fromUTF8(message),
                list.getBounds().reduced(8, 0).withY(action.getY() - 34).withHeight(26),
                15.f, hifi::ink, juce::Justification::centred);
        }
        else if (visible.empty())
        {
            const auto slot = list.getBounds().withHeight(list.getRowHeight());
            g.drawImage(rowSlot(slot.getWidth(), slot.getHeight(), scale), slot.toFloat());
            hifi::screenLabel(g, juce::String::fromUTF8(fileList ? (searching ? "未找到匹配文件" : "常用安装目录中未找到插件")
                : hearingKeys.front().isVisible() ? "可在下方选择具体听感"
                : filteredGroup == Group::plugins ? "尚未导入插件"
                : searching ? "没有匹配的效果，试试「低音太多」或「声场太窄」"
                : filteredGroup != Group::all ? "此分类暂无效果" : "暂无可选项目"),
                {slot.getX()+24, slot.getY()+17, slot.getWidth()-40, 20}, 14, hifi::muted);
        }
        if (!firstEffects)
        {
            if (hearingKeys.front().isVisible() && purpose.getWidth() >= 460)
                hifi::screenLabel(g, juce::String::fromUTF8("细化搜索"),
                    purpose.getBounds().withTrimmedLeft(12).withWidth(68), 12.f, hifi::accent);
            auto window = selectionWindow().reduced(12, 1);
            const auto* current = selectedChoice();
            if (joinedDetails())
            {
                if (current)
                    hifi::screenText(g, current->name, window, 13.5f, hifi::copper, juce::Justification::centredLeft);
                else if (const auto n = countWidth())
                    hifi::screenText(g, juce::String(int(visible.size())) + juce::String::fromUTF8(" 个效果"),
                        purpose.getBounds().withX(purpose.getRight()).withWidth(n-12), 13.f, hifi::muted, juce::Justification::centredRight);
            }
            else
            {
                hifi::screenLabel(g, juce::String(int(visible.size())) + juce::String::fromUTF8(fileList ? " 项" : " 个"),
                    window.removeFromLeft(58), 11.f, hifi::muted);
                if (current)
                    hifi::screenText(g, current->name, window, 12.5f, hifi::copper, juce::Justification::centredRight);
            }
        }
    }
public:
    bool offerFileLookup() const
    {
        return !firstEffects && visible.empty() && onImport && !topic
            && (fileList || (offersLocalFiles && (searching || filteredGroup == Group::plugins)));
    }
    juce::Rectangle<int> emptySearchAction() const
    {
        const auto bay = list.getBounds();
        if (!offerFileLookup() || bay.getHeight() < 86 || bay.getWidth() < 192) return {};
        return bay.withSizeKeepingCentre(juce::jmin(214, bay.getWidth() - 24), 36).translated(0, 16);
    }
    void placeFileLookup()
    {
        // Move the one explicit lookup action into the empty well. Neither
        // typing, clearing the query nor pressing Return starts a scan.
        const auto action = emptySearchAction();
        list.setVisible(action.isEmpty());
        if (!action.isEmpty()) import.setBounds(action);
    }
    void resized() override
    {
        if (getWidth() <= 40 || getHeight() <= 40) return;
        if (effectiveGroup() != filteredGroup) { filter(); return; }
        const bool catalogue = !firstEffects && showsGroups();
        const bool rail = catalogue && !searching;
        const bool wrap = catalogue && wrapGroupKeys();
        const int railHeight = catalogue ? (wrap ? 72 : 38) : 0;
        const bool wide = shortCabinet();
        const int inset = shallowCabinet() ? 6 : wide ? 10 : 20;
        const int listTop = (shallowCabinet() ? 65 : wide ? 73 : 131) + (rail ? railHeight : 0);
        const int baseHeight = listTop + (firstEffects ? (wide ? 54 : 63) : (wide ? 88 : 133));
        const bool common = !searching && filteredGroup == Group::starter;
        // Size the catalogue for the window, once, independently of how
        // many effects match. Search borrows the category rail's height.
        // The field, confirmation and cancel contacts never follow a row.
        const int reclaimed = searching ? railHeight : 0;
        const int room = getHeight() - 2 * inset - baseHeight - reclaimed;
        const int capacity = juce::jlimit(1, 9, room / 56);
        const int rows = catalogue ? capacity : searching ? juce::jlimit(3, 6, room / 72)
                       : offerFileLookup() ? juce::jmin(3, capacity)
                       : juce::jlimit(1, common ? int(starterEffects.size()) : capacity, int(visible.size()));
        const int slotHeight = juce::jlimit(52, rowHeight, room / rows);
        const int height = wide ? getHeight() - 2 * inset
                                : juce::jmin(baseHeight + reclaimed + slotHeight * rows, getHeight() - 40);
        const int bay = juce::jmax(1, height - baseHeight);
        const auto fitRows = [bay](int minimum) { return juce::jlimit(52, rowHeight, bay / juce::jmax(1, bay / minimum)); };
        const int pitch = shallowCabinet() && bay < 104 ? juce::jlimit(32, 51, bay / 2)
                        : wide ? fitRows(52) : reclaimed ? fitRows(56) : slotHeight;
        const int faceWidth = juce::jmin(wide ? 908 : 660, getWidth()-40);
        face = { (getWidth()-faceWidth)/2, inset, faceWidth, height };
        plate.setBounds(shellBounds());
        add.setVisible(!firstEffects);
        browseAll.setVisible(suggestedDestination.isNotEmpty());
        browseAll.setBounds(face.getRight()-174, face.getY()+16, 148, 30);
        if (wide)
        {
            const int start = face.getX() + faceWidth / 3;
            const int end = browseAll.isVisible() ? browseAll.getX() - 16 : face.getRight() - 26;
            search.setBounds(start, face.getY() + (shallowCabinet() ? 11 : 15), end - start, 34);
        }
        else search.setBounds(face.getX()+80, face.getY()+83, face.getWidth()-106, 34);
        clearSearch.setBounds(search.getRight()-56, search.getY()+2, 54, search.getHeight()-4);
        const bool showStarterKey = hasStarterChoices && suggestedDestination.isEmpty();
        const int keyCount = int(groups.size()) - int(!showStarterKey);
        juce::Rectangle<int> activeKey;
        for (size_t i = 0; i < groups.size(); ++i)
        {
            const bool starterKey = i == groups.size() - 1;
            groups[i].setVisible(rail && (!starterKey || showStarterKey));
            const int width = face.getWidth()-52;
            const int position = starterKey ? 0 : int(i) + int(showStarterKey);
            // Keep the category and its selected key together across a resize.
            // Use two physical banks when one would crush the engraved names.
            const int columns = wrap ? (keyCount + 1) / 2 : keyCount;
            const int bank = position / columns, column = position % columns;
            const int count = bank ? keyCount - columns : columns;
            const int left = column * width / count, right = (column + 1) * width / count;
            if (!groups[i].isVisible()) continue;
            groups[i].setBounds(face.getX()+26+left, face.getY()+(wide ? 70 : 127)+bank*34, right-left, 30);
            if (!wrap && groups[i].getToggleState()) activeKey = groups[i].getBounds();
        }
        // At two rows the active key carries the state alone. A travelling
        // lamp across the lower row would point to an unrelated category.
        const auto bank = juce::Rectangle<int>{face.getX()+26, face.getY()+(wide ? 70 : 127), face.getWidth()-52, 30};
        groupLamp.follow(bank, activeKey);
        const juce::Rectangle<int> listBounds{face.getX()+26, face.getY()+listTop,
            face.getWidth()-52, bay};
        const bool listResized = list.getBounds() != listBounds;
        // Glass spans the list and its keys. Filtering only changes how
        // much of the glass is occupied, not the baked artwork underneath.
        const auto well = listBounds.expanded(5, 0).withTop(face.getY() + (shallowCabinet() ? 63 : wide ? 68 : 125))
            .withBottom(listBounds.getBottom() + 4);
        if (std::exchange(trayBounds, well) != well) faceCache = {};
        if (list.getRowHeight() != pitch) list.setRowHeight(pitch);
        list.setBounds(listBounds);
        // Keep the current row in view when the native editor is shortened.
        if (const auto selected = list.getSelectedRow(); selected >= 0 && (wide || listResized))
            list.scrollToEnsureRowIsOnscreen(selected);
        layoutHearingKeys();
        auto footer = juce::Rectangle<int>(face.getX()+26, face.getBottom()-48, face.getWidth()-52, 30);
        if (firstEffects)
        {
            cancel.setBounds(footer.removeFromRight(92));
            import.setVisible(offersLocalFiles && footer.getWidth() >= 112);
            if (import.isVisible()) import.setBounds(footer.removeFromLeft(juce::jmin(136, footer.getWidth() - 8)));
            placeFileLookup();
            return;
        }
        if (wide)
        {
            auto actions = footer.removeFromRight(shortActionWidth()).translated(0, 4);
            auto options = actions.translated(0, -36);
            const int secondaryWidth = (actions.getWidth() - 8) * 40 / 100;
            cancel.setBounds(actions.removeFromLeft(secondaryWidth));
            add.setBounds(actions.withTrimmedLeft(8));
            if (eqPhase.getParentComponent()) import.setVisible(bool(onImport));
            headphonePhase.setBounds(options);
            if (import.isVisible() && eqPhase.isVisible())
            {
                import.setBounds(options.removeFromLeft(secondaryWidth));
                options.removeFromLeft(8);
            }
            else import.setBounds(options);
            eqPhase.setBounds(options);
            placeFileLookup();
            return;
        }
        const int available = juce::jmax(3, footer.getWidth()-16);
        add.setBounds(footer.removeFromRight(juce::jmin(120, available*34/100))); footer.removeFromRight(8);
        cancel.setBounds(footer.removeFromRight(juce::jmin(92, available*26/100))); footer.removeFromRight(8);
        import.setBounds(footer.withWidth(juce::jmin(136, footer.getWidth())));
        headphonePhase.setBounds(footer.withWidth(juce::jmin(190, footer.getWidth())));
        if (eqPhase.isVisible() && importFitsBesideEqPhase()) footer.removeFromLeft(144);
        eqPhase.setBounds(footer.withWidth(juce::jmin(190, footer.getWidth())));
        if (eqPhase.getParentComponent()) import.setVisible(bool(onImport) && (!eqPhase.isVisible() || importFitsBesideEqPhase()));
        placeFileLookup();
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (search.isComposing()) return false;
        if (key.getModifiers().getRawFlags() == juce::ModifierKeys::commandModifier
            && (key.getKeyCode() == 'F' || key.getKeyCode() == 'f') && search.isShowing() && search.isEnabled())
        {
            search.grabKeyboardFocus();
            search.selectAll();
            return true;
        }
        if (key == juce::KeyPress::escapeKey) { escapeSearchOrCancel(); return true; }
        return false;
    }
    int getNumRows() override { return int(visible.size()); }
    const Choice* selectedChoice() const
    {
        const int row = list.getSelectedRow();
        return row >= 0 && row < int(visible.size()) ? &choices[visible[size_t(row)]] : nullptr;
    }
    static bool sameProvider(const PluginRecord& current, const PluginRecord& previous)
    {
        return previous.pluginFormatName.isNotEmpty() && previous.fileOrIdentifier.isNotEmpty()
            && current.pluginFormatName == previous.pluginFormatName
            && current.fileOrIdentifier == previous.fileOrIdentifier
            && current.nativeId == previous.nativeId
            && (previous.nativeId.isNotEmpty() || current.isDuplicateOf(previous));
    }
    juce::Array<PluginRecord> recentImports() const
    {
        juce::Array<PluginRecord> records;
        for (const auto& choice : choices)
            if (choice.importedThisTime) records.add(choice.plugin);
        return records;
    }
    // Restore presentation from a suspended import, never load/choose a
    // provider or reuse an old row number in a fresh catalogue snapshot.
    bool restoreSelection(const Choice& previous)
    {
        list.deselectAllRows(); int row = -1;
        for (size_t i = 0; i < visible.size(); ++i)
        {
            const auto& current = choices[visible[i]];
            const bool same = previous.builtin.isNotEmpty() ? current.builtin == previous.builtin
                : current.builtin.isEmpty() && sameProvider(current.plugin, previous.plugin);
            if (!same) continue;
            if (row >= 0) return false; // Ambiguous identities stay unselected.
            row = int(i);
        }
        if (row < 0) return false;
        list.selectRow(row, true); return true;
    }
private:
    struct SearchEntry
    {
        juce::String text, compactTitle, compactId, caption;
    };
    // Keep the first line about the audible change. The full description,
    // including safety limits, remains in the selection panel and accessible name.
    static juce::String listeningCaption(const Choice& choice)
    {
        if (choice.group == Group::none) return {};
        const auto& id = choice.builtin;
        const auto separator = juce::String::fromUTF8(" · ");
        if (id.isEmpty())
        {
            if (choice.group != Group::plugins) return {};
            juce::StringArray parts;
            if (choice.purpose.startsWith("ID "))
                parts.add(choice.purpose.upToFirstOccurrenceOf(separator, false, false));
            if (choice.plugin.manufacturerName.isNotEmpty()) parts.add(choice.plugin.manufacturerName);
            if (choice.plugin.category.isNotEmpty()) parts.addIfNotAlreadyThere(choice.plugin.category);
            return parts.joinIntoString(separator);
        }
        static constexpr std::pair<const char*, const char*> labels[] = {
            {"intuitive-voicing", "按听感调节温暖、解析、声场宽度和纵深"},
            {"intuitive-tone", "用六个推子调低音、人声和亮度，总音量会降低"},
            {"__curve_minimum__", "在曲线上拖动频点，调节低音、中音和高音"},
            {"parametric-eq", "自选五个频段，调节强弱和带宽"},
            {"Warmth", "增加谐波，让声音更暖"},
            {"crossfeed", "混入少量另一声道的声音，减轻耳机贴耳感"},
            {"stereo-field", "调节声场宽度，或切换到单声道"},
            {"stereo-compressor", "缩小强弱差距，左右声道一起变化"},
            {"peak-limiter", "限制左右声道的采样峰值"},
            {"__headphone_profiles__", "选择耳机型号，生成可编辑的校正曲线"},
            {"Trim", "调高或调低这里的音量"},
            {"High-pass", "减少低频隆隆声"},
            {"dynamic-eq", "声音变强时压低指定频段，需设置削减上限"},
            {"spectral-resonance", "只压低突出的共振频率"},
            {"spectral-resonance-short", "更快地压低共振，低频分辨率较低"},
            {"spectral-resonance-bass", "更细致地抑制低频共振"},
            {"harmonic-color-4x", "混入谐波染色，使用 4 倍过采样"},
            {"harmonic-color-8x", "混入谐波染色，使用 8 倍过采样"},
            {"channel-alignment", "对齐左右声道的音量、极性和到达时间"},
            {"precision-alignment", "微调小于一个采样点的左右时差"},
            {"low-q-shelf", "整体增加或减少低音"},
            {"high-q-shelf", "整体增加或减少高音"},
            {"band-limit", "同时削弱过低和过高的频率"},
            {"ms-encode", "将左右声道分成中央与两侧，处理后需解码"},
            {"ms-decode", "把中央与两侧还原为左右声道"},
            {"loudness-meter", "查看这里的响度，保留原声"},
            {"spectrum-analyzer", "观察各频段的强弱，保留原声"},
            {"matrix-ir", "加载脉冲响应，模拟音箱或房间的声音"},
            {"listening-profile:low-volume-light", "轻度补偿低音，固定前级 −8.40 dB"},
            {"listening-profile:low-volume-medium", "加强低音补偿，固定前级 −14.21 dB"},
            {"__room_designer__", "摆放音箱和听音位，调节房间反射"},
            {"__eqtext__", "从文件读取参数 EQ 或频响曲线"},
            {"__eqpaste__", "粘贴 EQ 文本，预览后加入"},
            {"__eqtext_linear__", "导入均衡曲线，会增加延迟，可能产生前振铃"}
        };
        for (const auto& [key, label] : labels)
            if (id == key)
            {
                auto result = juce::String::fromUTF8(label);
                if (choice.purpose.startsWith(juce::String::fromUTF8("效果延迟约 ")) && choice.purpose.contains(separator))
                    result += separator + choice.purpose.upToFirstOccurrenceOf(separator, false, false);
                return result;
            }
        return {};
    }
    static juce::String compactName(const juce::String& name)
    {
        return listeningNameKey(name);
    }
    void escapeSearchOrCancel()
    {
        if (cancelLocalFileSearch()) return;
        if (search.getText().isNotEmpty()) clearSearch.onClick();
        else if (onCancel) onCancel();
    }
    void layoutHearingKeys()
    {
        // Reuse the idle description window. The results and confirmation
        // controls stay put when a topic changes or a result is selected.
        const int offset = joinedDetails() ? (selectedChoice() ? 97 : 109) : shortCabinet() ? 52 : 121;
        purpose.setBounds(face.getX()+26, face.getBottom()-offset, selectionWindow().getWidth() - countWidth(), 42);
        const bool show = topic && !firstEffects && !selectedChoice() && purpose.getWidth() >= 280;
        purpose.setVisible(!firstEffects && !show);
        auto row = purpose.getBounds().reduced(6, 5);
        if (purpose.getWidth() >= 460) row.removeFromLeft(76);
        for (size_t i = 0; i < hearingKeys.size(); ++i)
        {
            auto& key = hearingKeys[i];
            key.setVisible(show);
            if (!show) continue;
            const auto caption = juce::String::fromUTF8(topic->questions[i]);
            if (key.getButtonText() != caption)
            {
                key.setButtonText(caption);
                key.setTitle(juce::String::fromUTF8("细化搜索 · ") + caption);
            }
            key.setBounds(row.removeFromLeft(row.getWidth()/int(hearingKeys.size()-i)).reduced(3,0));
        }
    }
    void refineListeningSearch(size_t i)
    {
        if (!topic || i >= hearingKeys.size() || !hearingKeys[i].isVisible()
            || listeningTopic(search.getText()) != topic) return;
        broaderQuery = search.getText();
        refinedQuery = juce::String::fromUTF8(topic->questions[i]);
        search.setText(refinedQuery, false);
        filter();
        if (isShowing()) search.grabKeyboardFocus();
    }
    void searchChanged()
    {
        if (firstEffects && search.getText().trim().isNotEmpty())
        {
            setSuggestedFace(false, false);
            searchFromStarters = true;
        }
        else if (searchFromStarters && search.getText().isEmpty()) setSuggestedFace(true);
        else filter();
    }
    void setSuggestedFace(bool value, bool restoreSearch = true)
    {
        searchFromStarters = false;
        if (value && !firstEffects)
        {
            parkedSearch = search.getText();
            search.setText({}, false);
        }
        else if (!value && firstEffects && restoreSearch)
            search.setText(parkedSearch, false);
        firstEffects = value;
        faceCache = {};
        import.setVisible(!firstEffects && bool(onImport));
        browseAll.setButtonText(juce::String::fromUTF8(firstEffects ? "全部效果 ›" : "‹ 常用效果"));
        browseAll.setTitle(juce::String::fromUTF8(firstEffects ? "浏览全部效果" : "返回常用效果"));
        filter();
    }
    static juce::String groupName(Group group)
    {
        static const char* names[] = {"", "全部", "均衡", "音色", "空间", "动态", "工具", "插件", "常用"};
        return juce::String::fromUTF8(names[int(group)]);
    }
    struct StarterCopy { const char* title = nullptr; const char* purpose = nullptr; };
    static StarterCopy starterCopy(const Choice& choice)
    {
        if (choice.group == Group::none) return {};
        for (const auto& effect : starterEffects)
            if (choice.builtin == effect.id) return {effect.title, effect.purpose};
        return {};
    }
    static GraphicEqDesign::PhaseMode phaseForQuery(const juce::String& query)
    {
        using Phase = GraphicEqDesign::PhaseMode;
        const auto key = compactName(query);
        if (const auto* named = namedListeningMatch(key))
        {
            if (juce::String(named->id) == "parametric-eq-linear-short") return Phase::shortLinearPhase;
            if (juce::String(named->id) == "parametric-eq-linear") return Phase::linearPhase;
        }
        return key.contains(juce::String::fromUTF8("短延迟")) || key.contains("shortlinear")
            ? Phase::shortLinearPhase : key.contains(juce::String::fromUTF8("线性相位")) || key.contains("linearphase")
            ? Phase::linearPhase : Phase::minimumPhase;
    }
    bool appliesOnSelection(const Choice& choice, const ListeningControlMatch& match = {}) const
    {
        // A search may match several faders without selecting any one of them.
        // Keep that choice in the editor until the listener explicitly applies it.
        if (!offersDirectApply() || match.target.isNotEmpty() || match.hint.isNotEmpty()
            || (searching && choice.builtin == "intuitive-voicing") || !starterCopy(choice).title) return false;
        // The catalog shares one row between all curve phases. Its badge and
        // the action must follow the resolved variant, including search hints.
        if (!firstEffects && choice.builtin == "__curve_minimum__" && eqPhase.getParentComponent())
        {
            const auto phase = eqPhase.isVisible() && selectedEq == choice.builtin
                ? static_cast<GraphicEqDesign::PhaseMode>(eqPhase.getSelectedId() - 1) : phaseForQuery(search.getText());
            return phase == GraphicEqDesign::PhaseMode::minimumPhase;
        }
        return true;
    }
    static std::vector<Choice> ordered(std::vector<Choice> snapshot)
    {
        if (std::none_of(snapshot.begin(), snapshot.end(), [](const auto& c) { return c.group != Group::none; })) return snapshot;
        const auto rank = [](const Choice& choice)
        {
            static const char* common[] = {"intuitive-voicing", "intuitive-tone", "__curve_minimum__", "parametric-eq", "Warmth",
                "crossfeed", "stereo-field", "stereo-compressor", "peak-limiter", "__headphone_profiles__"};
            for (int i = 0; i < int(std::size(common)); ++i) if (choice.builtin == common[i]) return i;
            return choice.builtin.isEmpty() ? 1000 : 100;
        };
        std::stable_sort(snapshot.begin(), snapshot.end(), [&](const auto& a, const auto& b)
        {
            if (a.importedThisTime != b.importedThisTime) return a.importedThisTime;
            const int x = rank(a), y = rank(b);
            return x != y ? x < y : x == 1000 && a.name.compareIgnoreCase(b.name) < 0;
        });
        return snapshot;
    }
    bool wrapGroupKeys() const { return getWidth() < 540 && getHeight() >= 454; }
    bool showsGroups() const
    {
        return getWidth() >= 352 && getHeight() >= 410 && (getWidth() >= 430 || wrapGroupKeys())
            && std::any_of(choices.begin(), choices.end(), [](const auto& c) { return c.group != Group::none; });
    }
    Group effectiveGroup() const
    {
        if (firstEffects) return Group::starter;
        return search.getText().trim().isNotEmpty() || !showsGroups() ? Group::all : browsingGroup;
    }
    bool navigateGroup(size_t from, int code)
    {
        if (search.isComposing() || !groups[from].isVisible() || !groups[from].isEnabled()) return false;
        if (code == juce::KeyPress::upKey || code == juce::KeyPress::downKey)
        {
            if (code == juce::KeyPress::upKey) search.grabKeyboardFocus();
            else if (visible.empty() && import.isVisible()) import.grabKeyboardFocus();
            else if (list.isVisible() && !visible.empty())
            {
                list.stopTravel();
                if (list.getSelectedRow() < 0) list.selectRow(0);
                list.grabKeyboardFocus();
            }
            return true;
        }
        if (code != juce::KeyPress::leftKey && code != juce::KeyPress::rightKey) return false;
        // The optional starter key is last in storage but first on the
        // faceplate. Cycling through visible keys preserves both orders.
        const auto step = code == juce::KeyPress::leftKey ? groups.size() - 1 : size_t(1);
        for (size_t i = (from + step) % groups.size(); i != from; i = (i + step) % groups.size())
        {
            if (!groups[i].isVisible() || !groups[i].isEnabled()) continue;
            setGroup(Group(int(i) + int(Group::all)));
            if (groups[i].isShowing()) groups[i].grabKeyboardFocus();
            break;
        }
        return true;
    }
    bool keyPressed(const juce::KeyPress& key, juce::Component*) override
    {
        if (search.isComposing()) return false;
        if (key != juce::KeyPress::upKey && key != juce::KeyPress::downKey) return false;
        list.stopTravel();
        if (!visible.empty())
        {
            const int current = list.getSelectedRow();
            const int next = current < 0 ? (key == juce::KeyPress::downKey ? 0 : int(visible.size())-1)
                : juce::jlimit(0, int(visible.size())-1, current + (key == juce::KeyPress::downKey ? 1 : -1));
            automaticSearchSelection = false;
            list.selectRow(next); list.scrollToEnsureRowIsOnscreen(next);
        }
        return true;
    }
    void choose(std::optional<MachineOpeningPointer> opening = {}, bool confirmed = false)
    {
        // A filename is not an already scanned effect. Neither an automatic
        // search match, Enter in the search box nor a double-click loads it.
        if (fileList && !confirmed)
        {
            if (selectedChoice() && list.isShowing()) list.grabKeyboardFocus();
            return;
        }
        if (const auto* choice = selectedChoice(); choice && onChoose)
        {
            auto selection = *choice;
            if (eqPhase.isVisible())
            {
                using Phase = GraphicEqDesign::PhaseMode;
                const auto phase = static_cast<Phase>(eqPhase.getSelectedId() - 1);
                if (GraphicEqDesign::isLinearPhase(phase))
                {
                    const bool shorter = phase == Phase::shortLinearPhase;
                    if (selection.builtin == "__curve_minimum__") selection.builtin = shorter ? "__curve_linear_short__" : "__curve_linear__";
                    else selection.builtin += shorter ? "-linear-short" : "-linear";
                }
            }
            selection.opening = opening;
            const auto& match = selectedMatch();
            selection.listeningControl = match.target;
            if (searching)
            {
                const auto query = search.getText().trim();
                const auto* cue = listeningRequest(query);
                if ((selection.builtin == "intuitive-voicing" && selection.listeningControl.isEmpty())
                    || (cue && selection.listeningControl == cue->control
                        && (selection.builtin == "intuitive-voicing" || selection.builtin == "intuitive-tone")))
                    selection.listeningQuery = query;
            }
            selection.applyAfterInsert = appliesOnSelection(selection, match);
            onChoose(std::move(selection));
        }
    }
    const ListeningControlMatch& selectedMatch() const
    {
        static const ListeningControlMatch none;
        const auto row = list.getSelectedRow();
        return row >= 0 && row < int(visible.size()) ? controlHints[visible[size_t(row)]] : none;
    }
    void filter()
    {
        // Save a position, never an insertion command. The snapshot and
        // group order are immutable while this picker is open. Store rows
        // rather than pixels so a resize during search is harmless.
        const juce::ScopedValueSetter<bool> rebuilding(rebuildingList, true);
        if (!firstEffects && !searching && !visible.empty() && list.getHeight() > 0)
            scrollRows[size_t(filteredGroup)] = double(list.getViewport()->getViewPositionY()) / list.getRowHeight();
        list.resetTravel(!firstEffects);
        firstPointerChoice = choices.size();
        const bool wasAutomatic = automaticSearchSelection;
        const int oldRow = list.getSelectedRow();
        const size_t old = oldRow >= 0 && oldRow < int(visible.size()) ? visible[size_t(oldRow)] : choices.size();
        list.deselectAllRows(); visible.clear(); controlHints.assign(choices.size(), {});
        const auto query = firstEffects ? juce::String() : search.getText().trim();
        if (query != refinedQuery && refinedQuery.isNotEmpty())
        {
            refinedQuery.clear();
            broaderQuery.clear();
        }
        const bool refined = refinedQuery.isNotEmpty();
        const auto clearCaption = juce::String::fromUTF8(refined ? "返回" : "清空");
        if (clearSearch.getButtonText() != clearCaption)
        {
            clearSearch.setButtonText(clearCaption);
            clearSearch.setTitle(juce::String::fromUTF8(refined ? "返回上次搜索" : "清空搜索"));
            clearSearch.setTooltip(juce::String::fromUTF8(refined ? "返回上次搜索（Esc）" : "清空搜索，返回刚才浏览的效果（Esc）"));
        }
        topic = hasListeningPair ? listeningTopic(query) : nullptr;
        const auto compactQuery = compactName(query);
        auto words = juce::StringArray::fromTokens(query, juce::String::fromUTF8(" \t\r\n　 "), {});
        words.removeEmptyStrings();
        filteredGroup = effectiveGroup();
        searching = !words.isEmpty();
        clearSearch.setVisible(searching);
        for (size_t i = 0; i < groups.size(); ++i)
        {
            groups[i].setEnabled(words.isEmpty());
            groups[i].setToggleState(Group(int(i)+int(Group::all)) == filteredGroup, juce::dontSendNotification);
            groups[i].setTooltip(words.isEmpty() ? juce::String() : juce::String::fromUTF8("搜索覆盖全部分类；清空后返回分类浏览"));
        }
        const auto containsAllWords = [&](const juce::String& text)
        { return std::all_of(words.begin(), words.end(), [&](const auto& word) { return text.containsIgnoreCase(word); }); };
        const auto* request = listeningRequest(query);
        // Start with the simpler six-band EQ when both tools can help.
        // In an existing rack the user may own either tool, so keep both there.
        const bool toneFirst = request && listeningSuggestion("intuitive-tone", *request).target.isNotEmpty()
            && std::any_of(choices.begin(), choices.end(), [](const auto& c) { return c.builtin == "intuitive-tone"; });
        const auto* named = searching && !fileList ? namedListeningMatch(compactQuery) : nullptr;
        juce::String namedId = named ? named->id : "";
        // Linear and short-linear are phases of one catalogue row. Never
        // point to its minimum-phase variant on a surface with no selector.
        if (namedId.startsWith("parametric-eq-linear"))
            namedId = eqPhase.getParentComponent() ? "parametric-eq" : "";
        std::vector<size_t> exactNames, equivalentNames, matchingNames, suggestions;
        if (filteredGroup == Group::starter) visible = starterRows;
        for (size_t i = 0; filteredGroup != Group::starter && i < choices.size(); ++i)
        {
            const auto& choice = choices[i];
            if (filteredGroup != Group::all && choice.group != filteredGroup) continue;
            const auto& index = searchIndex[i];
            const bool nativeAlias = namedId.isNotEmpty() && namedId == choice.builtin;
            const bool equivalent = nativeAlias || (compactQuery.length() >= 3
                && (index.compactTitle == compactQuery || index.compactId == compactQuery));
            const bool compactMatch = compactQuery.length() >= 3
                && (index.compactTitle.contains(compactQuery) || index.compactId.contains(compactQuery));
            const bool aliasMatch = std::any_of(choice.searchAliases.begin(), choice.searchAliases.end(),
                [&](const auto& alias) { return matchesSearchName(alias, query); });
            if (topic)
            {
                auto related = matchListeningTopic(*topic, choice.builtin, true).controls;
                if (!related.options.empty())
                {
                    controlHints[i] = std::move(related);
                    suggestions.push_back(i);
                    continue;
                }
            }
            if (request && choice.builtin == (toneFirst ? "intuitive-tone" : "intuitive-voicing"))
            {
                auto cueMatch = listeningSuggestion(choice.builtin, *request);
                if (cueMatch.target.isNotEmpty())
                {
                    controlHints[i] = std::move(cueMatch);
                    suggestions.push_back(i);
                    continue;
                }
            }
            if (!nativeAlias && !compactMatch && !aliasMatch && !containsAllWords(index.text)) continue;
            if (searching && (choice.name.equalsIgnoreCase(query) || choice.builtin.equalsIgnoreCase(query)))
                exactNames.push_back(i);
            else if (equivalent) equivalentNames.push_back(i);
            else if (searching && (compactMatch || containsAllWords(choice.name) || containsAllWords(choice.builtin)))
                matchingNames.push_back(i);
            else visible.push_back(i);
            controlHints[i] = matchListeningControls(choice.builtin, words);
        }
        visible.insert(visible.begin(), suggestions.begin(), suggestions.end());
        visible.insert(visible.begin(), matchingNames.begin(), matchingNames.end());
        visible.insert(visible.begin(), equivalentNames.begin(), equivalentNames.end());
        visible.insert(visible.begin(), exactNames.begin(), exactNames.end());
        // A user can type a phrase they just read. Only fall back to the
        // affirmative captions when no name, alias or listening cue matched.
        // Never search the warnings in the full technical description.
        if (searching && visible.empty() && !fileList && !topic && !request && compactQuery.length() >= 2)
            for (size_t i = 0; i < choices.size(); ++i)
                if (choices[i].builtin.isNotEmpty() && searchIndex[i].caption.containsIgnoreCase(query))
                    visible.push_back(i);
        // Keep a deliberate selection as long as it is still among the
        // matches. An exact, unambiguous name can otherwise be selected
        // without treating related keywords as competing choices.
        const bool refineFirst = topic && exactNames.empty() && equivalentNames.empty();
        const bool namedOnly = namedId.isNotEmpty() && exactNames.empty() && equivalentNames.size() == 1
            && choices[equivalentNames.front()].builtin == namedId;
        const bool uniqueMatch = namedOnly || (visible.size() == 1 && !refineFirst) || (compactQuery.length() >= 3 && exactNames.size() == 1
            && equivalentNames.empty() && choices[exactNames.front()].name.equalsIgnoreCase(query));
        list.updateContent();
        const auto retained = std::find(visible.begin(), visible.end(), old);
        const bool keepSelection = retained != visible.end() && !wasAutomatic;
        // A chosen example targets the suggested control, even when a plug-in
        // shares its name. An explicitly typed name retains normal priority.
        const bool followExample = refined && suggestions.size() == 1;
        if (keepSelection) list.selectRow(int(retained-visible.begin()));
        else if (followExample) list.selectRow(int(std::find(visible.begin(),visible.end(),suggestions.front()) - visible.begin()));
        else if (searching && uniqueMatch) list.selectRow(0);
        refreshSelectionDetails();
        automaticSearchSelection = searching && (uniqueMatch || followExample) && !keepSelection;
        resized();
        if (!selectedChoice())
        {
            const auto row = firstEffects || searching ? 0. : scrollRows[size_t(filteredGroup)];
            list.getViewport()->setViewPosition(0, juce::roundToInt(row * list.getRowHeight()));
        }
        // Children invalidate their own legends, selection and focus. Do
        // not damage the translucent cabinet edges on every keystroke.
        if (!faceCache.image.isValid()) plate.repaint();
        else repaint(list.getBounds());
    }
    juce::String defaultCaption = juce::String::fromUTF8("装入机器");
    void updateActionCaption(const Choice* choice)
    {
        auto caption = defaultCaption;
        if (offersDirectApply())
            caption = juce::String::fromUTF8(choice && appliesOnSelection(*choice, selectedMatch()) ? "添加并应用" : "添加到草稿");
        if (choice)
        {
            const auto& id = choice->builtin;
            if (id == "__headphone_profiles__") caption = juce::String::fromUTF8("选择耳机型号…");
            else if (id == "__eqtext__" || id == "__eqtext_linear__") caption = juce::String::fromUTF8("选择 EQ 文件…");
            else if (id == "__eqpaste__") caption = juce::String::fromUTF8("打开文本预览…");
            else if (id == "__room_designer__") caption = juce::String::fromUTF8("设计房间…");
            else if (id == "matrix-ir") caption = juce::String::fromUTF8("选择响应来源…");
        }
        add.setButtonText(caption);
    }
    void selectedRowsChanged(int) override
    {
        // ListBox notifies synchronously while filtering. Do not relayout
        // a disappearing phase control or expose an intermediate choice.
        if (rebuildingList) return;
        list.stopTravel();
        automaticSearchSelection = false;
        refreshSelectionDetails();
    }
    void refreshSelectionDetails()
    {
        const auto* choice = selectedChoice(); add.setEnabled(choice != nullptr);
        add.setTooltip(choice && choice->builtin.isEmpty() ? choice->plugin.fileOrIdentifier : juce::String());
        const auto* emptyHint = offerFileLookup() && !fileList ? "按文件名查找，选择导入后才会检查插件"
            : searching ? "清空搜索可返回列表"
            : filteredGroup == Group::plugins ? "尚未导入插件"
            : filteredGroup != Group::all ? "点「全部」浏览其他效果"
            : headphonePhase.getParentComponent() ? "暂无可选耳机型号" : "暂无可选效果";
        auto summary = !choice ? juce::String::fromUTF8(visible.empty() ? emptyHint
                : headphonePhase.getParentComponent() ? "选择耳机型号，查看校正延迟"
                : offersDirectApply() ? "选中效果，查看应用方式" : replacing() ? "选择要换上的效果" : "选择效果，查看详情")
            : choice->purpose.isNotEmpty() ? choice->purpose
            : choice->plugin.category.isNotEmpty() ? juce::String::fromUTF8("插件类别：") + choice->plugin.category
            : juce::String::fromUTF8("插件未提供功能分类");
        if (fileList)
            summary = choice ? choice->plugin.fileOrIdentifier
                : juce::String::fromUTF8(visible.empty() ? "检查插件名，或从「其他位置」选择文件" : "选择文件后可查看完整路径");
        if (headphonePhase.isVisible())
            if (const auto latency = headphoneLatencyCaption(choice); latency.isNotEmpty()) summary << "\n" << latency;
        if (eqPhase.getParentComponent())
        {
            using Phase = GraphicEqDesign::PhaseMode;
            const auto id = choice && !firstEffects && (choice->builtin == "low-q-shelf" || choice->builtin == "high-q-shelf"
                || choice->builtin == "parametric-eq" || choice->builtin == "__curve_minimum__")
                ? choice->builtin : juce::String();
            const auto query = search.getText().trim();
            if (id != selectedEq || query != eqPhaseQuery)
            {
                selectedEq = id;
                eqPhaseQuery = query;
                eqPhase.setSelectedId(int(phaseForQuery(query)) + 1, juce::dontSendNotification);
            }
            const bool wasVisible = eqPhase.isVisible();
            eqPhase.setVisible(selectedEq.isNotEmpty());
            import.setVisible(firstEffects ? offersLocalFiles && face.getWidth() >= 256
                : bool(onImport) && (!eqPhase.isVisible() || importFitsBesideEqPhase()));
            if (!rebuildingList && wasVisible != eqPhase.isVisible()) resized();
            if (eqPhase.isVisible())
            {
                const auto phase = static_cast<Phase>(eqPhase.getSelectedId() - 1);
                if (selectedEq == "__curve_minimum__")
                    summary += "\n" + graphicEqPhaseLabel(phase) + " · " + graphicEqDelayBadge(eqProcessingRate, phase);
                else if (phase == Phase::minimumPhase) summary += juce::String::fromUTF8("\n最小相位 · 处理延迟 0 ms");
                else if (const auto frames = LinearParametricEq::minimumLatencySamples(eqProcessingRate, phase == Phase::shortLinearPhase))
                    summary += "\n" + graphicEqPhaseLabel(phase) + juce::String::fromUTF8(" · 延迟至少约 ")
                        + juce::String(1000.0 * frames / eqProcessingRate, 1) + " ms";
            }
        }
        updateActionCaption(choice);
        purpose.setText(summary, juce::dontSendNotification);
        layoutHearingKeys();
        repaint(joinedDetails() ? detailsScreen() : selectionWindow());
        purpose.setTooltip(summary); purpose.setDescription(summary);
    }
    bool importFitsBesideEqPhase() const noexcept { return shortCabinet() || face.getWidth() >= 620; }
    juce::String headphoneLatencyCaption(const Choice* choice)
    {
        using Phase = GraphicEqDesign::PhaseMode;
        const HeadphoneProfile* profile = nullptr;
        Phase storedPhase{};
        if (choice) parseHeadphoneProfileChoice(choice->builtin, profile, storedPhase);
        const auto phase = selectedHeadphonePhase();
        const auto floor = graphicEqLatencyFloor(headphoneProcessingRate, phase);
        const auto key = profile && floor.isNotEmpty() && GraphicEqDesign::isLinearPhase(phase)
            ? headphoneProfileChoiceId(*profile, phase) : juce::String();
        if (key != headphonePreviewKey)
        {
            if (headphonePreview) headphonePreview->store(true, std::memory_order_relaxed);
            headphonePreview.reset();
            headphonePreviewKey = key;
            headphonePreviewCaption.clear();
            if (key.isNotEmpty()) startHeadphonePreview(*profile, phase);
        }
        if (!profile) return {};
        if (headphonePreviewCaption.isNotEmpty()) return headphonePreviewCaption;
        return key.isNotEmpty() ? floor + juce::String::fromUTF8(" · 正在核算曲线延迟") : floor;
    }
    void startHeadphonePreview(const HeadphoneProfile& profile, GraphicEqDesign::PhaseMode phase)
    {
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        headphonePreview = cancelled;
        const auto rate = std::uint32_t(headphoneProcessingRate);
        juce::Component::SafePointer<MachinePicker> safe(this);
        static juce::ThreadPool pool(juce::ThreadPool::Options{}
            .withThreadName("YourRack headphone preview").withNumberOfThreads(1)
            .withDesiredThreadPriority(juce::Thread::Priority::low));
        pool.addJob([safe, cancelled, source = profile.sourceText, rate, phase]
        {
            if (cancelled->load(std::memory_order_relaxed)) return;
            GraphicEqCurve curve;
            GraphicEqDesign::Result design;
            std::string error;
            const auto ready = GraphicEqText::parse(source.toStdString(), curve, error)
                && GraphicEqDesign::design(curve, rate, design, error, phase, cancelled.get());
            if (cancelled->load(std::memory_order_relaxed)) return;
            const auto frames = MatrixConvolver::latencySamples + design.groupDelaySamples;
            juce::MessageManager::callAsync([safe, cancelled, rate, ready, frames]
            {
                if (!safe || safe->headphonePreview != cancelled) return;
                safe->headphonePreviewCaption = ready
                    ? juce::String::fromUTF8("EQ 预计 ") + juce::String(1000.0 * frames / rate, 1)
                        + juce::String::fromUTF8(" ms · ") + juce::String(rate / 1000.0, 1) + " kHz"
                    : juce::String::fromUTF8("当前采样率下未能核实曲线延迟");
                safe->refreshSelectionDetails();
            });
        });
    }
    static bool primaryClick(const juce::MouseEvent& event)
    { return event.mods.isLeftButtonDown() && !event.mods.isPopupMenu() && !event.mods.isMiddleButtonDown()
        && !event.mouseWasDraggedSinceMouseDown(); }
    struct StarterSlot final : juce::Button
    {
        explicit StarterSlot(MachinePicker& picker) : juce::Button(juce::String()), owner(picker) {}
        void mouseUp(const juce::MouseEvent& event) override
        {
            if (primaryClick(event)) opening = MachineOpeningPointer::from(event);
            juce::Component::SafePointer<StarterSlot> safe(this);
            juce::Button::mouseUp(event);
            if (safe) safe->opening.reset();
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            owner.paintSlot(row, g, getWidth(), getHeight(), selected || over || down || hasKeyboardFocus(false));
        }
        MachinePicker& owner;
        std::optional<MachineOpeningPointer> opening;
        int row = -1;
        bool selected = false;
    };
    juce::Component* refreshComponentForRow(int row, bool selected, juce::Component* existing) override
    {
        if (!firstEffects || row < 0 || row >= int(visible.size())) { delete existing; return nullptr; }
        auto* slot = static_cast<StarterSlot*>(existing);
        if (!slot) slot = new StarterSlot(*this);
        slot->row = row;
        if (slot->selected != selected)
        {
            slot->selected = selected;
            slot->repaint();
        }
        const auto choice = choices[visible[size_t(row)]];
        slot->setComponentID("starterEffect-" + choice.builtin);
        slot->setTitle(juce::String::fromUTF8(starterCopy(choice).title)
            + (offersDirectApply() ? juce::String::fromUTF8(" · 添加并应用")
                : replacing() ? juce::String::fromUTF8(" · 在草稿中更换") : juce::String()));
        slot->setDescription(choice.name + juce::String::fromUTF8(" · ") + rowPurpose(choice));
        slot->setMouseCursor(juce::MouseCursor::PointingHandCursor);
        slot->onClick = [this, slot, choice]
        {
            if (firstEffects && onChoose)
            {
                auto selection = choice;
                selection.opening = slot->opening;
                selection.applyAfterInsert = appliesOnSelection(selection);
                onChoose(std::move(selection));
            }
        };
        return slot;
    }
    void listBoxItemClicked(int row, const juce::MouseEvent& event) override
    {
        // The second press may arrive here before DoubleClicked. Only a new
        // local first click may arm selection; opening-click carryover may not.
        if (event.getNumberOfClicks() != 1) return;
        firstPointerChoice = choices.size();
        if (row < 0 || row >= int(visible.size()) || !primaryClick(event)) return;
        automaticSearchSelection = false;
        firstPointerChoice = visible[size_t(row)];
        firstPointerSource = event.source.getIndex();
        firstPointerPress = static_cast<unsigned>(juce::Desktop::getInstance().getMouseButtonClickCounter());
    }
    void listBoxItemDoubleClicked(int row, const juce::MouseEvent& event) override
    {
        const auto first = std::exchange(firstPointerChoice, choices.size());
        if (event.getNumberOfClicks() != 2 || row < 0 || row >= int(visible.size()) || !primaryClick(event)
            || first != visible[size_t(row)] || firstPointerSource != event.source.getIndex()
            || static_cast<unsigned>(juce::Desktop::getInstance().getMouseButtonClickCounter()) != firstPointerPress + 1u) return;
        list.selectRow(row); choose(MachineOpeningPointer::from(event));
    }
    void returnKeyPressed(int) override { choose(); }
    juce::String getNameForRow(int row) override
    {
        if (row < 0 || row >= int(visible.size())) return {};
        const auto& choice = choices[visible[size_t(row)]];
        const auto& hint = controlHints[visible[size_t(row)]].hint;
        const auto& caption = searchIndex[visible[size_t(row)]].caption;
        const auto& cue = hint.isNotEmpty() || filteredGroup == Group::starter || fileList ? hint : caption;
        const auto separator = juce::String::fromUTF8(" · ");
        return choice.name + separator + (cue.isNotEmpty() ? cue + separator : juce::String()) + rowPurpose(choice);
    }
    juce::String getTooltipForRow(int row) override
    {
        if (row < 0 || row >= int(visible.size())) return {};
        const auto& choice = choices[visible[size_t(row)]];
        const auto& hint = controlHints[visible[size_t(row)]].hint;
        if (fileList) return choice.plugin.fileOrIdentifier;
        return choice.name + "\n" + metadata(choice) + (hint.isNotEmpty() ? "\n" + hint : juce::String())
            + (choice.purpose.isNotEmpty() ? "\n" + choice.purpose : juce::String());
    }
    void paintListBoxItem(int row, juce::Graphics& g, int width, int height, bool selected) override
    {
        if (!firstEffects) paintSlot(row, g, width, height, selected);
    }
    void paintSlot(int row, juce::Graphics& g, int width, int height, bool selected)
    {
        if (row < 0 || row >= int(visible.size())) return;
        const auto& choice = choices[visible[size_t(row)]];
        g.drawImage(rowSlot(width, height, cacheScale(g)), juce::Rectangle<float>(0, 0, float(width), float(height)));
        if (selected)
        {
            // This lamp marks a selection, never an audio change.
            g.setColour(hifi::copper.withAlpha(.13f)); g.fillRoundedRectangle(15, 8, float(width-26), float(height-16), 2);
            g.setGradientFill(juce::ColourGradient(juce::Colour(0xffe9e0cf), 0, 12, juce::Colour(0xff8c8270), 0, float(height-12), false));
            g.fillRoundedRectangle(3.5f, 12, 4, float(height-24), 1);
            g.setColour(juce::Colours::black.withAlpha(.5f)); g.fillRect(7.5f, 12.0f, 1.0f, float(height-24));
        }
        const bool singleLine = height < 52;
        const bool showSymbol = width >= 420 && !singleLine && (fileList || choice.group != Group::none);
        const int left = showSymbol ? 68 : 24;
        if (selected)
        {
            g.setColour(hifi::copper.withAlpha(1.f));
            g.drawRoundedRectangle(14.5f, 6.5f, float(width-25), float(height-13), 2.5f, 1.75f);
        }
        if (showSymbol)
        {
            const auto known = machineSymbol(choice.builtin);
            const auto symbol = choice.builtin == "__headphone_profiles__" ? MachineSymbol::phones
                : choice.builtin == "__room_designer__" ? MachineSymbol::room
                : choice.group == Group::equalizer && known == MachineSymbol::module ? MachineSymbol::eq : known;
            paintMachineSymbol(g, {22, 0, 34, height}, symbol, isEnabled(), false);
        }
        const auto name = firstEffects ? juce::String::fromUTF8(starterCopy(choice).title) : choice.name;
        const auto& match = controlHints[visible[size_t(row)]];
        const bool directApply = appliesOnSelection(choice, match);
        // Only a starter key is a one-press command. A catalogue row selects
        // first, and the illuminated confirmation key performs the action.
        const auto badge = directApply ? juce::String::fromUTF8(firstEffects ? "添加并应用 ›" : "可直接应用")
            : firstEffects ? juce::String::fromUTF8(replacing() ? "更换 ›" : "添加 ›")
            : choice.credit.isNotEmpty() ? choice.credit
            : choice.builtin.isNotEmpty() ? juce::String() : choice.plugin.pluginFormatName;
        const int badgeWidth = badge.isEmpty() ? 0 : firstEffects || directApply || badge.length() > 7 ? 112 : 58;
        const int titleY = singleLine ? (height - 24) / 2 : height < 60 ? 4 : 8;
        hifi::screenLabel(g, name, {left, titleY, juce::jmax(1, width-left-badgeWidth-28), 24}, 15.5f,
            selected ? hifi::ink : hifi::accent);
        hifi::screenText(g, badge, {width-badgeWidth-20, titleY+3, badgeWidth, 19}, firstEffects || directApply ? 13.f : 11.5f,
            firstEffects || directApply ? hifi::copper : hifi::muted, juce::Justification::centredRight);
        // In the shortest native windows keep two full choices. The selected
        // machine's purpose stays in the fixed display below the list.
        if (singleLine) return;
        // A keyword hit names the real matching controls in the existing row.
        // These hints are cached by filter(), never scanned during painting.
        // The selected summary below still keeps the full machine purpose.
        const auto& hint = match.hint;
        const auto separator = juce::String::fromUTF8(" · ");
        const bool nameInTitle = firstEffects && (choice.name == name || choice.name.startsWith(name + separator));
        const auto& caption = searchIndex[visible[size_t(row)]].caption;
        const bool brief = filteredGroup != Group::starter && !fileList && hint.isEmpty() && caption.isNotEmpty();
        const auto summary = firstEffects && !nameInTitle ? choice.name + separator + rowPurpose(choice)
            : hint.isNotEmpty() ? hint : brief ? caption : rowPurpose(choice);
        const int subtitleY = height < 60 ? 25 : brief ? 30 : 34;
        hifi::screenText(g, summary,
            {left, subtitleY, width-left-20, height-subtitleY-4}, brief ? 14.f : 13.f, selected ? hifi::accent : hifi::muted,
            juce::Justification::centredLeft, height < 60 || (brief && width >= 510) ? 1 : 2);
    }
    juce::String rowPurpose(const Choice& choice) const
    {
        if (filteredGroup == Group::starter)
            if (const auto* starterPurpose = starterCopy(choice).purpose) return juce::String::fromUTF8(starterPurpose);
        return choice.purpose.isNotEmpty() ? choice.purpose : metadata(choice);
    }
    static juce::String metadata(const Choice& choice)
    {
        return choice.credit.isNotEmpty() ? choice.credit
            : choice.builtin.isNotEmpty() ? juce::String::fromUTF8("内置 · YourRack")
            : choice.plugin.pluginFormatName + juce::String::fromUTF8(" · ") + (choice.plugin.manufacturerName.isEmpty()
                ? juce::String::fromUTF8("厂商未提供") : choice.plugin.manufacturerName);
    }
    // Static artwork is rendered once per size and blitted; the cabinet behind repaints often.
    struct ImageCache { juce::Image image; int width = 0, height = 0; float scale = 0; };
    template <typename Render>
    static const juce::Image& cached(ImageCache& cache, int width, int height, float scale, Render&& render)
    {
        if (!cache.image.isValid() || cache.width != width || cache.height != height || cache.scale != scale)
        {
            cache.image = juce::Image(juce::Image::ARGB, juce::jmax(1, juce::roundToInt(float(width) * scale)),
                                      juce::jmax(1, juce::roundToInt(float(height) * scale)), true);
            juce::Graphics ig(cache.image); ig.addTransform(juce::AffineTransform::scale(scale));
            render(ig); cache.width = width; cache.height = height; cache.scale = scale;
        }
        return cache.image;
    }
    static float cacheScale(juce::Graphics& g)
    { return juce::jlimit(2.0f, 4.0f, g.getInternalContext().getPhysicalPixelScaleFactor()); }
    static void engrave(juce::Graphics& g, const juce::String& text, juce::Rectangle<int> box, float size, juce::Colour colour)
    {
        g.setFont(juce::Font(juce::FontOptions(size)));
        g.setColour(juce::Colours::white.withAlpha(.34f)); g.drawText(text, box.translated(0, 1), juce::Justification::centredLeft, true);
        g.setColour(colour); g.drawText(text, box, juce::Justification::centredLeft, true);
    }
    // A machined recess in the bay: the upper lip shades the floor, the lower lip catches room light.
    static void paintTray(juce::Graphics& g, juce::Rectangle<float> r)
    {
        g.setColour(juce::Colour(0xff2a2d2f)); g.fillRoundedRectangle(r.translated(0, 1), 4);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff060707), 0, r.getY(), juce::Colour(0xff0d0e0e), 0, r.getBottom(), false));
        g.fillRoundedRectangle(r, 4);
        juce::Graphics::ScopedSaveState saved(g); g.reduceClipRegion(r.toNearestInt());
        g.setGradientFill(juce::ColourGradient(juce::Colours::black.withAlpha(.75f), 0, r.getY(),
            juce::Colours::transparentBlack, 0, r.getY() + 12, false)); g.fillRect(r.withHeight(12));
        g.setColour(juce::Colours::black.withAlpha(.5f)); g.fillRect(r.getX(), r.getY(), 1.5f, r.getHeight());
        g.setColour(juce::Colours::white.withAlpha(.04f)); g.fillRect(r.getRight() - 1, r.getY(), 1.0f, r.getHeight());
    }
    void paintCabinet(juce::Graphics& g, juce::Rectangle<int> shell) const
    {
        const bool wide = shortCabinet();
        hifi::machineShell(g, shell, hifi::MachineFinish::pewter, shallowCabinet() ? 58.f : wide ? 66.f : float(plateHeight));
        if (firstEffects || replacing())
        {
            const auto caption = replacing() ? juce::String::fromUTF8("更换 ") + suggestedDestination : juce::String::fromUTF8("常用效果");
            engrave(g, caption, wide ? shortHeading() : face.withTrimmedLeft(26).withTrimmedRight(188).withTrimmedTop(13).withHeight(27), 19, juce::Colour(0xff26251f));
            const auto context = offersDirectApply() ? juce::String::fromUTF8("选择后应用，等待新效果就绪")
                : replacing() ? detail : juce::String::fromUTF8("添加到 ") + suggestedDestination;
            engrave(g, context, wide ? shortDetail() : face.withTrimmedLeft(26).withTrimmedRight(26).withTrimmedTop(46).withHeight(21),
                replacing() ? 13.f : 11.f, replacing() ? juce::Colour(0xff67380f) : juce::Colour(0xff4b4840));
        }
        else
        {
            engrave(g, title, wide ? shortHeading() : face.withTrimmedLeft(26).withTrimmedTop(20).withHeight(26)
                .withTrimmedRight(suggestedDestination.isNotEmpty() ? 188 : 26), 19, juce::Colour(0xff26251f));
            engrave(g, detail, wide ? shortDetail() : face.withTrimmedLeft(26).withTrimmedTop(51).withHeight(20).withTrimmedRight(26), 11, juce::Colour(0xff4b4840));
        }
        engrave(g, juce::String::fromUTF8("搜索"), {search.getX()-(wide ? 42 : 54), search.getY(), wide ? 36 : 46, 34}, 13, juce::Colour(0xff303630));
        hifi::lacquerGlass(g, search.getBounds().expanded(3).toFloat(), 4.0f);
        paintTray(g, trayBounds.toFloat());
        if (!firstEffects && !fileList && trayBounds.getHeight() >= 112)
        {
            // Leave a glimpse of the same cabinet behind short result sets.
            // Keep the light sources low so empty-state text stays legible.
            const float zoom = juce::jmax(trayBounds.getWidth() / 1190.f, trayBounds.getHeight() / 840.f);
            hifi::smokedInterior(g, trayBounds, {790.f, 585.f}, zoom, .81f);
        }
        if (joinedDetails())
            hifi::lacquerGlass(g, detailsScreen().toFloat(), 3.0f);
        else if (!firstEffects)
        {
            hifi::lacquerGlass(g, purpose.getBounds().toFloat(), 3.0f);
            hifi::lacquerGlass(g, selectionWindow().toFloat(), 3.0f);
        }
    }
    // One glass slot per row; the left groove carries the selection tab and implies nothing else.
    const juce::Image& rowSlot(int width, int height, float scale)
    {
        return cached(rowCache, width, height, scale, [width, height](juce::Graphics& ig)
        {
            ig.setColour(juce::Colours::black.withAlpha(.6f)); ig.fillRoundedRectangle(3.0f, 11.0f, 5.0f, float(height-22), 1.5f);
            ig.setColour(juce::Colours::white.withAlpha(.07f)); ig.fillRect(3.5f, float(height-11), 4.0f, 1.0f);
            hifi::lacquerGlass(ig, {10.0f, 3.0f, float(width-16), float(height-6)}, 3.0f);
        });
    }
    // The rack ears sit outside the layout face so they never cover the existing control bounds.
    static constexpr int shellBleed = 16, plateHeight = 124, rowHeight = 68;
    juce::Rectangle<int> shellBounds() const { return face.expanded(shellBleed, 0); }
    int shortActionWidth() const { return juce::jlimit(252, 326, face.getWidth() - 348); }
    bool shortCabinet() const noexcept { return getWidth() >= 640 && getHeight() < 540; }
    bool shallowCabinet() const noexcept { return shortCabinet() && getHeight() < 300; }
    juce::Rectangle<int> shortHeading() const { return {face.getX()+26, face.getY()+(shallowCabinet() ? 3 : 7), search.getX()-face.getX()-74, 26}; }
    juce::Rectangle<int> shortDetail() const { return shortHeading().translated(0, shallowCabinet() ? 24 : 26).withHeight(21); }
    juce::Rectangle<int> detailsScreen() const { return selectionWindow().withHeight(67).withY(face.getBottom()-121); }
    int countWidth() const
    {
        return joinedDetails() && !topic && !visible.empty() && !selectedChoice() && face.getWidth() >= 540 ? 100 : 0;
    }
    bool joinedDetails() const { return !firstEffects && !shortCabinet() && !fileList && !headphonePhase.getParentComponent(); }
    juce::Rectangle<int> selectionWindow() const
    {
        if (joinedDetails()) return {face.getX()+26, face.getBottom()-119, face.getWidth()-52, 22};
        if (shortCabinet()) return {face.getX()+26, face.getBottom()-80, face.getWidth()-52-shortActionWidth()-16, 23};
        return {face.getX()+26, face.getBottom()-75, face.getWidth()-52, 22};
    }
    hifi::LookAndFeel theme;
    juce::String title, detail, suggestedDestination, parkedSearch;
    const std::vector<Choice> choices;
    // The catalogue has a separate sort order. Keep the physical keys
    // in rack order on every visit, even when a provider is unavailable.
    const std::vector<size_t> starterRows = [this]
    {
        std::vector<size_t> rows;
        for (const auto& effect : starterEffects)
        {
            const auto item = std::find_if(choices.begin(), choices.end(), [&](const auto& c)
            { return c.group != Group::none && c.builtin == effect.id; });
            if (item != choices.end()) rows.push_back(size_t(item - choices.begin()));
        }
        return rows;
    }();
    const bool hasStarterChoices = !starterRows.empty();
    const bool hasListeningPair = std::any_of(choices.begin(), choices.end(), [](const auto& c) { return c.builtin == "intuitive-tone"; })
        && std::any_of(choices.begin(), choices.end(), [](const auto& c) { return c.builtin == "intuitive-voicing"; });
    const ListeningTopic* topic = nullptr;
    std::array<juce::TextButton, 3> hearingKeys;
    juce::String broaderQuery, refinedQuery;
    Plate plate{*this};
    hifi::LibraryLamp groupLamp;
    std::array<hifi::LibraryKey, 8> groups;
    juce::ComboBox headphonePhase;
    juce::ComboBox eqPhase;
    juce::String selectedEq, eqPhaseQuery;
    double eqProcessingRate = 0;
    double headphoneProcessingRate = 0;
    juce::String headphonePreviewKey, headphonePreviewCaption;
    std::shared_ptr<std::atomic<bool>> headphonePreview;
    std::shared_ptr<std::atomic<bool>> pluginLookup;
    std::function<void(LocalPluginFiles)> localFilesReady;
    bool fileList = false, offersLocalFiles = false;
    juce::TextButton clearSearch{juce::String::fromUTF8("清空")}, browseAll{juce::String::fromUTF8("浏览全部效果 ›")};
    std::array<double, size_t(Group::starter) + 1> scrollRows{};
    bool automaticSearchSelection = false, rebuildingList = false;
    Suggestion suggestion = Suggestion::add;
    bool firstEffects = false, searching = false, searchFromStarters = false;
    Group browsingGroup = Group::all, filteredGroup = Group::all;
    std::vector<size_t> visible;
    std::vector<SearchEntry> searchIndex;
    std::vector<ListeningControlMatch> controlHints;
    size_t firstPointerChoice = size_t(-1);
    int firstPointerSource = -1;
    unsigned firstPointerPress = 0;
    juce::Rectangle<int> face, trayBounds;
    ImageCache faceCache, rowCache;
};
}
