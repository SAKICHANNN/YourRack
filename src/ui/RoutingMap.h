#pragma once
#include "HifiLookAndFeel.h"
#include "transport/WorkerControl.h"
#include "transport/PreparedTopology.h"
#include <cmath>

namespace aura
{
// The backplane owns no routing commands. Cable identities come only from the prepared worker.
class RoutingMap final : public juce::Component, public juce::TooltipClient
{
public:
    static constexpr int rowHeight = 180, rowTop = 76, gutter = 44;
    struct Socket
    {
        juce::String machine, name;
        bool output = false;
        int channel = 0, port = 0;
        juce::Point<float> point;
        bool visible = true;
    };
    RoutingMap() { setInterceptsMouseClicks(false, true); setComponentID("confirmed-cabinet-backplane"); }
    void setTopology(const topology::Snapshot& value) { wiring = value; repaint(); }
    void setCompact(bool value) { compact = value; setCabinetWidth(getWidth()); }
    int rowStart() const noexcept { return compact ? 10 : rowTop; }
    void update(const control::Snapshot& value, bool available, bool topologyConfirmed)
    {
        const bool valid = !control::validateSnapshot(value);
        current = available && valid; confirmed = topologyConfirmed && current;
        if (valid) state = value;
        setCabinetWidth(getWidth()); repaint();
    }
    void setCabinetWidth(int width)
    { setSize(width, state.revision ? rowStart() + int(state.laneCount) * rowHeight + 4 : 180); }
    juce::String getTooltip() override
    {
        if (!confirmed) return juce::String::fromUTF8("声路未确认；参数控制使用独立的 worker 确认状态。这里不会推测默认接线。");
        juce::String text = juce::String::fromUTF8("处理器已准备的实际 L/R 配线；线缆只读。机位顺序不代表处理顺序。边缘箭头通向滚动范围外的机器。\n");
        const auto caption = [&](const juce::String& id)
        {
            if (id == "INPUT") return juce::String::fromUTF8("输入");
            if (id == "MIX") return juce::String::fromUTF8("总混音器");
            if (id == "OUTPUT") return juce::String::fromUTF8("监听端");
            for (const auto& endpoint : wiring.endpoints) if (endpoint.id == id)
                return (endpoint.lane == -1 ? juce::String("MASTER") : juce::String(endpoint.lane + 1).paddedLeft('0', 2))
                    + (endpoint.slot < 0 ? juce::String::fromUTF8(" 混音器") : " / " + juce::String(endpoint.slot + 1).paddedLeft('0', 2) + " " + endpoint.displayName);
            return juce::String();
        };
        for (const auto& edge : wiring.connections)
            text += caption(edge.source) + (edge.sourceChannel ? " R" : " L") + " → " + caption(edge.destination)
                + " / " + juce::String(edge.inputPort + 1) + (edge.destinationChannel ? " R\n" : " L\n");
        return text;
    }
    juce::Point<float> fixedSocket(bool input, bool output, int channel, int port = 0) const
    {
        if (compact)
            return input ? juce::Point<float>{float(channel ? 31 : 15), 42.f}
                : juce::Point<float>{float(getWidth() - (channel ? 15 : 31)), float(output ? 174 : 24 + port * 18)};
        if (input) return {22.f, float(37 + channel * 16)};
        return {float(output ? getWidth() - 63 : getWidth() - 319 + port * 27), float(37 + channel * 16)};
    }
    void paint(juce::Graphics& g) override
    {
        hifi::rackFace(g, getLocalBounds().reduced(1), hifi::RackRole::backplane);
        if (!compact) hifi::label(g, juce::String::fromUTF8(confirmed ? (wiring.explicitRouting ? "手动接线 · 左右声道独立" : "自动接线 · 左右声道独立")
            : current ? "控制已确认 · 声路未确认" : state.revision ? "上次机位 · 当前未确认" : "等待处理器"),
            {63, 5, getWidth() - 440, 20}, 11, confirmed ? hifi::accent : hifi::muted);
        if (!state.revision)
        {
            hifi::inset(g, {44, 55, getWidth() - 88, 85});
            hifi::label(g, juce::String::fromUTF8("启动系统处理后，这里显示实际机器与混音控制。"), {62, 69, getWidth() - 124, 30}, 16, hifi::ink);
            return;
        }
        if (!confirmed) return;
        if (compact)
        {
            hifi::label(g, "INPUT", {5, 15, 35, 12}, 8, hifi::accent);
            hifi::label(g, "L    R", {10, 27, 27, 8}, 7, hifi::muted);
            hifi::controlFascia(g, {getWidth() - 42, 2, 39, 180}, false);
            hifi::label(g, "MIX", {getWidth() - 39, 2, 34, 10}, 7, hifi::accent);
            for (int port = 0; port < 8; ++port)
                hifi::label(g, juce::String(port + 1), {getWidth() - 43, 20 + port * 18, 7, 9}, 7, hifi::muted);
            hifi::label(g, "OUT", {getWidth() - 39, 160, 34, 8}, 7, hifi::accent);
            return;
        }
        hifi::label(g, "INPUT", {7, 14, 51, 15}, 9, hifi::accent);
        hifi::controlFascia(g, {getWidth() - 342, 5, 304, 61}, false);
        hifi::label(g, "MIX / 8 STEREO INPUTS", {getWidth() - 332, 8, 238, 16}, 9, hifi::accent);
        hifi::label(g, "OUT", {getWidth() - 78, 13, 36, 14}, 8, hifi::muted);
        for (int port = 0; port < 8; ++port)
            hifi::label(g, juce::String(port + 1), {getWidth() - 326 + port * 27, 22, 14, 8}, 7, hifi::muted);
        hifi::label(g, juce::String(int(wiring.connections.size())) + juce::String::fromUTF8(" 根线缆 · 滚动查看机器"),
                    {64, 57, getWidth() - 420, 17}, 10, hifi::muted);
    }
    // Points outside a viewport are projected to its edge, with a continuation marker,
    // not a fabricated socket. Offscreen-to-offscreen cables appear when either machine is revealed.
    void paintConnections(juce::Graphics& g, const std::vector<Socket>& sockets, int width) const
    {
        if (!confirmed) return;
        const auto find = [&](const juce::String& id, bool output, int channel, int port) -> const Socket*
        { for (const auto& socket : sockets) if (socket.machine == id && socket.output == output
            && socket.channel == channel && socket.port == port) return &socket; return nullptr; };
        for (const auto& edge : wiring.connections)
        {
            const auto* from = find(edge.source, true, edge.sourceChannel, 0);
            const auto* to = find(edge.destination, false, edge.destinationChannel, edge.inputPort);
            if (!from || !to || (!from->visible && !to->visible)) continue;
            juce::Path lead; lead.startNewSubPath(from->point);
            if (std::abs(from->point.y - to->point.y) < 25 && from->point.getDistanceFrom(to->point) < 220)
                lead.cubicTo(from->point.x, from->point.y + 12, to->point.x, to->point.y + 12, to->point.x, to->point.y);
            else
            {
                const float rail = float(width - 74 + edge.sourceChannel * 4);
                lead.lineTo(from->point.x, from->point.y + 8); lead.lineTo(rail, from->point.y + 8);
                lead.lineTo(rail, to->point.y + 8); lead.lineTo(to->point.x, to->point.y + 8); lead.lineTo(to->point);
                lead = lead.createPathWithRoundedCorners(6);
            }
            hifi::patchCable(g, lead, 3.5f);
            g.setColour(juce::Colour(edge.sourceChannel ? 0xff9a6f72 : 0xffc7b99a).withAlpha(.65f));
            g.strokePath(lead, juce::PathStrokeType(.8f));
            for (const auto* end : {from, to}) if (!end->visible)
            {
                juce::Path arrow; arrow.addTriangle(end->point.x - 4, end->point.y + 3, end->point.x + 4, end->point.y + 3,
                    end->point.x, end->point.y - 3); g.fillPath(arrow);
            }
        }
        for (const auto& socket : sockets) if (socket.visible)
        {
            int count = 0;
            for (const auto& edge : wiring.connections)
                count += socket.output ? edge.source == socket.machine && edge.sourceChannel == socket.channel
                    : edge.destination == socket.machine && edge.destinationChannel == socket.channel && edge.inputPort == socket.port;
            juce::Rectangle<float> mult;
            bool horizontal = false;
            if (socket.output && count > 1)
            {
                const auto* twin = find(socket.machine, true, 1 - socket.channel, 0);
                horizontal = twin && std::abs(twin->point.y - socket.point.y) < 8;
                mult = horizontal ? juce::Rectangle<float>(socket.point.x - 7, socket.point.y - 7, 14, 27)
                    : juce::Rectangle<float>(socket.point.x - 7, socket.point.y - 7, 28, 14);
                g.setGradientFill(juce::ColourGradient(juce::Colour(0xff858884), mult.getX(), mult.getY(),
                    juce::Colour(0xff232729), mult.getRight(), mult.getBottom(), false));
                g.fillRoundedRectangle(mult, 2);
                g.setColour(juce::Colour(0xff9b9c91)); g.drawRoundedRectangle(mult, 2, .7f);
            }
            hifi::audioJack(g, socket.point, 5.5f, count != 0);
            g.setColour(juce::Colour(socket.channel ? 0xff9a6f72 : 0xffc7b99a));
            g.drawEllipse(socket.point.x - 6, socket.point.y - 6, 12, 12, 1);
            if (!mult.isEmpty())
            {
                g.setColour(hifi::copper); g.setFont(juce::Font(juce::FontOptions(count > 9 ? 6.f : 8.f)));
                hifi::glowText(g, juce::String::fromUTF8("×") + juce::String(count),
                    horizontal ? juce::Rectangle<int>(int(mult.getX()), int(socket.point.y + 8), 14, 10)
                        : juce::Rectangle<int>(int(socket.point.x + 7), int(mult.getY() + 2), 14, 10), g.getCurrentFont(), hifi::copper, juce::Justification::centred);
            }
        }
    }
private:
    control::Snapshot state{};
    topology::Snapshot wiring;
    bool current = false, confirmed = false, compact = false;
};
}
