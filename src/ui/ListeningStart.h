#pragma once
#include "BrowseList.h"
#include "HifiLookAndFeel.h"
#include "IntuitiveDirections.h"
#include "ListeningControlSearch.h"
#include "StarterEffects.h"
#include "StarterEffectSymbol.h"
#include <functional>

namespace aura
{
// Search a fresh or empty rack, or revisit its single saved voicing. Rows
// only preview a destination. The separate action key confirms the choice.
class ListeningStart final : public juce::Component, private juce::ListBoxModel, private juce::KeyListener
{
public:
    using Option = ListeningControlMatch::Option;
    using Submit = std::function<void(const Option&)>;
    enum class Destination { live, newDraft, savedVoicing, emptyRack };
    // In a chooser, share the field with the common effects. Typing never
    // replaces the modal owner or accepts the selected listening direction.
    using ShowResults = std::function<void(bool)>;
    // Add choosers and a verified empty rack can create an effect. Populated racks use Find.
    using AddEffect = std::function<void(const StarterEffect&)>;
    explicit ListeningStart(Submit action, Destination destination = Destination::live, ShowResults inlineResults = {},
                            AddEffect machine = {}, std::function<void(const juce::String&)> catalogue = {},
                            juce::String previous = {})
        : submit(std::move(action)), showResults(std::move(inlineResults)), addEffect(std::move(machine)),
          draft(destination == Destination::newDraft || destination == Destination::emptyRack),
          revisit(destination == Destination::savedVoicing), onRack(destination == Destination::emptyRack),
          after(std::move(previous))
    {
        setComponentID("listening-start");
        setTitle(u(addEffect ? "查找效果或听感" : "按听感找推子"));
        setOpaque(true);
        field.setComponentID("listening-start-query");
        field.setTitle(u(addEffect ? "搜索效果或听感，如 EQ、低音轰头" : "输入听感，例如低音轰头"));
        field.setInputRestrictions(80);
        field.setFont(juce::Font(juce::FontOptions(16.f)));
        field.setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
        field.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
        field.setColour(juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
        field.onTextChange = [this] { refresh(); };
        field.onEscapeKey = [this] { cancelOrClear(); };
        field.onReturnKey = [this]
        {
            if (showResults && !browsing) { showExamples(); return; }
            if (rows.empty())
            {
                if (catalogueOnly && all.isShowing() && field.getText().trim() == filtered) all.grabKeyboardFocus();
                return;
            }
            if (list.getSelectedRow() < 0) list.selectRow(0);
            list.grabKeyboardFocus();
        };
        field.addKeyListener(this);
        addAndMakeVisible(field);
        list.setComponentID("listening-start-results");
        list.setTitle(u(addEffect ? "选择效果或听感" : "选择听感，查看调节方向"));
        list.setColour(juce::ListBox::backgroundColourId, juce::Colours::transparentBlack);
        list.setMouseCursor(juce::MouseCursor::PointingHandCursor);
        list.setRowHeight(rowHeight);
        list.setMultipleSelectionEnabled(false);
        list.setModel(this);
        addAndMakeVisible(list);
        const auto setup = [this](juce::TextButton& b, const char* id, const char* text)
        {
            b.setComponentID(id);
            b.setButtonText(u(text));
            b.setTitle(b.getButtonText());
            b.setWantsKeyboardFocus(true);
            b.setMouseCursor(juce::MouseCursor::PointingHandCursor);
            addAndMakeVisible(b);
        };
        setup(clear, "listening-start-clear", "清空");
        setup(cancel, "listening-start-cancel", showResults ? "‹ 常用效果" : "取消");
        setup(add, "listening-start-add", revisit ? "定位推子" : draft ? "+ 添加到草稿" : "+ 添加直觉调音");
        add.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff674930));
        add.setTooltip(u(revisit ? "打开已有的直觉调音，保留当前设置。不会启动播放或切换设备。"
            : draft ? "打开草稿中的直觉调音，定位到所选推子。不会启动播放或切换设备。"
                               : "接入直觉调音并定位到所选推子。推子由你手动调节。"));
        clear.onClick = [this] { clearField(); };
        cancel.onClick = [this] { if (showResults) clearField(); else dismiss(); };
        add.onClick = [this] { confirm(); };
        faderCaption = add.getButtonText();
        faderTip = add.getTooltip();
        if (catalogue && showResults)
        {
            setup(all, "listening-search-library", "全部效果和插件  ›");
            all.setExplicitFocusOrder(3);
            all.onClick = [this, open = std::move(catalogue)]
            {
                if (browsing && !done && all.isShowing() && field.getText().trim() == filtered && validEffectFilter(filtered))
                    open(filtered);
            };
            all.setVisible(false);
        }
        if (onRack && showResults)
        {
            rackExamples = std::make_unique<juce::TextButton>();
            setup(*rackExamples, "listening-start-examples", "听感示例");
            rackExamples->onClick = [this] { showExamples(); };
        }
        if (showResults)
        {
            setExplicitFocusOrder(1);
            setFocusContainerType(FocusContainerType::keyboardFocusContainer);
            field.setExplicitFocusOrder(1);
            list.setExplicitFocusOrder(2);
            add.setExplicitFocusOrder(3);
            cancel.setExplicitFocusOrder(4);
            clear.setExplicitFocusOrder(5);
            clear.setVisible(false); list.setVisible(false); add.setVisible(false); cancel.setVisible(false);
        }
        else
        {
            setSize(446, 350);
            refresh();
        }
    }

