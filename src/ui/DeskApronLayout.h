#pragma once
#include "MonoPatchPanel.h"
#include "audio/PatchGraph.h"
#include <algorithm>
#include <unordered_map>

namespace aura
{
// Geometry over real endpoints. Hidden jacks retain their machine, port and
// channel identity; this projection never changes an edge or audio parameter.
struct DeskApronLayout
{
    struct Plate
    {
        juce::String id;
        juce::Rectangle<float> bounds, clip;
        bool heading = true;
        bool inputOnly = false;
        juce::String caption;
        bool operator==(const Plate&) const = default;
    };
    struct Legend
    {
        juce::Rectangle<int> bounds;
        juce::String text;
        bool operator==(const Legend&) const = default;
    };
    struct Disclosure { juce::String id; juce::Rectangle<int> bounds; int ports = 0; };
    struct Result
    {
        std::vector<MonoPatchPanel::Socket> sockets;
        std::vector<Plate> plates;
        std::vector<Legend> legends;
        std::vector<Disclosure> disclosures;
        // Representatives of actual mono edges: a proven normal stereo pair
        // contributes one entry. Both-hidden connections are included.
        std::vector<size_t> hiddenRoutes;
    };
    template<class Endpoint>
    static Result derive(const std::vector<Endpoint>& endpoints,
                         const std::vector<MonoPatchPanel::Cable>& edges,
                         const std::vector<Plate>& placements,
                         juce::Rectangle<float> hiddenDock)
    {
        Result result;
        const auto findPlate = [&](const juce::String& id) -> const Plate*
        { for (const auto& p : placements) if (p.id == id) return &p; return nullptr; };
        struct InputUse
        {
            const MonoPatchPanel::Cable *left = nullptr, *right = nullptr;
            int count = 0, leftCount = 0;
            bool split() const
            { return count && !(count == 2 && left && right && left->source == right->source && left->sourceChannel == 0 && right->sourceChannel == 1); }
        };
        struct EndpointIndex
        {
            size_t firstInput, firstSocket;
            int inputPorts;
            bool hasOutput;
        };
        const auto hash = [](const juce::String& id) { return size_t(id.hashCode64()); };
        std::unordered_map<juce::String, size_t, decltype(hash)> endpointById;
        endpointById.reserve(endpoints.size());
        std::vector<EndpointIndex> indices;
        indices.reserve(endpoints.size());
        size_t inputCount = 0, socketCount = 0;
        for (const auto& endpoint : endpoints)
        {
            endpointById.try_emplace(endpoint.id, indices.size());
            const bool hasOutput = endpoint.kind != PatchGraph::Kind::sink;
            indices.push_back({inputCount, socketCount, endpoint.inputPorts, hasOutput});
            inputCount += size_t(endpoint.inputPorts);
            socketCount += 2 * (size_t(endpoint.inputPorts) + int(hasOutput));
        }
        std::vector<InputUse> inputs(inputCount);
        const auto findEndpoint = [&](const juce::String& id) -> const EndpointIndex*
        {
            const auto found = endpointById.find(id);
            return found == endpointById.end() ? nullptr : &indices[found->second];
        };
        const auto findInput = [&](const MonoPatchPanel::Cable& edge) -> InputUse*
        {
            const auto* endpoint = findEndpoint(edge.destination);
            if (!endpoint || edge.inputPort < 0 || edge.inputPort >= endpoint->inputPorts) return nullptr;
            return &inputs[endpoint->firstInput + size_t(edge.inputPort)];
        };
        for (const auto& edge : edges)
            if (auto* input = findInput(edge))
            {
                ++input->count;
                if (edge.destinationChannel == 0) { input->left = &edge; ++input->leftCount; }
                else input->right = &edge;
            }
        result.sockets.reserve(socketCount);
        const auto cell = [](juce::Point<float> centre)
        { return juce::Rectangle<float>(centre.x - 10.5f, centre.y - 10.f, 21.f, 20.f); };
        for (size_t index = 0; index < endpoints.size(); ++index)
        {
            const auto& endpoint = endpoints[index];
            const auto use = [&](int port) -> const InputUse& { return inputs[indices[index].firstInput + size_t(port)]; };
            const auto* plate = findPlate(endpoint.id);
            const auto bounds = plate ? plate->bounds : hiddenDock;
            const auto clip = plate ? plate->clip : juce::Rectangle<float>();
            const auto marker = clip.isEmpty() ? hiddenDock : clip;
            // Continuations sit below the last hot cell, never on a visible
            // jack belonging to a different actual port.
            const auto hiddenPoint = juce::Point<float>(juce::jlimit(marker.getX()+6.f,marker.getRight()-6.f,bounds.getCentreX()),marker.getBottom()-2.f);
            std::vector<juce::Point<float>> points(size_t(endpoint.inputPorts),hiddenPoint);
            std::vector<std::array<juce::Rectangle<float>,2>> hits(size_t(endpoint.inputPorts));
            std::vector<bool> visible(size_t(endpoint.inputPorts),false);
            if (plate && !bounds.getIntersection(clip).isEmpty())
            {
                result.plates.push_back(*plate);
                if (plate->heading) result.legends.push_back({bounds.getIntersection(clip).withHeight(8.f).toNearestInt(),plate->caption.isEmpty() ? endpoint.name : plate->caption});
                if (endpoint.inputPorts == 1)
                {
                    points[0] = {bounds.getX()+24.f,30.f}; hits[0] = {cell(points[0]),cell(points[0])};
                    const bool split = use(0).split();
                    if (split)
                    { hits[0] = {cell(points[0].translated(-9,0)).withWidth(17.f),cell(points[0].translated(9,0)).withX(points[0].x+1.f).withWidth(17.f)}; }
                    visible[0] = clip.contains(hits[0][0]) && clip.contains(hits[0][1]);
                    if (visible[0]) result.legends.push_back({{int(points[0].x)-11,split ? 8 : 12,23,split ? 7 : 9},"IN"});
                }
                else if (endpoint.inputPorts > 1)
                {
                    std::vector<int> ports; int free = -1;
                    for (int port = 0; port < endpoint.inputPorts; ++port)
                    {
                        if (use(port).count || endpoint.kind == PatchGraph::Kind::processor || plate->inputOnly) ports.push_back(port);
                        else if (free < 0) free = port;
                    }
                    if (free >= 0) ports.push_back(free);
                    const int columns = bounds.getWidth() >= 92.f ? (plate->inputOnly ? 4 : 3) : 2;
                    int needed = 0;
                    for (const int port : ports)
                    {
                        const bool split = use(port).split();
                        if (split && needed % columns == columns-1) ++needed;
                        needed += split ? 2 : 1;
                    }
                    // MASTER needs no OUT cell: all eight normal inputs fit.
                    // Exceptional split contacts still reserve disclosure space.
                    const int capacity = columns * 2 - (plate->inputOnly && needed <= columns*2 ? 0 : 1);
                    int next = 0;
                    for (const int port : ports)
                    {
                        const bool split = use(port).split();
                        if (split && next % columns == columns-1) ++next;
                        if (next + (split ? 2 : 1) > capacity) break;
                        const auto first = juce::Point<float>(bounds.getX()+13.f+float(next%columns)*22.f,next < columns ? 24.f : 46.f);
                        if (split)
                        {
                            const auto second = first.translated(22,0); points[size_t(port)] = first.translated(11,0);
                            hits[size_t(port)] = {cell(first),cell(second)}; next += 2;
                        }
                        else { points[size_t(port)] = first; hits[size_t(port)] = {cell(first),cell(first)}; ++next; }
                        visible[size_t(port)] = clip.contains(hits[size_t(port)][0]) && clip.contains(hits[size_t(port)][1]);
                        if (visible[size_t(port)]) result.legends.push_back({{int(first.x)+5,int(first.y)-5,17,9},
                            endpoint.kind == PatchGraph::Kind::processor ? (port == 0 ? "IN" : "SC") : juce::String(port+1)});
                    }
                    // Unused capacity is not a missing connector. Ordinary
                    // strips already offer the next free jack directly.
                    int hidden = 0;
                    for (const int port : ports) if (port != free && !visible[size_t(port)]) ++hidden;
                    if (hidden)
                    {
                        // Keep the usual lower-right badge when possible. A
                        // clipped strip may have another vacant visible cell.
                        // An input-only plate can also use the usual badge
                        // position for a real jack, so check every candidate.
                        for (int slot = columns * 2 - 1; slot >= columns; --slot)
                        {
                            const auto button = cell({bounds.getX() + 13.f + float(slot % columns) * 22.f, 46.f});
                            if (!clip.contains(button)) continue;
                            bool occupied = false;
                            for (size_t port = 0; port < hits.size(); ++port)
                                if (visible[port] && (button.intersects(hits[port][0]) || button.intersects(hits[port][1])))
                                { occupied = true; break; }
                            if (occupied) continue;
                            result.disclosures.push_back({endpoint.id, button.toNearestInt(), hidden});
                            break;
                        }
                    }
                }
            }
            for (int port = 0; port < endpoint.inputPorts; ++port) for (int channel = 0; channel < 2; ++channel)
            {
                const auto portIndex = size_t(port); auto point = points[portIndex];
                if (!visible[portIndex]) point = hiddenPoint;
                result.sockets.push_back({endpoint.id,endpoint.name,false,channel,port,point,visible[portIndex],hits[portIndex][size_t(channel)]});
            }
            if (endpoint.kind != PatchGraph::Kind::sink)
            {
                auto point = juce::Point<float>(bounds.getRight()-12.f,30.f);
                if (endpoint.kind == PatchGraph::Kind::source) point.x = bounds.getRight()-22.f;
                const auto hit = cell(point); const bool shown = plate && !plate->inputOnly && clip.contains(hit);
                if (!shown) point = hiddenPoint;
                else result.legends.push_back({{int(point.x)-12,12,25,9},"OUT"});
                for (int channel = 0; channel < 2; ++channel) result.sockets.push_back({endpoint.id,endpoint.name,true,channel,0,point,shown,hit});
            }
        }
        const auto socketVisible = [&](const juce::String& id, bool output, int channel, int port)
        {
            const auto* endpoint = findEndpoint(id);
            if (!endpoint || channel < 0 || channel > 1
                || (output ? !endpoint->hasOutput || port != 0 : port < 0 || port >= endpoint->inputPorts)) return false;
            const auto offset = size_t(output ? endpoint->inputPorts : port) * 2 + size_t(channel);
            return result.sockets[endpoint->firstSocket + offset].visible;
        };
        for (size_t index = 0; index < edges.size(); ++index)
        {
            const auto& edge = edges[index];
            if (edge.sourceChannel == 1 && edge.destinationChannel == 1)
            {
                const auto* input = findInput(edge);
                // Valid graphs have one edge per destination contact. Retain
                // the original pairing rule for incomplete diagnostic graphs.
                const bool paired = input && input->leftCount <= 1
                    ? input->left && input->left->source == edge.source && input->left->sourceChannel == 0
                    : std::any_of(edges.begin(), edges.end(), [&](const auto& other)
                    {
                        return other.source == edge.source && other.destination == edge.destination && other.inputPort == edge.inputPort
                            && other.sourceChannel == 0 && other.destinationChannel == 0;
                    });
                if (paired) continue;
            }
            if (!socketVisible(edge.source,true,edge.sourceChannel,0) || !socketVisible(edge.destination,false,edge.destinationChannel,edge.inputPort)) result.hiddenRoutes.push_back(index);
        }
        return result;
    }
};
}
