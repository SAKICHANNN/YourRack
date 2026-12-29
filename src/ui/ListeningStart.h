#pragma once
#include "HifiLookAndFeel.h"
#include "IntuitiveDirections.h"
#include "ListeningControlSearch.h"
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
    enum class Destination { live, newDraft, savedVoicing };
    explicit ListeningStart(Submit action, Destination destination = Destination::live)
        : submit(std::move(action)), revisit(destination == Destination::savedVoicing)
    {
        setComponentID("listening-start");
        setTitle(u("按听感找推子"));
        setOpaque(true);
        field.setComponentID("listening-start-query");
        field.setTitle(u("输入听感，例如低音轰头"));
        field.setInputRestrictions(80);
        field.setFont(juce::Font(juce::FontOptions(16.f)));
        field.setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
        field.setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
        field.setColour(juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
        field.onTextChange = [this] { refresh(); };
        field.onEscapeKey = [this] { cancelOrClear(); };
        field.onReturnKey = [this]
        {
            if (rows.empty()) return;
            if (list.getSelectedRow() < 0) list.selectRow(0);
            list.grabKeyboardFocus();
        };
        field.addKeyListener(this);
        addAndMakeVisible(field);
        list.setComponentID("listening-start-results");
        list.setTitle(u("选择听感，查看调节方向"));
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
        setup(cancel, "listening-start-cancel", "取消");
        const bool draft = destination == Destination::newDraft;
        setup(add, "listening-start-add", revisit ? "定位推子" : draft ? "+ 添加到草稿" : "+ 添加直觉调音");
        add.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff674930));
        add.setTooltip(u(revisit ? "打开已有的直觉调音，保留当前设置。不会启动播放或切换设备。"
            : draft ? "打开草稿中的直觉调音，定位到所选推子。不会启动播放或切换设备。"
                               : "接入直觉调音并定位到所选推子。推子由你手动调节。"));
        clear.onClick = [this] { clearField(); };
        cancel.onClick = [this] { dismiss(); };
        add.onClick = [this] { confirm(); };
        setSize(446, 350);
        refresh();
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

    void resized() override
    {
        field.setBounds(14, 10, getWidth() - 96, 30);
        clear.setBounds(getWidth() - 74, 8, 66, 32);
        list.setBounds(6, 52, getWidth() - 12, rowHeight * 6);
        cancel.setBounds(6, getHeight() - 46, 104, 40);
        add.setBounds(getWidth() - 209, cancel.getY(), 203, 40);
    }

    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base);
        hifi::lacquerGlass(g, {4.f, 4.f, float(getWidth() - 8), 42.f}, 5.f);
        if (field.getText().isEmpty())
            hifi::screenLabel(g, u("搜听感，如「低音」或「声场太窄」"),
                field.getBounds().withTrimmedLeft(8), 14, hifi::muted);
        if (rows.empty())
            hifi::screenLabel(g, u("没有匹配的推子，试试「人声」或「低音」"),
                list.getBounds().reduced(12), 14, hifi::muted);
        if (rows.size() == 1)
            paintDirectionGuide(g, rows.front(), list.getBounds().withTrimmedTop(list.getRowHeight() + 6));
        auto strip = juce::Rectangle<int>{6, list.getBottom() + 6, getWidth() - 12, 34};
        hifi::lacquerGlass(g, strip.toFloat(), 4.f);
        const auto* row = selection();
        const auto note = row ? (rows.size() > 3 ? row->detail : u(revisit
                ? "保留原有调音，打开后手动调节" : "推子从 0 开始，添加后手动调节"))
                              : rows.empty() ? u("清空搜索可返回常用听感") : u("选择听感，查看对应推子");
        hifi::screenLabel(g, note, strip.reduced(10, 0), 13.f, row ? hifi::ink : hifi::muted);
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key != juce::KeyPress::escapeKey) return false;
        cancelOrClear();
        return true;
    }

private:
    struct Row { juce::String name, detail; Option target; };
    static juce::String u(const char* s) { return juce::String::fromUTF8(s); }
    static constexpr int rowHeight = 34;
    std::vector<Row> rows;
    Submit submit;
    const bool revisit;
    juce::String filtered;
    bool done = false;
    juce::TextEditor field;
    juce::TextButton clear, cancel, add;
    juce::ListBox list;

    void clearField()
    {
        field.setText({}, false);
        refresh();
        if (field.isShowing()) field.grabKeyboardFocus();
    }
    void cancelOrClear() { if (field.getText().isNotEmpty()) clearField(); else dismiss(); }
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
        if (!findParentComponentOfClass<juce::CallOutBox>()) return;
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
    void refresh()
    {
        list.deselectAllRows();
        rows.clear();
        filtered = field.getText().trim();
        clear.setVisible(field.getText().isNotEmpty());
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
            const auto matches = matchListeningControls("intuitive-voicing", words);
            for (const auto& target : matches.options)
                rows.push_back({target.label, u("定位到所选推子，手动调节"), target});
        }
        // Keep the input caret and Add key stationary while narrowing the
        // results. Use the freed rows for the same cues as the real fader.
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
        const int count = int(rows.size());
        if (!count) return false;
        const int index = list.getSelectedRow();
        const bool down = key == juce::KeyPress::downKey;
        list.selectRow(index < 0 ? (down ? 0 : count - 1) : juce::jlimit(0, count - 1, index + (down ? 1 : -1)));
        return true;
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
        const auto* row = selection();
        add.setEnabled(row != nullptr);
        add.setDescription(row ? getNameForRow(list.getSelectedRow()) : juce::String());
        repaint(0, list.getBottom(), getWidth(), 46);
    }
    static void paintDirectionGuide(juce::Graphics& g, const Row& row, juce::Rectangle<int> area)
    {
        const auto& cue = voicing::directionFor(row.target.id.toStdString());
        const auto* request = listeningRequest(row.target.request);
        hifi::lacquerGlass(g, area.toFloat(), 4.f);
        area = area.reduced(12, 6);
        const int half = area.getHeight() / 2;
        const auto line = [&](bool up, juce::Rectangle<int> bounds)
        {
            const bool match = request && request->raise == up;
            const auto colour = juce::Colour(up ? 0xffffcf8d : 0xff98d0d9);
            hifi::screenText(g, u(up ? "↑   上推" : "↓   下拉"), bounds.removeFromLeft(92), 14.f, colour);
            if (match) hifi::screenText(g, u("建议方向"), bounds.removeFromRight(78), 12.f, colour, juce::Justification::centredRight);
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
        if (height > rowHeight * 3 / 2)
        {
            auto caption = text.withSizeKeepingCentre(text.getWidth(), 56);
            text = caption.removeFromTop(26);
            hifi::screenLabel(g, row.detail, caption, 13.f, hifi::muted);
        }
        if (row.target.request.isNotEmpty())
            hifi::screenText(g, row.target.label, text.removeFromRight(166), 14.f,
                selected ? hifi::ink : hifi::copper, juce::Justification::centredRight);
        hifi::screenLabel(g, row.name, text, 15.f, selected ? hifi::accent : hifi::ink);
    }
};
}