    ~ListeningStart() override { field.removeKeyListener(this); list.setModel(nullptr); }

    static bool launch(juce::Component& host, juce::Component& anchor, Submit action,
                       Destination destination = Destination::live)
    {
        if (host.getWidth() < 500 || host.getHeight() < 400 || !anchor.isShowing()) return false;
        auto panel = std::make_unique<ListeningStart>(std::move(action), destination);
        auto& query = panel->field;
        auto& box = juce::CallOutBox::launchAsynchronously(std::move(panel),
            host.getLocalArea(&anchor, anchor.getLocalBounds()), &host);
        box.setDismissalMouseClicksAreAlwaysConsumed(true);
        query.grabKeyboardFocus();
        return true;
    }

    void focusQuery()
    {
        if (field.isShowing()) field.grabKeyboardFocus();
    }
    void showExamples()
    {
        if (showResults && !browsing) refresh(true);
        focusQuery();
    }
    bool viewingResults() const noexcept { return browsing; }
    void setRackRoute(juce::String source, juce::String destination)
    {
        if (!onRack || (source == after && destination == destinationName)) return;
        after = std::move(source);
        destinationName = std::move(destination);
        if (browsing) repaint(list.getBounds());
    }

    // This field can outlive the empty rack. Drop its contents when the
    // destination changes without stealing focus from the new surface.
    void resetRackQuery()
    {
        if (!onRack || (!browsing && field.isEmpty())) return;
        field.setText({}, false);
        refresh();
    }
    std::function<void(bool)> focusEffects;

