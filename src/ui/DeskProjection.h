#pragma once
#include "MonoPatchPanel.h"
#include "audio/PatchGraph.h"
#include <algorithm>
#include <set>

namespace aura
{
// A read-only console index over the owner's actual endpoints and mono edges.
// Storage lanes never establish insert order, and this object cannot edit DSP.
struct DeskProjection
{
    struct Strip
    {
        juce::String id, input, inputEndpoint, inputSourceId, sidechainOnlyInsert;
        std::vector<juce::String> inserts;
        int channels = 0; // Exact diagonal input mask: L=1, R=2, stereo=3.
        bool bus = false, main = false, complex = false, directOutput = false, hasInput = false;
    };
    std::vector<Strip> strips;
    struct Send { juce::String id, source, destination; };
    std::vector<Send> sends;
    Strip output;
    std::vector<juce::String> external, waiting;
    enum class MainTarget { none, mix, output };
    MainTarget mainTarget(const Strip& item) const noexcept
    {
        if (!item.main) return MainTarget::none;
        return item.directOutput || output.inputEndpoint == "MIX" ? MainTarget::output : MainTarget::mix;
    }
    const Strip* strip(const juce::String& id) const
    {
        if (output.id == id) return &output;
        for (const auto& item : strips) if (item.id == id) return &item;
        return nullptr;
    }
    // Only adjacent real main-path edges already represented by one strip
    // are internal. Crossed channels and sidechain/non-main ports stay visible
    // as independent wiring, even if their endpoint names look familiar.
    juce::String internalRouteOwner(const MonoPatchPanel::Cable& edge) const
    {
        if (edge.inputPort != 0 || edge.sourceChannel != edge.destinationChannel
            || edge.sourceChannel < 0 || edge.sourceChannel > 1) return {};
        const auto inside = [&](const Strip& item)
        {
            if (!(item.channels & (1 << edge.sourceChannel))) return false;
            auto previous = item.inputEndpoint;
            for (const auto& next : item.inserts)
            {
                if (previous.isNotEmpty() && previous == edge.source && next == edge.destination) return true;
                previous = next;
            }
            return previous.isNotEmpty() && previous == edge.source && item.id == edge.destination;
        };
        if (inside(output)) return output.id;
        for (const auto& item : strips) if (inside(item)) return item.id;
        return {};
    }
    template<class Edge>
    static int inputChannels(const std::vector<Edge>& edges, const juce::String& id, juce::String& source, int& port, int requestedPort = -1)
    {
        source.clear(); port = -1; int mask = 0;
        for (const auto& edge : edges) if (edge.destination == id && (requestedPort < 0 || edge.inputPort == requestedPort))
        {
            if (edge.source.isEmpty() || edge.sourceChannel < 0 || edge.sourceChannel > 1
                || edge.sourceChannel != edge.destinationChannel || edge.inputPort < 0
                || (source.isNotEmpty() && source != edge.source) || (port >= 0 && port != edge.inputPort)
                || (mask & (1 << edge.sourceChannel))) return 0;
            source = edge.source; port = edge.inputPort; mask |= 1 << edge.sourceChannel;
        }
        return mask;
    }
    // Exact local rack path only. A real upstream SUM remains a boundary;
    // this never guesses its inputs or claims an entire system signal path.
    template<class Endpoint>
    std::vector<juce::String> insertPathIds(const juce::String& id, const std::vector<Endpoint>& endpoints,
        const std::vector<MonoPatchPanel::Cable>& edges) const
    {
        const auto* rack = strip(id);
        if (!rack || rack->complex || rack->channels < 1 || rack->channels > 3) return {};
        const auto find = [&](const juce::String& key) -> const Endpoint*
        { for (const auto& endpoint : endpoints) if (endpoint.id == key) return &endpoint; return nullptr; };
        auto targets = rack->inserts; targets.push_back(rack->id);
        std::set<juce::String> unique;
        for (const auto& target : targets) if (!find(target) || !unique.insert(target).second) return {};
        std::vector<juce::String> path;
        for (const auto& target : targets)
        {
            juce::String upstream; int port = -1;
            if (inputChannels(edges, target, upstream, port) != rack->channels || port != 0) return {};
            if (path.empty())
            {
                const auto* source = find(upstream);
                if (!source || unique.count(upstream) || (source->kind != PatchGraph::Kind::source && source->kind != PatchGraph::Kind::mixer)) return {};
                path.push_back(upstream);
            }
            else if (upstream != path.back()) return {};
            int count = 0;
            // The first real boundary may feed other racks. Only the selected
            // input is claimed here; every intermediate processor stays exclusive.
            for (const auto& edge : edges) if (edge.source == upstream && (path.size() > 1 || edge.destination == target))
            {
                ++count;
                if (edge.destination != target || edge.inputPort != 0 || edge.sourceChannel < 0 || edge.sourceChannel > 1
                    || edge.sourceChannel != edge.destinationChannel || !(rack->channels & (1 << edge.sourceChannel))) return {};
            }
            if (count != (rack->channels == 3 ? 2 : 1)) return {};
            path.push_back(target);
        }
        return path;
    }
    template<class Endpoint>
    static DeskProjection derive(const std::vector<Endpoint>& endpoints, const std::vector<MonoPatchPanel::Cable>& edges)
    {
        DeskProjection desk;
        const auto find = [&](const juce::String& id) -> const Endpoint*
        { for (const auto& e : endpoints) if (e.id == id) return &e; return nullptr; };
        const auto exclusivelyFeeds = [&](const juce::String& from, const juce::String& to, int channels)
        {
            int count = 0;
            for (const auto& edge : edges) if (edge.source == from)
            {
                ++count;
                if (edge.destination != to || edge.sourceChannel < 0 || edge.sourceChannel > 1
                    || edge.sourceChannel != edge.destinationChannel || !(channels & (1 << edge.sourceChannel))) return false;
            }
            return count == (channels == 3 ? 2 : 1);
        };
        std::set<juce::String> folded;
        const auto makeStrip = [&](const Endpoint& endpoint)
        {
            Strip result; result.id = endpoint.id;
            juce::String target = endpoint.id, upstream;
            int port = -1;
            result.channels = inputChannels(edges, target, upstream, port);
            std::set<juce::String> visited;
            while (const int channels = inputChannels(edges, target, upstream, port))
            {
                const auto* source = find(upstream);
                if (!source) break;
                if (source->kind != PatchGraph::Kind::processor || source->sendLevel || !exclusivelyFeeds(upstream, target, channels)
                    || !visited.insert(upstream).second)
                {
                    result.input = source->name; result.inputSourceId = source->id;
                    result.complex = source->kind == PatchGraph::Kind::processor; break;
                }
                // A mono insert must have exactly the same channel on both
                // sides. Shared, crossed or partially used stereo wiring stays PATCH.
                juce::String previous; int previousPort = -1;
                const int previousChannels = inputChannels(edges, upstream, previous, previousPort);
                if (previousChannels != channels || previousPort != 0)
                {
                    result.input = source->name; result.inputSourceId = source->id; result.complex = true;
                    if (previousChannels && previousPort > 0) result.sidechainOnlyInsert = source->id;
                    break;
                }
                result.inserts.push_back(upstream); target = upstream;
            }
            // A resident input is folded only when the actual cables prove
            // SUM -> one exclusive insert chain -> this fader. Metadata alone
            // must never disguise a custom tap or a bypass around an insert.
            if (endpoint.inputEndpoint.isNotEmpty())
            {
                const auto* inlet = find(endpoint.inputEndpoint);
                const bool canonical = inlet && inlet->kind == PatchGraph::Kind::mixer && inlet->lane == -2 && inlet->slot == -1
                    && inlet->inputPorts == 8 && inputChannels(edges, target, upstream, port) == 3
                    && upstream == inlet->id && exclusivelyFeeds(inlet->id, target, 3);
                if (canonical)
                {
                    result.inputEndpoint = inlet->id; folded.insert(inlet->id);
                    juce::String feed; int inputPort = -1;
                    const auto mask = inputChannels(edges, inlet->id, feed, inputPort);
                    const auto* incoming = find(feed);
                    bool used = false; for (const auto& edge : edges) used |= edge.destination == inlet->id;
                    result.input = mask && incoming ? incoming->name : juce::String::fromUTF8(used ? "多路输入" : "未接输入");
                    result.inputSourceId = mask && incoming ? incoming->id : juce::String();
                    result.complex = false;
                }
                else
                {
                    result.inserts.clear(); result.complex = true;
                    result.input = juce::String::fromUTF8("自定义配线"); result.inputSourceId.clear();
                }
            }
            for (const auto& id : result.inserts) folded.insert(id);
            std::reverse(result.inserts.begin(), result.inserts.end());
            int incoming = 0; bool allFromStrips = true;
            const auto inputId = result.inputEndpoint.isNotEmpty() ? result.inputEndpoint : endpoint.id;
            for (const auto& edge : edges) if (edge.destination == inputId)
            {
                ++incoming; const auto* source = find(edge.source);
                allFromStrips &= source && source->kind == PatchGraph::Kind::mixer && source->lane >= 0;
            }
            result.bus = endpoint.lane >= 0 && (incoming > 2 || (incoming > 0 && allFromStrips));
            result.hasInput = incoming > 0;
            if (incoming && result.input.isEmpty()) { result.input = juce::String::fromUTF8("多路 / 配线"); result.complex = true; }
            if (!incoming && !result.complex)
            { result.input = juce::String::fromUTF8("未接输入"); result.inputSourceId.clear(); }
            for (const auto& edge : edges) if (edge.source == endpoint.id && (edge.destination == "OUTPUT" || edge.destination == "MIX"))
            {
                // MAIN is a cable assignment, not an audio-activity light.
                // A mono strip must assign its one active side completely.
                int matching = 0;
                for (const auto& other : edges) if (other.source == endpoint.id && other.destination == edge.destination && other.inputPort == edge.inputPort
                    && other.sourceChannel == other.destinationChannel) matching |= 1 << other.sourceChannel;
                const bool assigned = matching == 3 || (result.channels != 0 && matching == result.channels);
                result.main |= assigned;
                result.directOutput |= assigned && edge.destination == "OUTPUT";
            }
            return result;
        };
        for (const auto& endpoint : endpoints)
            if (endpoint.kind == PatchGraph::Kind::sink) desk.output = makeStrip(endpoint);
            else if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane >= 0) desk.strips.push_back(makeStrip(endpoint));
        // The fixed main SUM is part of MASTER only when real programme
        // cables prove MIX -> exclusive main-input inserts -> OUTPUT.
        // Failure leaves the existing partial insert projection untouched.
        const auto* monitor = find("OUTPUT"); const auto* mainSum = find("MIX");
        if (monitor && mainSum && desk.output.id == "OUTPUT" && monitor->kind == PatchGraph::Kind::sink
            && monitor->lane == -1 && monitor->slot == -1 && monitor->inputPorts == 1
            && mainSum->kind == PatchGraph::Kind::mixer && mainSum->lane == -2 && mainSum->slot == -1 && mainSum->inputPorts == 8)
        {
            auto chain = desk.output.inserts; chain.push_back("OUTPUT");
            juce::String previous = "MIX"; bool canonical = true;
            for (const auto& next : chain)
            {
                juce::String upstream; int port = -1;
                canonical &= inputChannels(edges,next,upstream,port) == 3 && upstream == previous && port == 0
                    && exclusivelyFeeds(previous,next,3);
                previous = next;
            }
            if (canonical)
            {
                desk.output.inputEndpoint = "MIX"; folded.insert("MIX");
                juce::String source; int port = -1;
                const auto channels = inputChannels(edges,"MIX",source,port);
                const auto* input = find(source); bool used = false;
                for (const auto& edge : edges) used |= edge.destination == "MIX";
                desk.output.input = channels && input ? input->name : juce::String::fromUTF8(used ? "多路输入" : "未接输入");
                desk.output.inputSourceId = channels && input ? input->id : juce::String();
            }
        }
        for (const auto& endpoint : endpoints)
        {
            if (endpoint.sendLevel) desk.sends.push_back({endpoint.id, endpoint.sendSource, endpoint.sendDestination});
            else if (endpoint.kind == PatchGraph::Kind::processor && !folded.count(endpoint.id))
            {
                bool used = false; for (const auto& edge : edges) used |= edge.source == endpoint.id || edge.destination == endpoint.id;
                (used ? desk.external : desk.waiting).push_back(endpoint.id);
            }
            else if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane < 0 && !folded.count(endpoint.id)) desk.external.push_back(endpoint.id);
        }
        return desk;
    }
};
}
