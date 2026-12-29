#pragma once
#include "ProcessGraph.h"

namespace aura::machineStorage
{
// These are creation intents, never indices accepted by laneAt().
inline constexpr int newLane = -2, unavailable = -3;
inline int find(const ProcessGraph& graph)
{
    for (size_t lane = 0; lane < graph.lanes.size(); ++lane)
        if (graph.lanes[lane]->slots.size() < size_t(ProcessGraph::maxSlots)) return int(lane);
    if (graph.master.slots.size() < size_t(ProcessGraph::maxSlots)) return -1;
    return graph.lanes.size() < size_t(ProcessGraph::maxLanes) ? newLane : unavailable;
}
inline std::unique_ptr<Lane> makeLane()
{
    auto lane = std::make_unique<Lane>("STORAGE");
    lane->mute = true; lane->outputConnected = false;
    return lane;
}
// Used only inside the stopped owner's existing graph mutation. The claim
// itself never calls provider code; it owns only its uncommitted lane append.
class Claim final
{
public:
    Claim(ProcessGraph& owner, int target) : graph(owner), before(owner.lanes.size()), index(target)
    {
        if (target != newLane)
        { if (target != -1 && (target < 0 || size_t(target) >= before)) index = unavailable; return; }
        index = unavailable;
        if (before >= size_t(ProcessGraph::maxLanes)) return;
        try
        {
            auto lane = makeLane(); appended = lane.get();
            graph.lanes.push_back(std::move(lane)); index = int(before);
        }
        catch (...) { appended = nullptr; }
    }
    ~Claim()
    {
        if (appended && !committed)
        {
            jassert(graph.lanes.size() == before + 1 && graph.lanes.back().get() == appended);
            if (graph.lanes.size() == before + 1 && graph.lanes.back().get() == appended) graph.lanes.pop_back();
        }
    }
    explicit operator bool() const noexcept { return index != unavailable; }
    int lane() const noexcept { return index; }
    void commit() noexcept { committed = true; }
    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;
private:
    ProcessGraph& graph;
    size_t before;
    int index;
    Lane* appended = nullptr;
    bool committed = false;
};
}