    void resized() override
    {
        const int inset = showResults ? 40 : 14;
        field.setBounds(inset, 10, getWidth() - inset - (showResults ? 110 : 82), 30);
        clear.setBounds(getWidth() - 74, 8, 66, 32);
        if (rackExamples) rackExamples->setBounds(getWidth() - 98, 9, 90, 32);
        list.setBounds(6, 52, getWidth() - 12, rowHeight * 6);
        cancel.setBounds(6, getHeight() - 46, 104, 40);
        const int width = showResults ? juce::jmin(164, getWidth() - 170) : 203;
        add.setBounds(getWidth() - width - 6, cancel.getY(), width, 40);
        all.setBounds(catalogueOnly ? list.getBounds().withSizeKeepingCentre(278, 46).translated(0, 22)
                                    : cancel.getBounds().withWidth(150));
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base);
        if (g.clipRegionIntersects({0, 0, getWidth(), 50}))
        {
            hifi::lacquerGlass(g, {4.f, 4.f, float(getWidth() - 8), 42.f}, 5.f);
            if (showResults)
            {
                g.setColour(field.hasKeyboardFocus(false) ? hifi::accent : hifi::muted);
                g.drawEllipse(16.f, 16.f, 12.f, 12.f, 1.6f);
                g.drawLine(26.f, 26.f, 32.f, 32.f, 1.8f);
            }
            if (field.isEmpty())
                hifi::screenLabel(g, u(addEffect ? (field.getWidth() < 242 ? "搜效果或听感，如 EQ" : "搜效果或听感，如 EQ、低音轰头")
                    : showResults ? "按听感查找，例如「低音轰头」「人声听不清」" : "搜听感，如「低音」或「声场太窄」"),
                    field.getBounds().withTrimmedLeft(8), 14, hifi::muted);
        }
        if (showResults && !browsing) return;
        if (catalogueOnly)
        {
            const auto screen = list.getBounds().reduced(3, 14);
            hifi::lacquerGlass(g, screen.toFloat(), 5.f);
            hifi::screenText(g, u("未找到匹配的内置效果或听感"), screen.withHeight(32).withY(all.getY() - 46),
                             15.f, hifi::muted, juce::Justification::centred);
            return;
        }
        if (rows.empty())
            hifi::screenLabel(g, u(addEffect ? "试试效果名或听感" : "没有匹配的推子，试试「人声」或「低音」"),
                list.getBounds().reduced(12), 14, hifi::muted);
        if (rows.size() == 1)
        {
            auto guide = list.getBounds().withTrimmedTop(list.getRowHeight() + 6);
            if (rows.front().effect) paintInsertion(g, rows.front(), guide);
            else paintDirectionGuide(g, rows.front(), guide);
        }
        auto strip = juce::Rectangle<int>{6, list.getBottom() + 6, getWidth() - 12, 34};
        if (showResults)
        {
            const int left = (all.isVisible() ? all : cancel).getRight() + 6;
            strip = {left, cancel.getY() + 3, add.getX() - left - 6, 34};
        }
        if (strip.getWidth() < 92 || !g.clipRegionIntersects(strip)) return;
        if (!showResults) hifi::lacquerGlass(g, strip.toFloat(), 4.f);
        const auto* row = selection();
        const auto note = row && row->effect ? juce::String()
            : row ? (rows.size() > 3 ? row->detail : u(revisit
                ? "保留原有调音，打开后手动调节" : "推子从 0 开始，添加后手动调节"))
                              : rows.empty() ? u(showResults ? "" : "清空搜索可返回常用听感") : u(addEffect ? "选择一项，再确认添加" : "选择听感，查看对应推子");
        const auto compact = row ? (revisit ? "保留调音" : "手动调节") : "选择一项";
        hifi::screenLabel(g, strip.getWidth() < 196 && note.isNotEmpty() ? u(compact) : note,
                          strip.reduced(10, 0), 13.f, row ? hifi::ink : hifi::muted);
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (showResults && e.y < 48) focusQuery();
    }
    void focusOfChildComponentChanged(FocusChangeType) override
    {
        if (showResults) repaint(8, 8, 30, 34);
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::escapeKey) return false;
        cancelOrClear();
        return true;
    }

private:
    struct Row { juce::String name, detail; Option target; const StarterEffect* effect = nullptr; };
    static juce::String u(const char* s) { return juce::String::fromUTF8(s); }
    static constexpr int rowHeight = 34;
    std::vector<Row> rows;
    Submit submit;
    ShowResults showResults;
    AddEffect addEffect;
    const bool draft, revisit, onRack;
    juce::String after, destinationName;
    bool browsing = false, catalogueOnly = false;
    const StarterEffect* insertion = nullptr;
    const ListeningRequest* direction = nullptr;
    bool freshLight = false;
    juce::String filtered;
    bool done = false;
    juce::TextEditor field;
    juce::TextButton clear, cancel, add, all;
    std::unique_ptr<juce::TextButton> rackExamples;
    juce::String faderCaption, faderTip;
    BrowseList list;

    void clearField()
    {
        field.setText({}, false);
        refresh();
        if (field.isShowing()) field.grabKeyboardFocus();
    }
    void cancelOrClear()
    {
        if (browsing || !field.isEmpty()) clearField();
        else if (onRack) { if (focusEffects) focusEffects(true); }
        else dismiss();
    }
    void dismiss()
    {
        done = true;
        if (auto* box = findParentComponentOfClass<juce::CallOutBox>()) box->dismiss();
    }
    const Row* selection() const
    {
        const int i = list.getSelectedRow();
        return juce::isPositiveAndBelow(i, int(rows.size())) ? &rows[size_t(i)] : nullptr;
    }
    void confirm()
    {
        const auto* row = selection();
        if (done || !row || !add.isShowing() || !add.isEnabled() || !submit || field.getText().trim() != filtered) return;
        if (!onRack && !findParentComponentOfClass<juce::CallOutBox>()) return;
        if (row->effect)
        {
            // An insertion can retire this strip and its whole query panel.
            const auto action = addEffect;
            if (action) action(*row->effect);
            return;
        }
        if (showResults)
        {
            const auto target = row->target; // A rack insertion can clear the list synchronously.
            const auto action = submit;
            action(target);
            return;
        }
        auto send = [action = submit, destination = row->target] { action(destination); };
        dismiss();
        juce::MessageManager::callAsync(std::move(send));
    }
    void addPhrase(const juce::String& text)
    {
        if (const auto* request = listeningRequest(text))
        {
            auto match = listeningSuggestion("intuitive-voicing", *request);
            if (match.options.size() != 1) return;
            match.options.front().request = listeningPhrase(text);
            rows.push_back({text, u(request->purpose), std::move(match.options.front())});
        }
    }
    bool addMatchingEffects()
    {
        if (!addEffect || filtered.isEmpty()) return false;
        const auto compact = listeningNameKey;
        const auto word = compact(filtered);
        if (word.isEmpty()) return false;
        const auto* named = namedListeningMatch(word);
        // Exact titles, IDs and common spellings win over partial matches.
        // A search is never used as a processor ID, a file or an import.
        const auto match = [&](const auto& bank, bool extended)
        {
            for (const auto& effect : bank)
            {
                const auto name = u(effect.title);
                const auto title = compact(name);
                const auto id = compact(u(effect.id));
                const bool curve = juce::String(effect.id) == "__curve_minimum__";
                const auto alias = compact(u(effect.searchAlias));
                const bool exact = title == word || (!curve && id == word)
                    || (curve && (word == "eq" || word == u("均衡") || word == u("均衡器")
                                 || word == "equalizer" || word == "equaliser" || word == "graphiceq"))
                    || (extended && named == &effect);
                if (!exact && !title.contains(word)
                    && !(word.length() >= 2 && ((!curve && id.contains(word)) || (!extended && alias.contains(word))))) continue;
                if (exact) rows.clear();
                rows.push_back({name, u(effect.purpose), {}, &effect});
                if (exact) return true;
            }
            return false;
        };
        return match(starterEffects, false) || match(namedListeningEffects, true);
    }
    void refresh(bool examples = false)
    {
        list.stopTravel();
        list.deselectAllRows();
        rows.clear();
        filtered = field.getText().trim();
        if (showResults)
        {
            const bool open = examples || !field.isEmpty();
            if (browsing != open)
            {
                browsing = open;
                if (rackExamples) rackExamples->setVisible(!open);
                list.setVisible(open); add.setVisible(open); cancel.setVisible(open);
                showResults(open);
            }
            if (!open)
            {
                clear.setVisible(false);
                all.setVisible(false);
                insertion = nullptr;
                direction = nullptr;
                list.updateContent();
                repaint();
                return;
            }
        }
        clear.setVisible(!field.isEmpty());
        if (filtered.isEmpty())
        {
            for (auto* phrase : {"人声听不清", "低音轰头", "高音刺耳", "声场太窄", "鼓点太软", "乐器分不开"})
                addPhrase(u(phrase));
        }
        else if (const auto* topic = listeningTopic(filtered))
        {
            for (auto* phrase : topic->questions) addPhrase(u(phrase));
        }
        else if (listeningRequest(filtered)) addPhrase(filtered);
        else
        {
            auto words = juce::StringArray::fromTokens(filtered, u(" \t\r\n　 "), {});
            words.removeEmptyStrings();
            if (!addMatchingEffects())
            {
                const auto matches = matchListeningControls("intuitive-voicing", words);
                for (const auto& target : matches.options)
                    rows.push_back({target.label, u("定位到所选推子，手动调节"), target});
            }
        }
        // Keep the input caret and Add key stationary while narrowing the
        // results. Use the freed rows for the same cues as the real fader.
        const bool offerCatalogue = all.onClick && validEffectFilter(filtered);
        const bool outside = offerCatalogue && rows.empty();
        if (catalogueOnly != outside)
        {
            catalogueOnly = outside;
            all.setButtonText(u(outside ? "在全部效果和插件中查找  ›" : "全部效果和插件  ›"));
            all.setTitle(all.getButtonText());
            resized();
        }
        all.setVisible(offerCatalogue);
        cancel.setVisible(!offerCatalogue || catalogueOnly);
        add.setVisible(!catalogueOnly);
        list.setVisible(!catalogueOnly);
        const auto* nextInsert = rows.size() == 1 ? rows.front().effect : nullptr;
        const auto* nextDirection = rows.size() == 1 && rows.front().target.request.isNotEmpty()
            ? listeningRequest(rows.front().target.request) : nullptr;
        if (insertion != nextInsert || direction != nextDirection) freshLight = true;
        insertion = nextInsert;
        direction = nextDirection;
        list.setRowHeight(rowHeight * 6 / juce::jlimit(2, 6, int(rows.size())));
        list.updateContent();
        if (rows.size() == 1) list.selectRow(0);
        if (!rows.empty()) list.scrollToEnsureRowIsOnscreen(0);
        selectedRowsChanged(list.getSelectedRow());
        repaint();
    }
    bool keyPressed(const juce::KeyPress& key, juce::Component*) override
    {
        if (key != juce::KeyPress::downKey && key != juce::KeyPress::upKey) return false;
        if (showResults && !browsing && focusEffects)
        {
            focusEffects(key == juce::KeyPress::downKey);
            return true;
        }
        if (showResults && !browsing) showExamples();
        const int count = int(rows.size());
        if (!count)
        {
            if (!catalogueOnly || !all.isShowing()) return false;
            all.grabKeyboardFocus();
            return true;
        }
        const int index = list.getSelectedRow();
        const bool down = key == juce::KeyPress::downKey;
        list.selectRow(index < 0 ? (down ? 0 : count - 1) : juce::jlimit(0, count - 1, index + (down ? 1 : -1)));
        return true;
    }
    void returnKeyPressed(int i) override
    {
        // Return from the field previews a row. Only a separate activation
        // of the focused result or the visible action can accept it.
        if (showResults && list.hasKeyboardFocus(true) && i == list.getSelectedRow()) confirm();
    }
    int getNumRows() override { return int(rows.size()); }
    juce::String getNameForRow(int i) override
    {
        if (!juce::isPositiveAndBelow(i, getNumRows())) return {};
        const auto& row = rows[size_t(i)];
        return row.name + "  " + (row.target.request.isNotEmpty() ? row.target.label + "  " : juce::String()) + row.detail;
    }
    void selectedRowsChanged(int) override
    {
        list.stopTravel();
        const auto* row = selection();
        const bool effect = row && row->effect;
        const auto caption = effect ? u("+ 添加") + row->name : faderCaption;
        if (caption != add.getButtonText())
        {
            add.setButtonText(caption);
            add.setTitle(caption);
            add.setTooltip(effect ? row->detail : faderTip);
        }
        add.setEnabled(row != nullptr);
        add.setDescription(row ? getNameForRow(list.getSelectedRow()) : juce::String());
        repaint(0, list.getBottom(), getWidth(), 46);
    }
    float lightTravel(juce::Rectangle<int> damage)
    {
        if (std::exchange(freshLight, false))
            if (auto* skin = dynamic_cast<hifi::LookAndFeel*>(&getLookAndFeel()))
                skin->motion.read(*this, false, false, 0.f, true, damage);
        return hifi::controlPose(*this, false, false, 1.f, damage).position;
    }
    void paintInsertion(juce::Graphics& g, const Row& row, juce::Rectangle<int> area)
    {
        if (!g.clipRegionIntersects(area)) return;
        const float travel = lightTravel(area);
        hifi::lacquerGlass(g, area.toFloat(), 4.f);
        area = area.reduced(15, 10);
        hifi::screenLabel(g, u("添加位置"), area.removeFromTop(22), 13.f, hifi::muted);
        const auto from = after.isEmpty() ? u("输入") : after;
        const int x = area.getCentreX();
        const int body = juce::jmin(148, area.getWidth() * 2 / 5);
        const int flank = (area.getWidth() - body) / 2;
        const int terminal = flank - juce::jlimit(28, 52, flank / 3);
        auto end = area.removeFromRight(juce::jmin(terminal, destinationName.isEmpty() ? 100 : 156));
        auto start = area.removeFromLeft(juce::jmin(terminal, after.isEmpty() ? 100 : 156));
        auto socket = juce::Rectangle<int>(x - body / 2, start.getY(), body, start.getHeight()).withSizeKeepingCentre(body, 34);
        hifi::screenText(g, from, start, 15.f, hifi::ink, juce::Justification::centred);
        hifi::screenText(g, destinationName.isEmpty() ? u("输出") : destinationName,
                         end, 15.f, hifi::ink, juce::Justification::centred);
        const auto wire = [&g, y = float(socket.getCentreY())](int l, int r, float phase)
        {
            g.setColour(hifi::copper.withAlpha(.68f));
            g.drawArrow({float(l), y, float(r), y}, 1.4f, 7.f, 6.f);
            if (phase <= 0.f || phase >= 1.f || r <= l) return;
            const float x = float(l) + float(r - l) * phase;
            const float glow = phase * (1.f - phase) * 4.f;
            g.setColour(hifi::copper.withAlpha(.3f * glow));
            g.fillEllipse(x - 5.f, y - 5.f, 10.f, 10.f);
            g.setColour(hifi::ink.withAlpha(glow));
            g.fillEllipse(x - 2.f, y - 2.f, 4.f, 4.f);
        };
        wire(start.getRight(), socket.getX() - 12, 2.f * travel);
        wire(socket.getRight() + 12, end.getX(), 2.f * travel - 1.f);
        g.setColour(hifi::copper.withAlpha(.12f));
        g.fillRoundedRectangle(socket.toFloat(), 4.f);
        g.setColour(hifi::copper.withAlpha(.6f));
        g.drawRoundedRectangle(socket.toFloat(), 4.f, 1.f);
        hifi::screenText(g, row.name, socket, 15.f, hifi::copper, juce::Justification::centred);
    }
    // Demonstrate direction only. The centre mark never moves and this
    // lamp has no connection to the value of the real fader.
    void paintDirectionGuide(juce::Graphics& g, const Row& row, juce::Rectangle<int> area)
    {
        if (!g.clipRegionIntersects(area)) return;
        hifi::lacquerGlass(g, area.toFloat(), 4.f);
        area = area.reduced(12, 6);
        const auto tint = [](bool up) { return juce::Colour(up ? 0xffffcf8d : 0xff98d0d9); };
        if (direction)
        {
            const auto well = area.removeFromLeft(42);
            if (g.clipRegionIntersects(well))
            {
                const float x = float(well.getX() + 15), y = float(well.getCentreY());
                const auto c = tint(direction->raise);
                const auto travel = lightTravel(well);
                const auto sign = direction->raise ? -1.f : 1.f;
                const float tip = y + sign * (16.f + travel * 17.f);
                g.setColour(hifi::muted.withAlpha(.32f));
                for (int i = -4; i <= 4; ++i)
                    g.fillRect(x - 12.f, y + i * 8.f, i ? 4.f : 7.f, 1.f);
                g.setColour(c.withAlpha(.11f));
                g.fillRoundedRectangle(x - 4.f, juce::jmin(tip, y), 8.f, std::abs(tip - y), 3.f);
                g.setColour(c);
                g.drawArrow({x, y, x, tip}, 2.f, 10.f, 7.f);
                g.setColour(hifi::ink);
                g.fillRoundedRectangle(x - 6.f, y - 1.f, 12.f, 2.f, 1.f);
            }
        }
        if (!g.clipRegionIntersects(area)) return;
        const auto& cue = voicing::directionFor(row.target.id.toStdString());
        const int half = area.getHeight() / 2;
        const auto line = [&](bool up, juce::Rectangle<int> bounds)
        {
            const bool match = direction && direction->raise == up;
            const auto colour = tint(up);
            const bool narrow = bounds.getWidth() < 334;
            hifi::screenText(g, u(up ? "↑   上推" : "↓   下拉"), bounds.removeFromLeft(narrow ? 66 : 92), 14.f, colour);
            if (match) hifi::screenText(g, u(narrow ? "建议" : "建议方向"), bounds.removeFromRight(narrow ? 40 : 78),
                                        12.f, colour, juce::Justification::centredRight);
            hifi::screenLabel(g, u(up ? cue.up : cue.down), bounds, 15.f, match ? hifi::ink : hifi::muted);
        };
        line(true, area.removeFromTop(half));
        g.setColour(hifi::muted.withAlpha(.2f)); g.drawHorizontalLine(area.getY(), float(area.getX()), float(area.getRight()));
        line(false, area);
    }
    void paintListBoxItem(int i, juce::Graphics& g, int width, int height, bool selected) override
    {
        if (!juce::isPositiveAndBelow(i, getNumRows())) return;
        const auto& row = rows[size_t(i)];
        auto bounds = juce::Rectangle<int>{0, 0, width, height}.reduced(1);
        if (selected)
        {
            g.setColour(hifi::copper.withAlpha(.16f)); g.fillRoundedRectangle(bounds.toFloat(), 4.f);
            g.setColour(hifi::copper); g.drawRoundedRectangle(bounds.toFloat().reduced(.75f), 4.f, 1.5f);
        }
        else
        {
            g.setColour(hifi::ink.withAlpha(.12f)); g.drawHorizontalLine(height - 1, 4.f, float(width - 4));
        }
        auto text = bounds.reduced(12, 0);
        if (row.effect || direction)
        {
            const bool tall = height > rowHeight * 3 / 2;
            const auto box = text.removeFromLeft(tall ? 76 : 38);
            paintStarterSymbol(g, box.withSizeKeepingCentre(tall ? 56 : 30, tall ? 56 : 30),
                               row.effect ? row.effect->id : "intuitive-voicing", true);
            if (tall)
            {
                auto body = text.withSizeKeepingCentre(text.getWidth(), 60);
                hifi::screenLabel(g, direction ? row.target.label : row.name, body.removeFromTop(28), 17.f, hifi::ink);
                hifi::screenLabel(g, row.detail, body, 14.f, hifi::muted);
            }
            else
            {
                hifi::screenLabel(g, row.name, text.removeFromLeft(juce::jmin(144, text.getWidth() / 2)), 15.f, hifi::ink);
                hifi::screenLabel(g, row.effect ? u(row.effect->shortPurpose) : row.target.label, text, 13.f, hifi::muted);
            }
            return;
        }
        if (height > rowHeight * 3 / 2)
        {
            auto caption = text.withSizeKeepingCentre(text.getWidth(), 56);
            text = caption.removeFromTop(26);
            hifi::screenLabel(g, row.detail, caption, 13.f, hifi::muted);
        }
        if (row.target.request.isNotEmpty())
            hifi::screenText(g, row.target.label, text.removeFromRight(juce::jmin(166, text.getWidth() / 2)), 14.f,
                selected ? hifi::ink : hifi::copper, juce::Justification::centredRight);
        hifi::screenLabel(g, row.name, text, 15.f, selected ? hifi::accent : hifi::ink);
    }
};
}
