#include "WorkerMixer.h"
#include "ParameterText.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace aura
{
namespace
{
const juce::Colour panel(0xff20262a), amber(0xffe4c18c);
const auto ink = hifi::ink, muted = hifi::muted, base = hifi::base;
juce::String u(const char* text) { return juce::String::fromUTF8(text); }
// Displayed controls/status only; never compare packet padding or accept
// peaks, revision or processing-time changes as a reason to rebuild the rack.
bool sameControlPresentation(const control::Snapshot& a,const control::Snapshot& b)
{
    if(a.laneCount!=b.laneCount || a.latency!=b.latency || a.flags!=b.flags || a.sourceGainDb!=b.sourceGainDb)return false;
    const auto& x=a.rms;const auto& y=b.rms;
    if(x.phase!=y.phase || x.issue!=y.issue || x.referenceRms!=y.referenceRms || x.wetRms!=y.wetRms
        || x.differenceDb!=y.differenceDb || x.wetTrimDb!=y.wetTrimDb || x.referenceTrimDb!=y.referenceTrimDb || x.measuredFrames!=y.measuredFrames)return false;
    if(a.editor.hwnd!=b.editor.hwnd || a.editor.nonce!=b.editor.nonce || a.editor.lane!=b.editor.lane
        || a.editor.slot!=b.editor.slot || a.editor.reserved!=b.editor.reserved || a.editor.error!=b.editor.error)return false;
    for(uint32_t lane=0;lane<=control::maxLanes;++lane)
    {
        if(a.lanes[lane].slotCount!=b.lanes[lane].slotCount)return false;
        if(lane>=a.laneCount && lane!=control::masterLane)continue;
        const auto& left=a.lanes[lane];const auto& right=b.lanes[lane];
        if(std::strcmp(left.name,right.name)!=0 || left.gainDb!=right.gainDb || left.pan!=right.pan
            || left.flags!=right.flags || left.slotCount!=right.slotCount || left.latency!=right.latency)return false;
        for(uint32_t slot=0;slot<left.slotCount;++slot)
        {
            const auto& l=left.slots[slot];const auto& r=right.slots[slot];
            if(std::strcmp(l.name,r.name)!=0 || l.flags!=r.flags || l.latency!=r.latency || l.gainDb!=r.gainDb || l.hostMix!=r.hostMix)return false;
        }
    }
    return true;
}
// Called only for a validated, bound metered endpoint. Input is post-trim,
// ahead of channel mutes. A slot's bit 0 denotes bypass, not lane mute.
bool subscaleAt(const control::Snapshot& state, const SignalCabinet::Endpoint& endpoint)
{
    if (endpoint.kind == PatchGraph::Kind::source) return hifi::subscaleSignal(state.sourcePeak);
    const auto& lane = state.lanes[endpoint.lane < 0 ? control::masterLane : uint32_t(endpoint.lane)];
    return !(lane.flags & 1u) && hifi::subscaleSignal(endpoint.slot < 0
        ? lane.peak : lane.slots[size_t(endpoint.slot)].peak);
}
struct LaneLamp { const char* full; const char* brief; int tone; };
LaneLamp laneLamp(const control::Snapshot& state, uint32_t lane, bool available, uint32_t outputLanes = 0xffu)
{
    if (!available || control::validateSnapshot(state) || (lane != control::masterLane && lane >= state.laneCount))
        return {"控制状态未确认", "未确认", 3};
    if (lane != control::masterLane && !(outputLanes & (1u << lane)))
        return {"未接到 OUTPUT · 通道设置保留", "UNPATCHED", 3};
    if (lane == control::masterLane && (state.lanes[lane].flags & 1))
        return {"主输出已静音 · 当前监听选择仍保留", "输出已静音", 2};
    if (state.lanes[lane].flags & 1)
        return (state.lanes[lane].flags & control::channelAuditionFlag)
            ? LaneLamp{"独听通道已静音，可取消静音或返回混音", "LISTEN / M", 2} : LaneLamp{"已静音", "MUTE", 2};
    if (state.flags & 4) return lane == control::masterLane ? LaneLamp{"原声对照 → 主输出", "原声", 1}
        : LaneLamp{"原声对照 · 支路不送输出，点「处理」恢复", "试听原声", 1};
    if (lane == control::masterLane && (state.flags & control::differenceAuditionFlag))
        return {"差值监听 → 主输出", "差值", 1};
    bool auditioning = false;
    for (uint32_t i = 0; i < state.laneCount; ++i)
        auditioning |= (state.lanes[i].flags & control::channelAuditionFlag) != 0;
    if (lane == control::masterLane && auditioning) return {"通道独听 → 主输出", "LISTEN", 1};
    if (state.lanes[lane].flags & control::channelAuditionFlag)
        return {"通道独听 · 点击「返回混音」退出", "LISTEN", 1};
    if (auditioning) return {"独听模式 · 电平保留，监听随所选声路", "LISTEN MODE", 1};
    if (lane == control::masterLane) return {"实际监听端 → 最终主音量", "正常", 0};
    bool anySolo = false;
    for (uint32_t i = 0; i < state.laneCount; ++i)
        anySolo |= (outputLanes & (1u << i)) && (state.lanes[i].flags & 2);
    if (anySolo && !(state.lanes[lane].flags & 2)) return {"原有独听状态 · 此混音器静音", "SOLO CUT", 2};
    return (state.lanes[lane].flags & 2) ? LaneLamp{"原有独听状态 · 可清除", "SOLO", 1}
        : LaneLamp{"混音器正常 · 去向见配线", "正常", 0};
}
}
void WorkerMixer::DelayReadout::paintButton(juce::Graphics& g, bool over, bool down)
{
    const auto box = getLocalBounds().toFloat().reduced(.5f, 1.f);
    const bool lit = over || hasKeyboardFocus(true);
    g.setColour(down ? hifi::base : amber.withAlpha(lit ? .14f : .055f));
    g.fillRoundedRectangle(box, 4.f);
    g.setColour(amber.withAlpha(lit ? .95f : .35f));
    g.drawRoundedRectangle(box, 4.f, 1.f);
    hifi::screenLabel(g, getButtonText(), getLocalBounds().reduced(9, 0), 14.f, lit ? ink : amber);
}
void WorkerMixer::OutputReadout::paintButton(juce::Graphics& g, bool over, bool down)
{
    const bool lit = over || hasKeyboardFocus(true);
    const auto frame = getLocalBounds().toFloat().reduced(.5f, 1.f);
    g.setColour(down ? hifi::base : juce::Colour(0xff101110));
    g.fillRoundedRectangle(frame, 4.f);
    g.setColour(lit ? amber : muted.withAlpha(.32f));
    g.drawRoundedRectangle(frame, 4.f, 1.f);
    auto line = getLocalBounds().reduced(8, 0);
    hifi::screenLabel(g, u("输出"), line.removeFromLeft(34), 12.f, muted);
    hifi::screenText(g, u("›"), line.removeFromRight(16), 16.f, amber, juce::Justification::centredRight);
    const auto clock = line.removeFromRight(juce::jmin(282, line.getWidth() - 112));
    hifi::screenText(g, format, clock, 13.f, lit ? ink : hifi::accent, juce::Justification::centredRight);
    hifi::screenLabel(g, device, line.withTrimmedRight(6), 13.f, ink);
}
void WorkerMixer::setOutputReadout(const juce::String& device, const juce::String& format, const juce::String& detail)
{
    const bool changed = outputReadout.device != device || outputReadout.format != format;
    if (changed)
    {
        outputReadout.device = device;
        outputReadout.format = format;
        outputReadout.setTitle(u("输出设备设置  ") + device + "  " + format);
        outputReadout.repaint();
        layoutReadouts();
    }
    if (outputReadout.getTooltip() != detail) outputReadout.setTooltip(detail);
}
WorkerMixer::WorkerMixer(std::function<bool(control::Command)> send) : submit(std::move(send))
{
    // paint() covers every pixel with the opaque base. Let an embedded
    // console occlude its parent's chassis during control/status damage.
    setOpaque(true);
    if(submit)
    {
        auto deliver=std::move(submit);
        submit=[this,deliver=std::move(deliver)](control::Command command)
        { presentationReady=false;const bool accepted=deliver(command);presentationReady=false;return accepted; };
    }
    theme.setColour(juce::Slider::thumbColourId, amber); theme.setColour(juce::Slider::trackColourId, amber);
    theme.setColour(juce::Slider::textBoxTextColourId, ink); theme.setColour(juce::Slider::textBoxBackgroundColourId, base);
    theme.setColour(juce::TextButton::buttonColourId, panel); theme.setColour(juce::TextButton::textColourOffId, ink);
    theme.setColour(juce::ScrollBar::thumbColourId, amber.withAlpha(.42f));
    theme.setColour(juce::ToggleButton::textColourId, ink); setLookAndFeel(&theme);
    addAndMakeVisible(cabinet);
    cabinet.setComponentID("signal-cabinet"); cabinet.viewport.setComponentID("cabinet-workspace");
    cabinet.actions.view = [this](bool) { resized(); if (onViewLayoutChanged) onViewLayoutChanged(); };
    cabinet.onMixerWiringLayoutChanged = [this] { resized(); if (onViewLayoutChanged) onViewLayoutChanged(); };
    cabinet.actions.gain = [this](const juce::String& id, float value) { endpointCommand(id, control::Op::gainDb, value); };
    cabinet.actions.pan = [this](const juce::String& id, float value) { endpointCommand(id, control::Op::pan, value); };
    cabinet.actions.hostMix = [this](const juce::String& id, float value) { endpointCommand(id, control::Op::hostMix, value); };
    cabinet.actions.mute = [this](const juce::String& id, bool value) { endpointCommand(id, control::Op::mute, value ? 1 : 0); };
    cabinet.actions.solo = [this](const juce::String& id, bool value) { endpointCommand(id, control::Op::solo, value ? 1 : 0); };
    cabinet.actions.audition = [this](const juce::String& id, bool value) { endpointCommand(id, control::Op::channelAudition, value ? 1 : 0); };
    cabinet.actions.bypass = [this](const juce::String& id, bool value) { endpointCommand(id, control::Op::bypass, value ? 1 : 0); };
    cabinet.actions.edit = [this](const juce::String& id)
    {
        for (const auto& e : wiring.endpoints) if (e.id == id && e.slot >= 0)
        {
            const auto lane = e.lane < 0 ? control::masterLane : uint32_t(e.lane);
            endpointCommand(id, control::Op::editor, (observed.lanes[lane].slots[e.slot].flags & 4) ? 0 : 1); return;
        }
    };
    // Live geometry is local view state; only the isolated authoring owner can
    // save presentation or change the routing graph in the worker session.
    cabinet.actions.position = [this](const juce::String&, juce::Point<int>)
    {
        fullStatus = u("机位已移动（仅本界面）；声音与接线未变。保存机位请点「编辑接线」。");
        status.setText(fullStatus, juce::dontSendNotification);
    };
    addAndMakeVisible(status); addAndMakeVisible(protection); status.setColour(juce::Label::textColourId, muted);
    protection.setTooltip(u("开关这份会话的输出保护；硬限幅／前瞻采样限幅模式在「编辑接线」中选择。前瞻模式关闭仍保留约 3 ms 对齐延迟，开关约 20 ms 过渡；启用过渡只保证满刻度采样上限。不是 true peak 保护。"));
    status.setComponentID("worker-mixer-status");
    status.setBufferedToImage(true);
    addChildComponent(delayDetails);
    delayDetails.setComponentID("worker-mixer-delay-details");
    delayDetails.setMouseCursor(juce::MouseCursor::PointingHandCursor);
    delayDetails.setBufferedToImage(true);
    delayDetails.onClick = [this] { cabinet.showDelaySearch(delayDetails); };
    addChildComponent(outputReadout);
    outputReadout.setComponentID("worker-mixer-output-stream");
    outputReadout.setMouseCursor(juce::MouseCursor::PointingHandCursor);
    outputReadout.setBufferedToImage(true);
    outputReadout.onClick = [this] { if (outputReadout.isShowing() && onOutputSettings) onOutputSettings(); };
    protection.setBufferedToImage(true);
    editRouting.setBufferedToImage(true);
    status.setTooltip(u("整链 DSP 延迟包含全链 FIR、并联对齐与插件声明延迟，按准备基础率换算；不能把每台机器的毫秒直接相加。它不包含入口、设备或声学实测延迟。"));
    reference.setComponentID("referenceInput"); reference.setClickingTogglesState(true); reference.setWantsKeyboardFocus(true);
    reference.setTooltip(u("比较延迟对齐的入口原声；绕过所有总线和插件，保留主输出增益、静音及峰值保护。20ms切换。可先测量并应用整链响度匹配；未匹配时原声可能更响。临时对照不写入会话。"));
    addAndMakeVisible(reference);
    addAndMakeVisible(editRouting); editRouting.setComponentID("cabinet-edit-routing"); editRouting.setWantsKeyboardFocus(true);
    editRouting.setButtonText(u("编辑机架"));
    editRouting.setTooltip(u("编辑时继续播放当前机架，点「应用修改」后切换。"));
    const auto edit = [this](DraftAction action, const juce::String& starter = {})
    { if (!refreshing && editRouting.isEnabled() && onEditRouting) onEditRouting(action, starter); };
    editRouting.onClick = [edit] { edit(DraftAction::edit); };
    addChildComponent(undoInsert);
    undoInsert.setComponentID("cabinet-undo-insert");
    undoInsert.onClick = [this] { if (undoInsert.isEnabled() && onInsertUndo) onInsertUndo(); };
    cabinet.actions.openRackDraft = [edit] { edit(DraftAction::serialEffect); };
    cabinet.actions.searchInsertReady = [this] { return connected && signalTopologyReady && !refreshing && topologyMatches(); };
    cabinet.actions.searchInsert = [edit](const juce::String&, const juce::String& query) { edit(DraftAction::searchEffect, query); };
    cabinet.actions.rackDraftReady = [this] { return editRouting.isEnabled() && bool(onEditRouting); };
    addChildComponent(firstModeBed);
    addChildComponent(listenFirst); addChildComponent(editFirst);
    listenFirst.setComponentID("starter-listen"); editFirst.setComponentID("starter-edit");
    for (auto* key : {&listenFirst, &editFirst})
    {
        key->setWantsKeyboardFocus(true);
        key->setMouseCursor(juce::MouseCursor::PointingHandCursor);
    }
    listenFirst.setTooltip(u("点选常用效果后直接接入，边听边调。可撤销，切换时可能短暂静音。"));
    editFirst.setTooltip(u("先在草稿中调节，保留当前播放。点「应用并试听」后才接入。"));
    const auto chooseMode = [this](bool draft)
    {
        selectFirstEffectDraft(draft);
        if (onFirstEffectMode) onFirstEffectMode(draft);
    };
    listenFirst.onClick = [chooseMode] { chooseMode(false); };
    editFirst.onClick = [chooseMode] { chooseMode(true); };
    listenFirst.selectSide = editFirst.selectSide = [this](bool draft)
    {
        auto& key = draft ? editFirst : listenFirst;
        if (!key.isShowing() || !key.isEnabled()) return;
        key.grabKeyboardFocus();
        if (!key.getToggleState()) key.onClick();
    };
    cabinet.actions.addStarterEffect = [this, edit](const char* id, std::optional<MachineOpeningPointer>)
    {
        if (listenFirst.isVisible() && listenFirst.getToggleState())
        {
            if (listenFirst.isEnabled()) edit(DraftAction::listenFirstEffect, id);
            return;
        }
        edit(DraftAction::serialEffect, id);
    };
    cabinet.actions.addParallelEffect = [this, edit]
    { if (connected && signalTopologyReady) edit(DraftAction::parallelEffect); };
    cabinet.actions.parallelEffectBlockReason = [this]
    { return connected && editRouting.isEnabled() && onEditRouting && topologyMatches() ? juce::String() : u("等待机柜可编辑"); };
    reference.onClick = [this] { presentationReady=false;if (!refreshing && connected) submit({0, control::Op::referenceInput, control::masterLane, 0, reference.getToggleState() ? 1.0 : 0.0}); };
    protection.onClick = [this] { presentationReady=false;if (!refreshing && connected) submit({0, control::Op::protection, control::masterLane, 0, protection.getToggleState() ? 1.0 : 0.0}); };
    auto matchButton = [this](juce::TextButton& button, const char* id, control::Op op)
    {
        button.setComponentID(id); button.setWantsKeyboardFocus(true); addAndMakeVisible(button);
        button.onClick = [this, op] { presentationReady=false;if (!refreshing && connected) submit({0, op, control::masterLane, 0, 0}); };
    };
    matchButton(matchMeasure, "rmsMeasure", control::Op::rmsMeasure); matchButton(matchApply, "rmsApply", control::Op::rmsApply); matchButton(matchReset, "rmsReset", control::Op::rmsReset);
    matchMeasure.onClick = [this]
    {
        presentationReady=false;
        if (!refreshing && connected && matchMeasure.isEnabled())
            submit({0, juce::ModifierKeys::getCurrentModifiers().isShiftDown() ? control::Op::rmsMeasure : control::Op::loudnessMeasure,
                    control::masterLane, 0, 0});
    };
    matchMeasure.setTooltip(u("播放稳定片段。等待约0.5秒及链路历史覆盖后，比较3秒K加权短时响度；Shift＋单击测量1秒RMS。结果只代表该片段，不自动改变音量。"));
    matchTools.setComponentID("loudness-match-tools"); addAndMakeVisible(matchTools);
    matchTools.onClick = [this] { matchControlsOpen = !matchControlsOpen; resized(); repaint(); };
    matchApply.setTooltip(u("按刚才片段只衰减较响的一路，最多12dB，20ms平滑过渡。测量后10秒内可应用；补偿不自动跟踪后续声音，调整声音后请重新测量。响度测量不保证主观同响或真峰值。"));
    matchReset.setTooltip(u("清除临时测量和两路补偿，平滑恢复 0 dB。补偿不写入会话。"));
    setSize(1320, 900); update({}, false, 0, {});
}
WorkerMixer::~WorkerMixer() { setLookAndFeel(nullptr); }
juce::String WorkerMixer::routingStatus(const control::Snapshot& state, uint32_t lane, bool available)
{
    return u(laneLamp(state, lane, available).full);
}
bool WorkerMixer::topologyMatches() const
{
    if (!wiring.workerPid || !observed.revision) return false;
    uint32_t counts[9]{}, branches = 0;
    for (const auto& endpoint : wiring.endpoints)
    {
        if (endpoint.slot >= 0) ++counts[endpoint.lane == -1 ? control::masterLane : uint32_t(endpoint.lane)];
        else if (endpoint.lane >= 0) ++branches;
    }
    if (branches != observed.laneCount) return false;
    for (uint32_t lane = 0; lane < 9; ++lane)
        if (counts[lane] != observed.lanes[lane].slotCount) return false;
    return true;
}
void WorkerMixer::updateSignalMeters(const control::Snapshot& state, bool available)
{
    // Validation precedes indexing, including every peak's finite/nonnegative
    // contract. Do not publish part of a mismatching packet to some cards.
    bool matches = available && connected && signalTopologyReady && !control::validateSnapshot(state) && control::signalPeaksCurrent(state)
        && topologyMatches() && state.laneCount == observed.laneCount && state.latency == observed.latency;
    if (matches)
    {
        for (uint32_t lane = 0; lane <= control::maxLanes && matches; ++lane)
        {
            if (lane >= state.laneCount && lane != control::masterLane) continue;
            const auto& incoming = state.lanes[lane]; const auto& existing = observed.lanes[lane];
            matches = incoming.slotCount == existing.slotCount && incoming.latency == existing.latency
                && std::strcmp(incoming.name, existing.name) == 0;
            for (uint32_t slot = 0; slot < incoming.slotCount && matches; ++slot)
                matches = incoming.slots[slot].latency == existing.slots[slot].latency
                    && (incoming.slots[slot].flags & 2u) == (existing.slots[slot].flags & 2u)
                    && std::strcmp(incoming.slots[slot].name, existing.slots[slot].name) == 0;
        }
    }
    presentSignalMeters(state, matches);
}
void WorkerMixer::presentSignalMeters(const control::Snapshot& state, bool matches)
{
    if (!matches)
    {
        for (auto& card : cabinet.cards)
        {
            card->updateSignalMeter(0,false,card->state.meterRevision);
        }
        return;
    }
    // A replay cannot keep an old envelope alive, including after a disconnect.
    // This cursor is independent of observed: a fast-first ACK must still reach
    // normal update, which owns all acknowledged parameter/control changes.
    if (state.revision <= signalMeterRevision) return;
    signalMeterRevision = state.revision;
    for (auto& card : cabinet.cards)
    {
        auto& endpoint = card->state;
        float peak = 0; bool metered = endpoint.confirmed && endpoint.gainAvailable;
        if (endpoint.kind == PatchGraph::Kind::source) peak = control::displayPeak(state, state.sourcePeak, state.meters.source);
        else if (endpoint.slot >= 0)
        {
            const auto lane = endpoint.lane < 0 ? control::masterLane : uint32_t(endpoint.lane);
            // Cards come only from the currently validated immutable wiring.
            metered &= lane <= control::maxLanes && uint32_t(endpoint.slot) < state.lanes[lane].slotCount;
            if (metered) peak = control::displayPeak(state, state.lanes[lane].slots[size_t(endpoint.slot)].peak, state.meters.slots[lane][size_t(endpoint.slot)]);
        }
        else if (endpoint.id == "OUTPUT" || endpoint.lane >= 0)
        {
            const auto lane = endpoint.lane < 0 ? control::masterLane : uint32_t(endpoint.lane);
            metered &= lane == control::masterLane || lane < state.laneCount;
            if (metered) peak = control::displayPeak(state, state.lanes[lane].peak, state.meters.lanes[lane]);
        }
        else metered = false; // Pure SUM has no independent meter.
        card->updateSignalMeter(metered ? peak : 0, metered, state.revision, metered && subscaleAt(state, endpoint));
    }
}
void WorkerMixer::endpointCommand(const juce::String& id, control::Op op, double value)
{
    presentationReady=false;
    if (refreshing || !connected || !topologyMatches() || !submit) return;
    if (op == control::Op::bypass && (lastPending || (observed.flags & 4u))) return;
    for (const auto& e : wiring.endpoints) if (e.id == id)
    {
        const uint32_t lane = e.lane < 0 ? control::masterLane : uint32_t(e.lane);
        uint32_t slot = e.slot >= 0 ? uint32_t(e.slot) : 0;
        if (op == control::Op::gainDb)
        {
            if (e.kind == PatchGraph::Kind::source) op = control::Op::sourceGainDb;
            else if (e.slot >= 0) op = control::Op::nodeGainDb;
            else if (e.id != "OUTPUT" && e.lane < 0) return;
        }
        else if (op == control::Op::editor || op == control::Op::bypass || op == control::Op::hostMix)
        { if (e.slot < 0 || (op == control::Op::editor && !(observed.lanes[lane].slots[slot].flags & 2))) return; }
        else if ((op == control::Op::pan || op == control::Op::solo || op == control::Op::channelAudition) && (e.lane < 0 || e.slot >= 0)) return;
        else if (op == control::Op::mute && (e.slot >= 0 || (e.lane < 0 && e.id != "OUTPUT"))) return;
        if (e.offlineExcluded && (op == control::Op::editor || op == control::Op::bypass || op == control::Op::hostMix)) return;
        const bool sent = submit({0, op, lane, slot, value});
        if (sent && op == control::Op::bypass)
        {
            // Gate repeated clicks until update() receives the transport's
            // pending count. The button still shows the confirmed snapshot.
            lastPending = 1;
            refreshCabinet();
        }
        return;
    }
}
namespace
{
bool showsInCabinet(const topology::Endpoint& endpoint, const std::vector<topology::Connection>& connections)
{
    return endpoint.kind != PatchGraph::Kind::mixer || endpoint.cabinetVisible
        || std::any_of(connections.begin(), connections.end(), [&](const auto& c)
            { return c.source == endpoint.id || c.destination == endpoint.id; });
}
}

bool WorkerMixer::isStereoPassThrough(const topology::Snapshot& topology) noexcept
{
    if (topology.connections.size() != 2) return false;
    const auto count = std::count_if(topology.endpoints.begin(), topology.endpoints.end(), [&](const auto& endpoint)
        { return showsInCabinet(endpoint, topology.connections); });
    return SignalCabinet::isStereoPassThrough(size_t(count), topology.connections);
}

void WorkerMixer::refreshCabinet()
{
    ++cabinetRefreshes;
    const bool actual = connected && topologyMatches();
    // setTopology can project an old snapshot onto cards with the same names
    // and order. Only deliver levels after this binding has received an update.
    const bool actualMeters = actual && (refreshing || signalTopologyReady) && control::signalPeaksCurrent(observed);
    bool legacySolo = false;
    for (uint32_t lane = 0; lane < observed.laneCount; ++lane)
        legacySolo |= (outputLaneMask & (1u << lane)) && (observed.lanes[lane].flags & 2);
    std::vector<SignalCabinet::Endpoint> endpoints;
    std::vector<MonoPatchPanel::Cable> cables;
    if (actual) for (const auto& c : wiring.connections) cables.push_back({c.source, c.destination, c.sourceChannel, c.destinationChannel, c.inputPort});
    for (const auto& e : wiring.endpoints)
    {
        if (!showsInCabinet(e, wiring.connections)) continue;
        SignalCabinet::Endpoint card; card.id = e.id; card.name = e.displayName; card.kind = e.kind;
        card.inputPorts = e.inputPorts; card.lane = e.lane; card.slot = e.slot; card.confirmed = actual; card.meterRevision = observed.revision;
        card.inputEndpoint = e.inputEndpoint;
        card.externalSidechain = e.kind == PatchGraph::Kind::processor && e.inputPorts == 2;
        const auto lane = e.lane < 0 ? control::masterLane : uint32_t(e.lane);
        card.detail = actual ? u("已确认 · 增益与电平来自本机") : u("未确认 · 显示上次机位，控制与电平停用");
        if (!actual) { card.status = u("未确认"); card.statusTone = 3; }
        else if ((observed.flags & 4) && e.kind != PatchGraph::Kind::source)
        { card.status = u("试听原声"); card.statusTone = 1; card.detail = u("原声对照 · 点「处理」返回效果链，保留各效果的开关状态"); }
        if (e.kind == PatchGraph::Kind::source)
        { card.name = "INPUT"; card.gainAvailable = true; card.gainDb = observed.sourceGainDb; card.peak = control::displayPeak(observed, observed.sourcePeak, observed.meters.source); card.meterAvailable = actualMeters; card.controlPrefix = "input"; }
        else if (e.slot >= 0)
        {
            const auto& s = observed.lanes[lane].slots[e.slot];
            const auto nativeName = juce::String::fromUTF8(s.name, int(control::nameBytes));
            card.name = e.displayName.isNotEmpty() ? e.displayName : nativeName;
            card.originalName = nativeName;
            card.symbol = machineSymbol(nativeName);
            if (actual && !e.offlineExcluded) card.controlFamily = e.controlFamily;
            card.gainAvailable = true; card.gainDb = s.gainDb; card.peak = control::displayPeak(observed, s.peak, observed.meters.slots[lane][size_t(e.slot)]); card.meterAvailable = actualMeters;
            card.hostMixAvailable = true; card.hostMix = s.hostMix;
            card.bypassAvailable = true; card.bypass = (s.flags & 1) != 0; card.editable = (s.flags & 2) != 0; card.editorOpen = (s.flags & 4) != 0;
            if (actual && (observed.flags & 4u)) card.bypassBlockReason = u("正在对比整链原声。切回处理声后可单独开关效果。");
            else if (actual && lastPending) card.bypassBlockReason = u("正在等待调整确认。");
            if (e.offlineExcluded)
            {
                card.offlineExcluded = true;
                card.bypassAvailable = false; card.hostMixAvailable = false; card.editable = false; card.editorOpen = false;
                if (actual)
                {
                    card.status = u("已停用 · 直通"); card.statusTone = 2;
                    card.detail = u("离线机器未载入 · 无插件延迟，侧链不参与处理；保留机器输出增益、原设置和接线。");
                    card.reportedLatency = "0 frames";
                }
            }
            card.controlPrefix = "lane-" + juce::String(lane) + "-node-" + juce::String(e.slot); card.finish = hifi::machineFinish(nativeName);
            if (actual && (s.flags & 2))
            {
                card.hasProcessingDelay = s.latency > 0;
                card.reportedDelayFrames = s.latency;
                // Slot frames are the prepared internal clock, not the output
                // clock. Legacy receipts have no clock: retain frames, never
                // guess milliseconds from the selected device or session.
                const double internalRate = wiring.baseSampleRate * wiring.oversamplingFactor;
                auto latency = u("准备时报告延迟 ");
                if (internalRate > 0)
                {
                    card.reportedLatency = juce::String(double(s.latency) * 1000.0 / internalRate, 2) + " ms";
                    latency += card.reportedLatency + " / ";
                }
                else card.reportedLatency = juce::String(s.latency) + " frames";
                latency += juce::String(s.latency) + u(" 内部帧");
                latency += internalRate > 0
                    ? u(" · 内部 ") + juce::String(internalRate / 1000.0, 1) + " kHz / " + juce::String(wiring.oversamplingFactor) + u("×")
                    : u(" · 内部时钟未报告");
                card.detail = latency + u("；非整机实测。") + card.detail;
            }
        }
        else if (e.id == "OUTPUT" || e.lane >= 0)
        {
            const auto& s = observed.lanes[lane];
            const auto nativeName = juce::String::fromUTF8(s.name, int(control::nameBytes));
            card.name = e.id == "OUTPUT" ? juce::String("OUTPUT") : e.displayName.isNotEmpty() ? e.displayName
                : nativeName.isNotEmpty() ? nativeName : "CHANNEL " + juce::String(lane + 1);
            card.gainAvailable = true; card.gainDb = s.gainDb; card.peak = control::displayPeak(observed, s.peak, observed.meters.lanes[lane]); card.meterAvailable = actualMeters;
            card.quietMaster = e.id == "OUTPUT" && quietMasterReset(wiring.presentation);
            card.panAvailable = e.lane >= 0; card.pan = s.pan; card.muteAvailable = true; card.mute = (s.flags & 1) != 0;
            card.soloAvailable = e.lane >= 0; card.solo = (s.flags & 2) != 0; card.controlPrefix = "lane-" + juce::String(lane);
            card.auditionAvailable = actual && !legacySolo && e.lane >= 0 && (outputLaneMask & (1u << uint32_t(e.lane)));
            card.audition = actual && (s.flags & control::channelAuditionFlag) != 0;
            card.finish = hifi::MachineFinish::champagne;
            const auto lamp = laneLamp(observed, lane, actual, outputLaneMask);
            card.detail = u(lamp.full);
            card.status = u(lamp.brief); card.statusTone = lamp.tone;
        }
        else
        {
            card.name = "MIX / SUM"; card.detail = u("八输入求和 · 无独立增益与电平");
            for (const auto& owner : wiring.endpoints) if (owner.inputEndpoint == e.id)
                card.name = owner.displayName + " INPUT";
        }
        card.meterSubscale = card.meterAvailable && subscaleAt(observed, card);
        endpoints.push_back(std::move(card));
    }
    cabinet.configure(std::move(endpoints), std::move(cables), false, false, actual);
    for (const auto& e : wiring.endpoints) if (e.slot >= 0) if (auto* c = cabinet.card(e.id))
    {
        const auto lane = e.lane < 0 ? control::masterLane : uint32_t(e.lane);
        c->edit.setComponentID("lane-" + juce::String(lane) + "-editor-" + juce::String(e.slot));
        c->bypass.setComponentID("lane-" + juce::String(lane) + "-bypass-" + juce::String(e.slot));
    }
}
juce::var WorkerMixer::usabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failed = 0, commands = 0;
    const auto check = [&](const char* name, bool ok)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", ok);
        cases.add(juce::var(row)); failed += !ok;
    };
    auto owner = std::make_unique<WorkerMixer>([&](control::Command) { ++commands; return true; }); auto& view = *owner;
    view.setSize(1040, 760);
    control::Snapshot state{}; state.revision = 1; state.laneCount = 1; state.rms.phase = 1;
    view.update(state, true, 0, {});
    check("unused matching offers one entry instead of three unrelated actions", view.matchTools.isVisible()
        && !view.matchMeasure.isVisible() && !view.matchApply.isVisible() && !view.matchReset.isVisible());
    const auto toolBounds = view.matchTools.getBounds();
    const auto measureBounds = view.matchMeasure.getBounds(), applyBounds = view.matchApply.getBounds(), resetBounds = view.matchReset.getBounds();
    auto* createMachine = view.cabinet.findChildWithID("cabinet-add-machine");
    auto* createChannel = view.cabinet.findChildWithID("cabinet-add-channel");
    check("running cabinet hides unavailable structural controls and names the real edit entry", createMachine && !createMachine->isVisible()
        && createChannel && !createChannel->isVisible() && view.editRouting.getButtonText() == u("编辑机架"));
    check("comparison names its action consistently with the main monitor", view.reference.getButtonText() == u("对比原声"));
    view.matchTools.onClick();
    check("matching entry reveals measurement controls without changing audio", view.matchMeasure.isVisible()
        && view.matchMeasure.isEnabled() && commands == 0);
    view.matchTools.onClick(); state.rms.phase = 4; state.rms.measuredFrames = 48000;
    view.update(state, true, 0, {});
    check("valid measured result exposes its apply and clear actions even when collapsed", !view.matchMeasure.isVisible()
        && view.matchApply.isVisible() && view.matchApply.isEnabled() && view.matchReset.isVisible());
    check("collapsed valid result controls do not overlap", !view.matchTools.getBounds().intersects(view.matchApply.getBounds())
        && !view.matchApply.getBounds().intersects(view.matchReset.getBounds()));
    check("matching operation slots stay fixed across expansion and valid publication", view.matchTools.getBounds() == toolBounds
        && view.matchMeasure.getBounds() == measureBounds && view.matchApply.getBounds() == applyBounds && view.matchReset.getBounds() == resetBounds);
    state.flags |= 4; view.update(state, true, 0, {});
    check("reference comparison offers return without changing the reference command", view.reference.getButtonText() == u("返回处理声") && commands == 0);
    state.flags &= ~4u;
    state.rms.phase = 1; state.rms.wetTrimDb = -3; view.update(state, true, 0, {});
    check("active compensation retains visible status and a clear action", view.matchReset.isVisible()
        && view.matchStatus.contains("-3.00") && !view.matchApply.isVisible());
    check("active compensation does not move the matching entry or its result controls", view.matchTools.getBounds() == toolBounds
        && view.matchApply.getBounds() == applyBounds && view.matchReset.getBounds() == resetBounds && view.matchTools.getTooltip().contains("-3.00"));
    check("live utility hierarchy renders without a worker or audio device", view.screenshot(evidence.getChildFile("live-utilities.png")).isEmpty() && commands == 0);
    {
        topology::Snapshot topology; topology.workerPid = GetCurrentProcessId(); topology.workerCreated = 1;
        topology.explicitRouting = true; topology.baseSampleRate = 48000; topology.oversamplingFactor = 1;
        topology.endpoints = {{"INPUT","INPUT",-2,-1,PatchGraph::Kind::source,0},
            {"CHANNEL","CHANNEL",0,-1,PatchGraph::Kind::mixer,8}, {"MIX","MIX",-2,-1,PatchGraph::Kind::mixer,8},
            {"OUTPUT","OUTPUT",-1,-1,PatchGraph::Kind::sink,1}, {"FX","Synthetic FX",0,0,PatchGraph::Kind::processor,1}};
        for (int channel = 0; channel < 2; ++channel)
        {
            topology.connections.push_back({"INPUT",channel,"FX",channel,0});
            topology.connections.push_back({"FX",channel,"CHANNEL",channel,0});
            topology.connections.push_back({"CHANNEL",channel,"MIX",channel,0});
            topology.connections.push_back({"MIX",channel,"OUTPUT",channel,0});
        }
        {
            std::vector<control::Command> sent;
            bool accept = false;
            auto listener = std::make_unique<WorkerMixer>([&](control::Command command) { sent.push_back(command); return accept; });
            control::Snapshot packet{}; packet.revision = 1; packet.laneCount = 1;
            packet.lanes[0].slotCount = 1; packet.lanes[0].slots[0].flags = 2;
            listener->setSize(1180, 720);
            listener->setTopology(topology); listener->update(packet, true, 0, {});
            listener->setMixerView(true); listener->cabinet.select("CHANNEL");
            if (auto* effect = listener->cabinet.card("FX"))
            {
                const auto enabledText = u("已开启"), bypassedText = u("已关闭");
                auto& button = effect->bypass;
                const auto layouts = listener->cabinet.mixerLayoutCount();
                const auto bounds = effect->getBounds();
                ++packet.revision; packet.lanes[0].slots[0].flags |= 4u;
                listener->update(packet, true, 1, {});
                const bool opened = effect->state.editorOpen && effect->edit.screenActive && !button.isEnabled();
                ++packet.revision; packet.lanes[0].slots[0].flags &= ~4u;
                listener->update(packet, true, 0, {});
                check("editor acknowledgements and a pending bypass lock update the keys without reflowing the mixer",
                    layouts > 0 && opened && !effect->state.editorOpen && !effect->edit.screenActive && button.isEnabled()
                    && effect == listener->cabinet.card("FX") && effect->getBounds() == bounds
                    && listener->cabinet.mixerLayoutCount() == layouts && sent.empty());
                button.onClick();
                check("rejected live slot bypass keeps the confirmed face and can be retried",
                    sent.size() == 1 && button.isEnabled() && !button.getClickingTogglesState()
                    && !button.getToggleState() && button.getButtonText() == enabledText);
                accept = true;
                button.onClick(); button.onClick();
                listener->update(packet, true, 1, {});
                check("pending live slot bypass sends once to the actual slot and keeps the previous readout",
                    sent.size() == 2 && sent.back().op == control::Op::bypass && sent.back().lane == 0 && sent.back().slot == 0
                    && sent.back().value == 1 && !button.isEnabled() && !button.getToggleState() && button.getButtonText() == enabledText);
                ++packet.revision; packet.lanes[0].slots[0].flags |= 1u;
                listener->update(packet, true, 0, {});
                const bool confirmed = button.isEnabled() && button.getToggleState() && button.getButtonText() == bypassedText;
                packet.flags |= 4u; listener->update(packet, true, 0, {}); button.onClick();
                check("live slot confirms bypass on acknowledgement and blocks changes while listening to reference",
                    confirmed && !button.isEnabled() && button.getToggleState() && sent.size() == 2);
                packet.flags &= ~4u; listener->update(packet, true, 0, {}); button.onClick();
                check("returning to processed sound can restore the same live slot",
                    sent.size() == 3 && sent.back().value == 0 && button.getToggleState() && !button.isEnabled());
            }
            else check("live slot bypass fixture has a confirmed processor", false);
        }
        {
            auto original = juce::JSON::parse(R"({"schema":1,"protection":false,"lanes":[{}],"master":{},"audio":{},"futureRoot":"keep","cabinetPresentation":{"mode":"node","futurePanel":"keep","nodes":{"INPUT":{"x":1,"y":2,"futureNode":"keep"},"removed":{"x":3,"y":4}},"stripOrder":["CHANNEL","OUTPUT"]}})");
            ViewState layout; layout.mixer = true; layout.positions = {{"INPUT",{137,209}},{"FX",{500,200}},{"removed",{30,40}}};
            layout.stripOrder = {"FX","CHANNEL","removed","FX"};
            auto copy = original.clone(); const bool inherited = inheritPresentation(copy,layout,topology);
            check("editing presentation inherits current known node coordinates and mode", inherited
                && int(copy["cabinetPresentation"]["nodes"]["INPUT"]["x"])==137
                && int(copy["cabinetPresentation"]["nodes"]["INPUT"]["y"])==209 && copy["cabinetPresentation"]["mode"].toString()=="mixer");
            check("layout overlay retains unknown root panel and known-node metadata", copy["futureRoot"].toString()=="keep"
                && copy["cabinetPresentation"]["futurePanel"].toString()=="keep" && copy["cabinetPresentation"]["nodes"]["INPUT"]["futureNode"].toString()=="keep");
            const auto order=copy["cabinetPresentation"]["stripOrder"];
            check("channel order filters unknown ids deduplicates and completes current endpoints", order.size()==int(topology.endpoints.size())
                && order[0].toString()=="FX" && order[1].toString()=="CHANNEL" && order[2].toString()=="OUTPUT"
                && !copy["cabinetPresentation"]["nodes"].hasProperty("removed"));
            auto audioOnly=copy.clone(), originalAudio=original.clone();
            audioOnly.getDynamicObject()->removeProperty("cabinetPresentation"); originalAudio.getDynamicObject()->removeProperty("cabinetPresentation");
            check("layout overlay changes no DSP routing plugin gain or future session fields",juce::JSON::toString(audioOnly)==juce::JSON::toString(originalAudio)
                && int(original["cabinetPresentation"]["nodes"]["INPUT"]["x"])==1);
            auto rejected=original.clone(); auto invalid=layout; invalid.positions={{"unknown",{4,5}}};
            check("no matching ids leave the document untouched",!inheritPresentation(rejected,invalid,topology)
                && juce::JSON::toString(rejected)==juce::JSON::toString(original));
            invalid=layout;invalid.positions.push_back({"INPUT",{8,9}});
            check("ambiguous duplicate positions leave the document untouched",!inheritPresentation(rejected,invalid,topology)
                && juce::JSON::toString(rejected)==juce::JSON::toString(original));
            auto stale=topology;stale.workerCreated=0;
            check("invalid prepared identity cannot supply presentation endpoints",!inheritPresentation(rejected,layout,stale)
                && juce::JSON::toString(rejected)==juce::JSON::toString(original));
            invalid=layout;invalid.positions={{"INPUT",{-500,999999}}}; auto clamped=original.clone();
            check("workspace positions remain within the same supported geometry bounds",inheritPresentation(clamped,invalid,topology)
                && int(clamped["cabinetPresentation"]["nodes"]["INPUT"]["x"])==0 && int(clamped["cabinetPresentation"]["nodes"]["INPUT"]["y"])==16384);
        }
        control::Snapshot packet{}; packet.revision = 10; packet.laneCount = 1;
        packet.sourceGainDb = -6; packet.lanes[0].gainDb = -9;
        packet.lanes[control::masterLane].gainDb = -12; packet.lanes[0].slotCount = 1;
        packet.lanes[0].slots[0].gainDb = -3; packet.lanes[0].slots[0].hostMix = 1; packet.lanes[0].slots[0].flags = 2;
        juce::String("CHANNEL").copyToUTF8(packet.lanes[0].name, int(control::nameBytes));
        juce::String("Synthetic FX").copyToUTF8(packet.lanes[0].slots[0].name, int(control::nameBytes));
        const auto fresh = [](control::Snapshot& value)
        {
            LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
            value.processingTime.blocks = 1; value.processingTime.blockMilliseconds = 256000.0 / 48000.0;
            value.processingTime.completedQpc = uint64_t(now.QuadPart);
        };
        fresh(packet);
        bool rejectLocalCommand=false;
        WorkerMixer meters([&](control::Command) { ++commands; return !rejectLocalCommand; });
        meters.setSize(1040,760); meters.setTopology(topology); meters.update(packet,true,0,{});
        auto* fx = meters.cabinet.card("FX"); auto* input = meters.cabinet.card("INPUT");
        auto* channel = meters.cabinet.card("CHANNEL"); auto* output = meters.cabinet.card("OUTPUT");
        check("meter-only fixture admits immutable topology and current bounded processing observation", topology::validatePreparedTopology(topology).isEmpty()
            && !control::validateSnapshot(packet) && meters.signalTopologyReady && fx && input && channel && output);
        if (fx && input && channel && output)
        {
            {
                auto quiet = topology;
                quiet.presentation = juce::JSON::parse(R"({"quietMasterReset":true})");
                std::vector<control::Command> sent;
                auto trial = std::make_unique<WorkerMixer>([&](control::Command command) { sent.push_back(command); return true; });
                trial->setSize(1040, 760); trial->setTopology(quiet); trial->update(packet, true, 0, {});
                const auto resetsTo = [&](const char* id, double expected)
                {
                    auto* card = trial->cabinet.card(id);
                    return card && card->gain.isDoubleClickReturnEnabled() && card->gain.getDoubleClickReturnValue() == expected;
                };
                check("only the main output opts into quiet reset and binding it sends no commands",
                    sent.empty() && resetsTo("OUTPUT", firstListeningGainDb) && resetsTo("INPUT", 0)
                    && resetsTo("CHANNEL", 0) && resetsTo("FX", 0));
                if (auto* master = trial->cabinet.card("OUTPUT"))
                {
                    auto& slider = static_cast<juce::Slider&>(master->gain);
                    const auto point = slider.getLocalBounds().getCentre().toFloat();
                    const auto now = juce::Time::getCurrentTime();
                    slider.mouseDoubleClick(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
                        juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0, &slider, &slider, now, point, now, 2, false));
                }
                check("double-clicking the quiet output submits just one master command at the listening reference",
                    sent.size() == 1 && sent[0].op == control::Op::gainDb && sent[0].lane == control::masterLane
                    && sent[0].value == firstListeningGainDb);
                auto invalid = topology;
                invalid.presentation = juce::JSON::parse(R"({"quietMasterReset":18})");
                trial->setTopology(invalid); trial->update(packet, true, 0, {});
                check("reused output controls reject arbitrary preset reset levels",
                    resetsTo("OUTPUT", 0) && output->gain.getDoubleClickReturnValue() == 0 && sent.size() == 1);
            }
            {
                int edits = 0; control::Command opened{};
                WorkerMixer activation([&](control::Command command) { opened = command; ++edits; return true; });
                activation.setSize(1040, 760); activation.setTopology(topology); activation.update(packet, true, 0, {});
                activation.cabinet.setMixerView(false, false); activation.cabinet.move("FX", {4000, 2600}, false);
                activation.cabinet.setNodeOverview(true);
                const auto pan = activation.cabinet.nodeCameraPosition();
                const auto scale = activation.cabinet.nodeViewScale(); auto* target = activation.cabinet.card("FX");
                const bool action = target && target->edit.onClick;
                if (action) target->edit.onClick();
                const auto cameraUnchanged = [&]
                {
                    return activation.cabinet.isNodeOverview() && activation.cabinet.nodeViewScale() == scale
                        && activation.cabinet.nodeCameraPosition() == pan;
                };
                check("opening a live effect preserves the framed camera for the editor drawer", action && edits == 1
                    && opened.op == control::Op::editor && opened.lane == 0 && opened.slot == 0 && opened.value == 1
                    && scale < 1.f && !pan.isOrigin() && cameraUnchanged());
                const auto activateTerminal = [&](const juce::String& id, double expectedGain)
                {
                    auto* terminal = activation.cabinet.card(id);
                    if (!terminal || terminal->getParentComponent() != &activation.cabinet) return false;
                    const auto bounds = terminal->getBounds();
                    return terminal->activateEdit() && activation.cabinet.selection() == id && terminal->getBounds() == bounds
                        && terminal->gain.isVisible() && terminal->gain.isEnabled() && terminal->gain.getValue() == expectedGain
                        && cameraUnchanged() && edits == 1;
                };
                check("activating the fixed input leaves its gain and the framed camera in place", activateTerminal("INPUT", -6));
                check("activating the fixed output leaves its gain and the framed camera in place", activateTerminal("OUTPUT", -12));
            }
            meters.cabinet.move("FX",{3000,500},false); meters.cabinet.select("FX");
            if (meters.cabinet.isMixerView()) meters.cabinet.viewport.setViewPosition(800,100);
            else meters.cabinet.setNodeCameraPosition({800.f,100.f});
            const auto before = meters.captureViewState(); const auto bounds = fx->getBounds();
            const auto connections = meters.cabinet.deskPatchPanel.connections(); const int commandCount = commands;
            auto next = packet; next.revision = 11; next.sourcePeak = .125f;
            next.lanes[0].peak = .25f; next.lanes[0].slots[0].peak = .5f; next.lanes[control::masterLane].peak = .75f;
            fresh(next); meters.updateSignalMeters(next,true);
            const auto after = meters.captureViewState();
            check("meter-only delivery updates exact source channel machine and output peaks", input->state.peak == .125f
                && channel->state.peak == .25f && fx->state.peak == .5f && output->state.peak == .75f
                && input->state.meterAvailable && fx->state.meterAvailable && output->state.meterRevision == 11);
            check("meter-only delivery preserves cards positions selection scroll parameters and command count", meters.cabinet.card("FX") == fx
                && fx->getBounds() == bounds && before.positions == after.positions && before.stripOrder == after.stripOrder
                && before.selection == after.selection && before.branches == after.branches && before.mixer == after.mixer
                && before.overview == after.overview && meters.cabinet.deskPatchPanel.connections() == connections
                && fx->gain.getValue() == -3 && fx->state.gainDb == -3 && meters.observed.revision == 10
                && meters.observed.sourcePeak == packet.sourcePeak && commands == commandCount);
            auto replay = next; replay.lanes[0].slots[0].peak = .9f;
            fresh(replay); meters.updateSignalMeters(replay,true);
            check("a repeated meter revision cannot replace the last peak or renew delivery", fx->state.peak == .5f && meters.signalMeterRevision == 11);
            ++next.revision; next.lanes[0].slots[0].gainDb = -7; next.sourceGainDb = -10;
            fresh(next); meters.updateSignalMeters(next,true);
            const bool fastPreserved = fx->gain.getValue() == -3 && meters.observed.revision == 10;
            fresh(next); meters.update(next,true,0,{});
            check("fast-first control snapshot remains available to normal acknowledged parameter update", fastPreserved
                && meters.observed.revision == 12 && fx->gain.getValue() == -7 && fx->state.gainDb == -7 && input->gain.getValue() == -10
                && commands == commandCount);
            const auto allDark = [&]
            {
                return std::all_of(meters.cabinet.cards.begin(),meters.cabinet.cards.end(),[](const auto& card)
                    { return !card->state.meterAvailable && !card->state.meterSubscale
                        && !card->gain.signalAvailable() && !card->gain.segmentLights().subscale; });
            };
            meters.updateSignalMeters(next,false); meters.updateSignalMeters(next,true);
            check("disconnect clears all meters and the same revision cannot relight them", allDark() && fx->state.confirmed && fx->gain.isEnabled());
            ++next.revision; fresh(next); meters.updateSignalMeters(next,true);
            auto mismatched = next; ++mismatched.revision; mismatched.laneCount = 2; fresh(mismatched);
            meters.updateSignalMeters(mismatched,true);
            check("meter-only path rejects incoming lane topology mismatch and clears every card", allDark() && meters.observed.laneCount == 1);
            mismatched = next; ++mismatched.revision; mismatched.lanes[0].slotCount = 2; fresh(mismatched);
            meters.updateSignalMeters(mismatched,true);
            check("meter-only path rejects slot-count mismatch before indexing existing cards", allDark() && meters.observed.lanes[0].slotCount == 1);
            mismatched = next; ++mismatched.revision;
            juce::String("Replacement FX").copyToUTF8(mismatched.lanes[0].slots[0].name,int(control::nameBytes));
            fresh(mismatched); meters.updateSignalMeters(mismatched,true);
            check("equal-size replacement metadata cannot bind meters to an old card", allDark() && fx == meters.cabinet.card("FX"));
            ++next.revision; fresh(next); meters.updateSignalMeters(next,true);
            auto stale = next; ++stale.revision; stale.processingTime = {};
            meters.updateSignalMeters(stale,true);
            check("a new telemetry revision without current DSP completion cannot sustain frozen peaks", allDark() && meters.connected && fx->gain.isEnabled());
            meters.update(stale,true,0,{});
            check("normal update also darkens unobserved DSP meters while retaining acknowledged parameter controls", allDark()
                && fx->state.confirmed && fx->gain.isEnabled() && fx->gain.getValue() == -7 && commands == commandCount);
            auto invalid = next; ++invalid.revision; invalid.sourcePeak = std::numeric_limits<float>::quiet_NaN();
            fresh(invalid); meters.updateSignalMeters(invalid,true);
            check("nonfinite meter packet clears every card without changing controls", allDark() && fx->gain.getValue() == -7 && commands == commandCount);
            next.lanes[0].slots[0].peak = .0004f; next.revision = invalid.revision + 1; fresh(next); meters.update(next,true,0,{});
            const bool oldSignal = fx->state.meterSubscale;
            meters.setTopology(topology);
            check("a same-shape topology receipt does not inherit a weak block", oldSignal && !fx->state.meterSubscale);
            ++next.revision; fresh(next); meters.updateSignalMeters(next,true);
            const bool needsNormalBinding = !meters.signalTopologyReady && allDark();
            fresh(next); meters.update(next,true,0,{});
            check("topology delivery requires normal binding before meter-only updates resume", needsNormalBinding && meters.signalTopologyReady
                && fx == meters.cabinet.card("FX") && fx->state.meterAvailable && commands == commandCount);
            const auto stableView=meters.captureViewState();const auto startRefreshes=meters.cabinetRefreshes;
            const auto fastAt=juce::Time::getMillisecondCounterHiRes();
            for(int frame=0;frame<120;++frame)
            {
                ++next.revision;next.sourcePeak=.1f+float(frame%10)*.01f;next.lanes[0].slots[0].peak=.2f+float(frame%9)*.01f;
                next.lanes[0].peak=.3f+float(frame%8)*.01f;fresh(next);next.processingTime.blocks=uint64_t(frame+1);
                meters.update(next,true,0,{});
            }
            const auto fastMs=juce::Time::getMillisecondCounterHiRes()-fastAt;
            check("120 normal telemetry updates avoid rack projection while adopting latest acknowledged snapshot and peaks",
                meters.cabinetRefreshes==startRefreshes && meters.observed.revision==next.revision
                && fx->state.peak==next.lanes[0].slots[0].peak && input->state.peak==next.sourcePeak
                && stableView.positions==meters.captureViewState().positions && stableView.selection==meters.captureViewState().selection);
            const auto fullAt=juce::Time::getMillisecondCounterHiRes();
            for(int frame=0;frame<120;++frame){++next.revision;fresh(next);meters.presentationReady=false;meters.update(next,true,0,{});}
            const auto fullMs=juce::Time::getMillisecondCounterHiRes()-fullAt;
            check("forced full control path still performs every requested projection",meters.cabinetRefreshes==startRefreshes+120);
            auto* cost=new juce::DynamicObject();cost->setProperty("updates",120);cost->setProperty("meterOnlyControlMs",fastMs);cost->setProperty("forcedFullControlMs",fullMs);
            cost->setProperty("scope","Same production component and synthetic snapshots; control/projection CPU submission only, no paint pumping/presentation FPS/audio claim.");
            evidence.getChildFile("mixer-telemetry-update-cost.json").replaceWithText(juce::JSON::toString(juce::var(cost),true));
            auto count=meters.cabinetRefreshes;
            next.lanes[0].slots[0].hostMix=.25f;next.lanes[0].slots[0].gainDb=-4;next.lanes[0].gainDb=-6;next.lanes[0].pan=.25f;
            next.lanes[0].flags=1;next.flags=1;next.sourceGainDb=-2;++next.revision;fresh(next);meters.update(next,true,0,{});
            check("acknowledged gain host blend pan mute protection and source changes force full control adoption",meters.cabinetRefreshes==count+1
                && fx->state.gainDb==-4 && fx->state.hostMix==.25f && channel->state.pan==.25f && channel->state.mute && input->state.gainDb==-2 && meters.protection.getToggleState());
            count=meters.cabinetRefreshes;next.rms.phase=4;next.rms.measuredFrames=48000;next.rms.differenceDb=2;++next.revision;fresh(next);meters.update(next,true,0,{});
            check("RMS completion still updates matching feedback and actions",meters.cabinetRefreshes==count+1 && meters.matchApply.isEnabled() && meters.matchStatus.contains("2.00"));
            count=meters.cabinetRefreshes;meters.update(next,true,2,"queued-error");
            check("pending and error feedback cannot be swallowed by telemetry shortcut",meters.cabinetRefreshes==count+1 && !meters.editRouting.isEnabled() && meters.status.getText()=="queued-error");
            meters.update(next,true,0,{});count=meters.cabinetRefreshes;
            rejectLocalCommand=true;fx->gain.setValue(-17,juce::sendNotificationSync);const bool invalidated=!meters.presentationReady;
            fresh(next);meters.update(next,true,0,{});rejectLocalCommand=false;
            check("rejected local gain command forces UI reconciliation even with an unchanged DSP snapshot",invalidated && meters.cabinetRefreshes==count+1 && fx->gain.getValue()==-4);

            const auto start = fx->gain.getLocalBounds().getCentre().toFloat();
            const auto time = juce::Time::getCurrentTime();
            const auto dragEvent = [&](juce::Point<float> position, int modifiers, bool moved)
            {
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
                    juce::ModifierKeys(modifiers), 1,0,0,0,0, &fx->gain, &fx->gain, time, start, time, 1, moved);
            };
            const int left = juce::ModifierKeys::leftButtonModifier;
            const auto dragged = start.translated(0, -24);
            rejectLocalCommand = true;
            fx->gain.mouseDown(dragEvent(start, left, false));
            fx->gain.mouseDrag(dragEvent(dragged, left, true));
            const auto localGain = fx->gain.getValue();
            fresh(next); meters.update(next, true, 0, {});
            const bool heldGain = fx->gain.hasActivePrimaryDrag() && fx->gain.getValue() == localGain && localGain != -4.;
            fx->gain.mouseUp(dragEvent(dragged, 0, true));
            const auto releasedRefreshes = meters.cabinetRefreshes;
            const auto releasedCommands = commands;
            fresh(next); meters.update(next, true, 0, {});
            rejectLocalCommand = false;
            check("a rejected drag stays editable and reconciles after release without another command or full refresh",
                heldGain && !fx->gain.hasActivePrimaryDrag() && fx->gain.getValue() == -4.
                && meters.cabinetRefreshes == releasedRefreshes && commands == releasedCommands);

            fx->gain.mouseDown(dragEvent(start, left, false));
            meters.update(next, true, 1, {});
            meters.update(next, true, 0, {});
            const bool editHeld = !meters.editRouting.isEnabled();
            fx->gain.mouseUp(dragEvent(start, 0, false));
            meters.update(next, true, 0, {});
            check("edit routing stays locked between drag acknowledgements and unlocks after release",
                editHeld && meters.editRouting.isEnabled());

            channel->pan.showTextBox();
            juce::Component::SafePointer<juce::TextEditor> panText;
            for (auto* child : channel->pan.getChildren())
                if (auto* label = dynamic_cast<juce::Label*>(child); label && label->getCurrentTextEditor())
                    panText = label->getCurrentTextEditor();
            if (panText) panText->setText("L 75", false);
            ++next.revision; next.lanes[0].pan = .5f; fresh(next); meters.update(next, true, 0, {});
            const bool textPreserved = panText && panText->getText() == "L 75" && channel->pan.getValue() == .25;
            channel->pan.hideTextBox(true);
            const auto textRefreshes = meters.cabinetRefreshes;
            const auto textCommands = commands;
            fresh(next); meters.update(next, true, 0, {});
            check("cancelling the text editor reveals the newest acknowledged pan without a command or full refresh",
                textPreserved && !panText && channel->pan.getValue() == .5
                && meters.cabinetRefreshes == textRefreshes && commands == textCommands);
            ++next.revision; next.lanes[0].pan = .25f; fresh(next); meters.update(next, true, 0, {});

            count=meters.cabinetRefreshes;next.processingTime={};++next.revision;meters.update(next,true,0,{});
            check("stalled DSP clears numeric glass and LEDs without rebuilding controls",meters.cabinetRefreshes==count && !fx->state.meterAvailable && fx->gain.isEnabled());
            fresh(next);++next.revision;meters.update(next,true,0,{});
            check("fresh data restores all meter surfaces without a control rebuild",meters.cabinetRefreshes==count && fx->state.meterAvailable);
            meters.update(next,false,0,{},false);count=meters.cabinetRefreshes;meters.update(next,false,0,{},true);
            check("stopped edit affordance changes still force complete feedback update",meters.cabinetRefreshes==count+1 && meters.editRouting.isEnabled());
            meters.update(next,true,0,{},false);count=meters.cabinetRefreshes;meters.setTopology(topology);const auto afterTopology=meters.cabinetRefreshes;
            fresh(next);meters.update(next,true,0,{});
            check("topology reset forces normal rebind even if the control payload is identical",afterTopology>count && meters.cabinetRefreshes==afterTopology+1 && meters.signalTopologyReady);
            count=meters.cabinetRefreshes;next.lanes[1].slotCount=1;++next.revision;fresh(next);meters.update(next,true,0,{});
            check("inactive lane count mismatch cannot retain confirmed controls",meters.cabinetRefreshes==count+1 && !fx->state.confirmed);
            next.lanes[1].slotCount=0;++next.revision;fresh(next);meters.update(next,true,0,{});
            count=meters.cabinetRefreshes;fx->pan.setValue(.75,juce::dontSendNotification);meters.endpointCommand("FX",control::Op::pan,.75);
            const bool guardInvalidated=!meters.presentationReady;meters.update(next,true,0,{});
            check("guard-rejected local action still reconciles its widget",guardInvalidated && meters.cabinetRefreshes==count+1 && fx->pan.getValue()==fx->state.pan);
            const auto priorRevision=meters.observed.revision;meters.refreshing=true;++next.revision;meters.update(next,true,0,{});meters.refreshing=false;
            const bool deferred=!meters.presentationReady && meters.observed.revision==priorRevision;meters.update(next,true,0,{});
            check("reentered projection defers until the next complete normal update",deferred && meters.observed.revision==next.revision);
            const auto oldFace=fx->face;const auto oldBounds=fx->getBounds();const bool oldMixer=meters.cabinet.isMixerView();
            const std::array<SignalCabinet::Card::Face,8> faces{SignalCabinet::Card::Face::node,SignalCabinet::Card::Face::input,SignalCabinet::Card::Face::strip,
                SignalCabinet::Card::Face::output,SignalCabinet::Card::Face::insert,SignalCabinet::Card::Face::patch,SignalCabinet::Card::Face::send,SignalCabinet::Card::Face::node};
            for(size_t index=0;index<faces.size();++index)
            {
                const auto face=faces[index];const bool node=face==SignalCabinet::Card::Face::node;
                const bool row=face==SignalCabinet::Card::Face::insert || face==SignalCabinet::Card::Face::patch || face==SignalCabinet::Card::Face::send;
                meters.cabinet.setMixerView(!node || index==7,false);fx->face=face;fx->setBounds(0,0,row||node?320:104,node?240:row?110:468);
                fx->updateSignalMeter(.125f,true,next.revision);juce::Image beforePixels(juce::Image::ARGB,fx->getWidth(),fx->getHeight(),true);
                {juce::Graphics g(beforePixels);fx->paint(g);}bool correct=true;
                juce::Array<juce::var> mismatches;
                for(const float level:{.75f,0.f,1.25f,-1.f,.25f})
                {
                    fx->updateSignalMeter(level<0?0:level,level>=0,next.revision+1);juce::Image expected(juce::Image::ARGB,fx->getWidth(),fx->getHeight(),true);
                    {juce::Graphics g(expected);fx->paint(g);}
                    const auto damage=fx->signalMeterDamage();auto partial=beforePixels.createCopy();partial.clear(damage);
                    {juce::Graphics g(partial);g.reduceClipRegion(damage);fx->paint(g);}
                    juce::Image::BitmapData a(expected,juce::Image::BitmapData::readOnly),b(partial,juce::Image::BitmapData::readOnly),old(beforePixels,juce::Image::BitmapData::readOnly);
                    bool changed = false;
                    int inside = 0, outside = 0;
                    juce::Rectangle<int> mismatchBounds;
                    for(int y=0;y<expected.getHeight();++y)for(int x=0;x<expected.getWidth();++x)
                    {
                        const auto pixel = a.getPixelColour(x,y);
                        changed |= pixel != old.getPixelColour(x,y);
                        if (pixel != b.getPixelColour(x,y))
                        {
                            if (damage.contains(x,y)) ++inside; else ++outside;
                            mismatchBounds = mismatchBounds.getUnion({x,y,1,1});
                        }
                    }
                    const bool narrow = damage.getWidth()*damage.getHeight()<fx->getWidth()*fx->getHeight()/3;
                    const bool matching = inside == 0 && outside == 0 && changed && narrow;
                    if (!matching)
                    {
                        auto* issue = new juce::DynamicObject();
                        issue->setProperty("requestedPeak", double(level)); issue->setProperty("changed", changed);
                        issue->setProperty("narrow", narrow); issue->setProperty("inside", inside); issue->setProperty("outside", outside);
                        issue->setProperty("damage", damage.toString()); issue->setProperty("mismatchBounds", mismatchBounds.toString());
                        mismatches.add(juce::var(issue));
                    }
                    correct &= matching;
                    beforePixels=expected;
                }
                check("parent meter narrow damage matches full paint across level silence overload unavailable and recovery",correct);
                auto& result = *cases.getReference(cases.size()-1).getDynamicObject();
                result.setProperty("face", int(face)); result.setProperty("inMixer", meters.cabinet.isMixerView());
                result.setProperty("damage", fx->signalMeterDamage().toString());
                result.setProperty("mismatches", mismatches);
                if (node)
                {
                    constexpr int updates = 48;
                    int repaints = 0;
                    for (int step = 1; step <= updates; ++step)
                        repaints += fx->updateSignalMeter(.25f + float(step) * .000001f, true, next.revision + 1 + step);
                    juce::Image steady(juce::Image::ARGB, fx->getWidth(), fx->getHeight(), true);
                    { juce::Graphics g(steady); fx->paint(g); }
                    bool identical = true;
                    for (int y = 0; y < steady.getHeight(); ++y)
                        for (int x = 0; x < steady.getWidth(); ++x)
                            identical &= steady.getPixelAt(x, y) == beforePixels.getPixelAt(x, y);
                    const bool adopted = fx->state.peak == .25f + float(updates) * .000001f
                        && fx->state.meterRevision == next.revision + 1 + updates;
                    const bool clears = fx->updateSignalMeter(0.f, false, next.revision + 2 + updates);
                    check("sub-display peak movement adopts all samples without repainting the node screen",
                        repaints == 0 && identical && adopted && clears);
                    cases.getReference(cases.size() - 1).getDynamicObject()->setProperty("suppressedScreenRepaints", updates - repaints);
                }
            }
            meters.cabinet.setMixerView(oldMixer,false);fx->face=oldFace;fx->setBounds(oldBounds);

        }
    }
    {
        const auto originalSkin = hifi::currentSkin();
        const juce::ScopeGuard restoreSkin{[&] { hifi::setSkin(originalSkin); }};
        view.setSize(643, 381);
        int compared = 0, maximum = 0;
        bool available = true;
        for (const auto skin : {hifi::Skin::analog, hifi::Skin::titanium, hifi::Skin::modern})
        {
            available &= hifi::setSkin(skin);
            for (float scale : {1.f, 1.25f, 1.5f, 2.f})
                for (const auto clip : {view.getLocalBounds(), juce::Rectangle<int>{0, 12, 80, 180}})
                {
                    const auto size = (view.getLocalBounds().toFloat() * scale).getSmallestIntegerContainer();
                    const auto paint = [&](bool reuse)
                    {
                        juce::Image image(juce::Image::ARGB, size.getWidth(), size.getHeight(), true, juce::SoftwareImageType{});
                        juce::Graphics g(image);
                        g.fillAll(base);
                        g.addTransform(juce::AffineTransform::scale(scale));
                        g.reduceClipRegion(clip);
                        view.paintEmbeddedFrame(g, reuse);
                        return image;
                    };
                    const auto cached = paint(true), direct = paint(false);
                    const juce::Image::BitmapData a(cached, juce::Image::BitmapData::readOnly), b(direct, juce::Image::BitmapData::readOnly);
                    for (int y = 0; y < a.height; ++y)
                        for (int x = 0; x < a.width * a.pixelStride; ++x)
                            maximum = std::max(maximum, std::abs(int(a.getLinePointer(y)[x]) - int(b.getLinePointer(y)[x])));
                    ++compared;
                }
        }
        check("Embedded frame artwork retains its direct appearance at four scales and three skins",
            available && compared == 24 && maximum <= 3);
        cases.getReference(cases.size() - 1).getDynamicObject()->setProperty("maximumChannelDifference", maximum);
    }
    auto* result = new juce::DynamicObject; result->setProperty("cases", juce::var(cases)); result->setProperty("failed", failed);
    result->setProperty("scope", "Production WorkerMixer with synthetic snapshots; presentation only, no actual worker/audio.");
    return juce::var(result);
}
juce::var WorkerMixer::cameraNavigationChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failed = 0, commands = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        cases.add(juce::var(row)); failed += !passed;
    };
    WorkerMixer view([&](control::Command) { ++commands; return true; }); view.setSize(1040, 900);
    auto& cabinet = view.cabinet;
    std::vector<SignalCabinet::Endpoint> endpoints;
    for (const auto& id : {"INPUT", "FX", "FX_FAR", "OUTPUT"})
    {
        SignalCabinet::Endpoint endpoint; endpoint.id = id; endpoint.name = id;
        endpoint.confirmed = endpoint.positioned = true; endpoint.gainAvailable = true;
        endpoint.kind = endpoint.id == "INPUT" ? PatchGraph::Kind::source : endpoint.id == "OUTPUT" ? PatchGraph::Kind::sink : PatchGraph::Kind::processor;
        endpoint.position = endpoint.id == "INPUT" ? juce::Point<int>{36, 48} : endpoint.id == "FX" ? juce::Point<int>{0, 0}
            : endpoint.id == "FX_FAR" ? juce::Point<int>{1800, 900} : juce::Point<int>{3600, 1600};
        endpoints.push_back(endpoint);
    }
    const std::vector<MonoPatchPanel::Cable> cables{{"INPUT", "FX", 0, 0, 0}, {"INPUT", "FX", 1, 1, 0},
        {"FX", "FX_FAR", 0, 0, 0}, {"FX", "FX_FAR", 1, 1, 0},
        {"FX_FAR", "OUTPUT", 0, 0, 0}, {"FX_FAR", "OUTPUT", 1, 1, 0}};
    cabinet.configure(endpoints, cables, true, false); cabinet.frameFirstView();
    const auto eventAt = [&](juce::Component& original, juce::Point<float> viewportPoint, juce::ModifierKeys modifiers = {})
    {
        const auto time = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), viewportPoint, modifiers,
            0, 0, 0, 0, 0, &cabinet.viewport, &original, time, viewportPoint, time, 1, false);
    };
    const auto allVisible = [&]
    {
        const auto visible = cabinet.viewport.getLocalBounds().toFloat().expanded(2);
        const auto cabinetVisible = cabinet.getLocalBounds().withY(cabinet.viewport.getY())
            .withHeight(cabinet.viewport.getHeight()).toFloat().expanded(2);
        bool all = true;
        for (const auto& card : cabinet.cards)
            if (SignalCabinet::isTerminal(card->state))
                all &= cabinetVisible.contains(cabinet.getLocalArea(card.get(), card->getLocalBounds()).toFloat());
            else
                all &= visible.contains(cabinet.viewport.getLocalArea(card.get(), card->getLocalBounds()).toFloat());
        for (size_t i = 0; i < cables.size(); ++i)
        {
            const auto shape = cabinet.patchPanel.cableGeometry(i);
            for (const auto point : {shape.from, shape.controlFrom, shape.controlTo, shape.to})
                all &= cabinetVisible.contains(cabinet.getLocalPoint(&cabinet.patchPanel, point));
        }
        return all;
    };
    check("first oversized graph frames INPUT OUTPUT machines and hanging cables", cabinet.isNodeOverview() && cabinet.nodeViewScale() < 1 && allVisible());
    check("node canvas works without navigation scrollbars", !cabinet.viewport.getHorizontalScrollBar().isVisible() && !cabinet.viewport.getVerticalScrollBar().isVisible());
    juce::MouseWheelDetails wheel{0, .12f, false, false, false};
    cabinet.setNodeOverview(false); cabinet.setNodeCameraPosition({800.f, 500.f});
    const auto cursor = juce::Point<float>{220, 180};
    const auto anchor = (cabinet.nodeCameraPosition() + cursor) / cabinet.nodeViewScale();
    const auto layoutCount = cabinet.nodeLayoutCount();
    const auto sourceBounds = cabinet.card("INPUT")->getBounds(), fxBounds = cabinet.card("FX")->getBounds();
    cabinet.viewport.mouseWheelMove(eventAt(cabinet.workspace, cursor), wheel);
    bool smooth = cabinet.nodeCameraAnimating(), monotonic = true, anchored = true;
    float previous = cabinet.nodeViewScale();
    const auto target = std::exp(.12f * 1.6f);
    for (int i = 0; i < 16; ++i)
    {
        juce::Thread::sleep(16); juce::Timer::callPendingTimersSynchronously();
        const auto scale = cabinet.nodeViewScale();
        monotonic &= std::isfinite(scale) && scale >= previous - .00001f && scale <= target + .00001f;
        anchored &= (anchor * scale - cabinet.nodeCameraPosition()).getDistanceFrom(cursor) <= .05f;
        previous = scale;
    }
    check("wheel uses finite monotonic eased zoom and stops at its target", smooth && monotonic && !cabinet.nodeCameraAnimating() && std::abs(previous - target) < .0001f);
    check("wheel keeps its pointer anchor in the signed floating point camera", anchored);
    check("camera animation does not rerun node layout or move machines", cabinet.nodeLayoutCount() == layoutCount
        && cabinet.card("INPUT")->getBounds() == sourceBounds && cabinet.card("FX")->getBounds() == fxBounds);
    const auto zoom = cabinet.nodeViewScale(); const auto pan = cabinet.nodeCameraPosition();
    cabinet.select("FX"); cabinet.revealControl(cabinet.card("FX")->gain);
    check("selection and parameter reveal preserve custom zoom", cabinet.nodeViewScale() == zoom);
    cabinet.setNodeCameraPosition(pan); cabinet.setMixerView(true, false); cabinet.setMixerView(false, false);
    check("NODE MIXER NODE retains custom camera", cabinet.nodeViewScale() == zoom && cabinet.nodeCameraPosition().getDistanceFrom(pan) <= .05f);
    cabinet.setNodeOverview(false); cabinet.setNodeCameraPosition({800.f, 500.f});
    const auto beforePan = cabinet.nodeCameraPosition();
    cabinet.mouseDown(eventAt(cabinet.workspace, {250, 150}, juce::ModifierKeys::leftButtonModifier));
    cabinet.mouseDrag(eventAt(cabinet.workspace, {290, 180}, juce::ModifierKeys::leftButtonModifier));
    const bool zoomDuringPan = cabinet.keyPressed(juce::KeyPress('+'));
    check("keyboard zoom leaves an active pointer pan in control", !zoomDuringPan && !cabinet.nodeCameraAnimating());
    cabinet.mouseUp(eventAt(cabinet.workspace, {300, 185}));
    check("left dragging canvas background tracks the release point without moving a machine", cabinet.nodeCameraPosition() == beforePan.translated(-50.f, -35.f)
        && cabinet.card("FX")->getBounds() == fxBounds);
    auto* fx = cabinet.card("FX"); cabinet.setNodeCameraPosition(fx->getPosition().toFloat() - juce::Point<float>{120.f, 120.f});
    const auto facePoint = cabinet.viewport.getLocalPoint(fx, fx->getLocalBounds().getCentre().toFloat());
    const auto beforeMiddle = cabinet.nodeCameraPosition();
    cabinet.mouseDown(eventAt(*fx, facePoint, juce::ModifierKeys::middleButtonModifier));
    cabinet.mouseDrag(eventAt(*fx, facePoint.translated(-32, -20), juce::ModifierKeys::middleButtonModifier));
    cabinet.mouseUp(eventAt(*fx, facePoint.translated(-32, -20)));
    check("middle dragging a bare machine face pans the canvas", cabinet.nodeCameraPosition() == beforeMiddle.translated(32.f, 20.f));
    const auto protectedPan = cabinet.nodeCameraPosition();
    const auto protectedZoom = cabinet.nodeViewScale();
    const auto middleDrag = [&](juce::Component& target, juce::Point<float> point)
    {
        cabinet.mouseDown(eventAt(target, point, juce::ModifierKeys::middleButtonModifier));
        cabinet.mouseDrag(eventAt(target, point.translated(40, 40), juce::ModifierKeys::middleButtonModifier));
        cabinet.mouseUp(eventAt(target, point.translated(40, 40)));
        return cabinet.nodeCameraPosition() == protectedPan && cabinet.nodeViewScale() == protectedZoom;
    };
    bool slidersProtected = true;
    for (auto* slider : std::initializer_list<juce::Component*>{&fx->gain, &fx->pan, &fx->hostMix})
    {
        const auto point = cabinet.viewport.getLocalPoint(slider, slider->getLocalBounds().getCentre().toFloat());
        slidersProtected &= !cabinet.viewport.wheel(eventAt(*slider, point), wheel) && middleDrag(*slider, point);
    }
    check("knobs and faders keep both wheel and middle drag away from the camera", slidersProtected);
    bool facesProtected = true;
    for (auto* control : std::initializer_list<juce::Component*>{&fx->nameplate, &fx->edit})
    {
        const auto point = cabinet.viewport.getLocalPoint(control, control->getLocalBounds().getCentre().toFloat());
        facesProtected &= middleDrag(*control, point);
    }
    check("nameplates and buttons cannot start a middle-button camera drag", facesProtected);
    const auto socketCentre = cabinet.patchPanel.cableGeometry(0).to;
    const auto socketPoint = cabinet.viewport.getLocalPoint(&cabinet.patchPanel, socketCentre);
    check("visible patch sockets keep wheel and middle drag away even on the chassis",
        cabinet.patchPanel.hasSocketAt(socketCentre)
            && !cabinet.viewport.wheel(eventAt(*fx, socketPoint), wheel)
            && middleDrag(*fx, socketPoint));
    auto malformed = wheel; malformed.deltaY = std::numeric_limits<float>::infinity();
    check("nonfinite wheel input is refused without a camera timer", !cabinet.viewport.wheel(eventAt(cabinet.workspace, cursor), malformed) && !cabinet.nodeCameraAnimating());
    cabinet.move("FX_FAR", {16384, 16384}, false); cabinet.setNodeOverview(true);
    const auto farScale = cabinet.nodeViewScale();
    check("all legal distant machines fit below the former one-half limit", farScale >= .01f && farScale < .125f && allVisible());
    cabinet.setReducedCameraMotion(true); wheel.deltaY = .02f;
    cabinet.viewport.mouseWheelMove(eventAt(cabinet.viewport, {cabinet.viewport.getWidth() * .5f, 24.f}), wheel);
    check("first wheel step from a very small fit stays continuous", cabinet.nodeViewScale() > farScale
        && std::abs(cabinet.nodeViewScale() / farScale - std::exp(.02f * 1.6f)) < .001f && !cabinet.nodeCameraAnimating());
    check("keyboard one restores native size", cabinet.keyPressed(juce::KeyPress('1')) && cabinet.nodeViewScale() == 1.f);
    check("keyboard zero fits the whole graph immediately", cabinet.keyPressed(juce::KeyPress('0')) && allVisible() && !cabinet.nodeCameraAnimating());
    // The physical viewport is a clip only. Test both legal world extremes
    // through real Card projections, including cameras beyond all board edges.
    const auto fixedInput = cabinet.card("INPUT")->getBounds(), fixedOutput = cabinet.card("OUTPUT")->getBounds();
    const auto signedLayouts = cabinet.nodeLayoutCount();
    std::vector<juce::Rectangle<int>> signedWorld;
    std::vector<juce::Point<int>> signedPositions;
    std::vector<double> signedValues;
    for (const auto& card : cabinet.cards)
    {
        signedWorld.push_back(card->getBounds());
        signedPositions.push_back(cabinet.position(card->state.id));
        for (const auto value : {card->gain.getValue(), card->pan.getValue(), card->hostMix.getValue()}) signedValues.push_back(value);
    }
    const juce::Point<float> centre{cabinet.viewport.getWidth() * .5f, cabinet.viewport.getHeight() * .5f};
    bool centredExtremes = true, signedDrag = true, pinnedTerminals = true;
    for (const auto scale : {.01f, .1f, 1.f, 2.f}) for (const auto* id : {"FX", "FX_FAR"})
    {
        auto* targetCard = cabinet.card(id); auto state = cabinet.contextCameraState();
        const auto worldCentre = targetCard->getBounds().getCentre().toFloat();
        state.scale = scale; state.view = worldCentre * scale - centre;
        state.overview = state.eligible = state.pending = state.animated = false;
        cabinet.restoreContextCamera(state);
        const auto shown = cabinet.viewport.getLocalPoint(targetCard, targetCard->getLocalBounds().getCentre().toFloat());
        const auto worldVisible = cabinet.nodeVisibleWorldBounds();
        centredExtremes &= shown.getDistanceFrom(centre) < .05f
            && (worldVisible.getCentre() - worldCentre).getDistanceFromOrigin() * scale < .05f
            && std::abs(worldVisible.getWidth() * scale - cabinet.viewport.getWidth()) < .05f
            && std::abs(worldVisible.getHeight() * scale - cabinet.viewport.getHeight()) < .05f
            && cabinet.nodeCameraPosition().getDistanceFrom(state.view) < .05f;
        // At tiny scale the unscaled physical jacks cover the whole shell;
        // pan on actual empty canvas instead of synthesising a protected hit.
        const juce::Point<float> dragFrom{cabinet.viewport.getWidth() - 24.f, 24.f};
        const auto dragTo = dragFrom.translated(-32.f, -20.f), camera = cabinet.nodeCameraPosition();
        auto* background = cabinet.viewport.getComponentAt(dragFrom.roundToInt());
        if (background)
        {
            cabinet.mouseDown(eventAt(*background, dragFrom, juce::ModifierKeys::middleButtonModifier));
            cabinet.mouseDrag(eventAt(*background, dragTo, juce::ModifierKeys::middleButtonModifier));
            cabinet.mouseUp(eventAt(*background, dragTo));
        }
        signedDrag &= cabinet.nodeCameraPosition().getDistanceFrom(camera.translated(32.f, 20.f)) < .05f
            && cabinet.viewport.getLocalPoint(targetCard, targetCard->getLocalBounds().getCentre().toFloat()).getDistanceFrom(shown.translated(-32.f, -20.f)) < .05f
            && cabinet.viewport.getViewPosition().isOrigin();
        pinnedTerminals &= cabinet.card("INPUT")->getBounds() == fixedInput && cabinet.card("OUTPUT")->getBounds() == fixedOutput
            && cabinet.getLocalBounds().contains(cabinet.getLocalArea(cabinet.card("INPUT"), cabinet.card("INPUT")->getLocalBounds()))
            && cabinet.getLocalBounds().contains(cabinet.getLocalArea(cabinet.card("OUTPUT"), cabinet.card("OUTPUT")->getLocalBounds()))
            && fixedInput.getY() == cabinet.viewport.getY() && fixedOutput.getY() == cabinet.viewport.getY()
            && fixedInput.getHeight() == cabinet.viewport.getHeight() && fixedOutput.getHeight() == cabinet.viewport.getHeight();
    }
    check("origin and 16384 world machines centre through real projections at .01 .1 1 and 2x", centredExtremes);
    check("middle drag moves both world extremes by the exact screen delta without physical viewport scrolling", signedDrag);
    cabinet.setReducedCameraMotion(false);
    auto retargetState = cabinet.contextCameraState(); retargetState.scale = .1f; retargetState.view = {-71.25f, -29.5f};
    cabinet.restoreContextCamera(retargetState);
    bool retargetAnchored = true, continuousRetarget = true;
    for (const auto edge : {juce::Point<float>{2.f, 2.f}, juce::Point<float>{cabinet.viewport.getWidth() - 2.f, cabinet.viewport.getHeight() - 2.f},
                           juce::Point<float>{2.f, cabinet.viewport.getHeight() - 2.f}})
    {
        const auto edgeScale = cabinet.nodeViewScale(); const auto edgePan = cabinet.nodeCameraPosition();
        const auto edgeWorld = (edgePan + edge) / edgeScale;
        wheel.deltaY = .06f;
        cabinet.viewport.mouseWheelMove(eventAt(cabinet.workspace, edge), wheel);
        continuousRetarget &= cabinet.nodeCameraAnimating() && cabinet.nodeViewScale() == edgeScale && cabinet.nodeCameraPosition() == edgePan;
        for (int sample = 0; sample < 3; ++sample)
        {
            juce::Thread::sleep(16); juce::Timer::callPendingTimersSynchronously();
            retargetAnchored &= (edgeWorld * cabinet.nodeViewScale() - cabinet.nodeCameraPosition()).getDistanceFrom(edge) < .05f
                && cabinet.viewport.getLocalPoint(&cabinet.workspace, edgeWorld).getDistanceFrom(edge) < .05f;
        }
    }
    for (int sample = 0; sample < 16 && cabinet.nodeCameraAnimating(); ++sample)
    { juce::Thread::sleep(16); juce::Timer::callPendingTimersSynchronously(); }
    check("continuous wheel retarget at visible edges starts from the presented camera and holds each new anchor",
        continuousRetarget && retargetAnchored && !cabinet.nodeCameraAnimating());
    bool signedPresentationOnly = pinnedTerminals; size_t signedValue = 0;
    for (size_t i = 0; i < cabinet.cards.size(); ++i)
    {
        const auto& card = cabinet.cards[i]; signedPresentationOnly &= card->getBounds() == signedWorld[i]
            && cabinet.position(card->state.id) == signedPositions[i];
        for (const auto value : {card->gain.getValue(), card->pan.getValue(), card->hostMix.getValue()}) signedPresentationOnly &= value == signedValues[signedValue++];
    }
    check("signed camera samples retain fixed complete terminals world bounds routes parameters and layout count", signedPresentationOnly
        && cabinet.nodeLayoutCount() == signedLayouts && cabinet.patchPanel.connections() == cables && commands == 0);
    cabinet.setNodeCameraPosition({-123.25f, 47.625f}); const auto captured = view.captureViewState();
    cabinet.setNodeOverview(false); cabinet.setNodeCameraPosition({800.f, 500.f}); view.restoreViewState(captured);
    check("WorkerMixer view state restores signed fractional pan and nonnative scale", captured.nodeCameraCaptured
        && cabinet.nodeCameraPosition() == captured.nodeCamera.view && cabinet.nodeViewScale() == captured.nodeCamera.scale
        && cabinet.nodeCameraPosition() == juce::Point<float>(-123.25f, 47.625f) && cabinet.nodeViewScale() < 1.f);
    wheel.deltaY = 1.f;
    for (int i = 0; i < 4 && cabinet.contextCameraState().target < 2.f; ++i)
        cabinet.viewport.wheel(eventAt(cabinet.workspace, cursor), wheel);
    const auto beforeExtraNotch = cabinet.contextCameraState();
    const bool extraNotch = cabinet.viewport.wheel(eventAt(cabinet.workspace, cursor.translated(12.f, 10.f)), wheel);
    const auto afterExtraNotch = cabinet.contextCameraState();
    check("extra wheel input at the zoom limit preserves the active animation and its pointer anchor",
        extraNotch && cabinet.nodeCameraAnimating() && beforeExtraNotch.target == 2.f
        && afterExtraNotch.target == beforeExtraNotch.target && afterExtraNotch.to == beforeExtraNotch.to);
    int gainEdits = 0; cabinet.actions.gain = [&](const auto&, float) { ++gainEdits; };
    cabinet.setMixerView(true, false); auto* output = cabinet.card("OUTPUT");
    const auto gainBefore = output->gain.getValue();
    output->gain.setValue(gainBefore - 1., juce::sendNotificationSync);
    check("mixer audio fader remains a real gain control", output->gain.getSliderStyle() == juce::Slider::LinearVertical && gainEdits == 1);
    check("mixer wheel navigates without changing node scale", cabinet.viewport.wheel(eventAt(cabinet.workspace, cursor), wheel) && cabinet.nodeViewScale() == 1.f);
    auto mixerEndpoints = endpoints;
    for (int lane = 0; lane < 8; ++lane)
    {
        SignalCabinet::Endpoint endpoint; endpoint.id = "CHANNEL_" + juce::String(lane); endpoint.name = endpoint.id;
        endpoint.kind = PatchGraph::Kind::mixer; endpoint.lane = lane; endpoint.confirmed = endpoint.gainAvailable = true;
        mixerEndpoints.push_back(endpoint);
    }
    cabinet.configure(mixerEndpoints, cables, true, false); cabinet.viewport.setViewPosition(100, 0);
    const auto pinnedInput = cabinet.card("INPUT")->getBounds(), pinnedOutput = cabinet.card("OUTPUT")->getBounds();
    auto* channel = cabinet.card("CHANNEL_2");
    const auto mixerPoint = cabinet.viewport.getLocalPoint(channel, juce::Point<float>{8, 80});
    const auto mixerStart = cabinet.viewport.getViewPosition();
    cabinet.mouseDown(eventAt(*channel, mixerPoint, juce::ModifierKeys::leftButtonModifier));
    cabinet.mouseDrag(eventAt(*channel, mixerPoint.translated(-40, 0), juce::ModifierKeys::leftButtonModifier));
    cabinet.mouseUp(eventAt(*channel, mixerPoint.translated(-48, 0)));
    check("mixer channel drag tracks the horizontal release point with fixed input and output", cabinet.viewport.getViewPosition() == mixerStart.translated(48, 0)
        && cabinet.card("INPUT")->getBounds() == pinnedInput && cabinet.card("OUTPUT")->getBounds() == pinnedOutput);
    wheel.deltaX = -.2f; wheel.deltaY = 0.f; const auto mixerWheelStart = cabinet.viewport.getViewPosition();
    check("mixer trackpad wheel moves strip bank without navigation sliders", cabinet.viewport.wheel(eventAt(cabinet.workspace, cursor), wheel)
        && cabinet.viewport.getViewPosition() == mixerWheelStart.translated(64, 0)
        && !cabinet.viewport.getHorizontalScrollBar().isVisible() && !cabinet.viewport.getVerticalScrollBar().isVisible());
    check("mixer gain fader rejects navigation-wheel capture", !cabinet.viewport.wheel(eventAt(channel->gain, cursor), wheel));
    auto* visibleChannel = cabinet.card("CHANNEL_3");
    const auto currentBank = cabinet.viewport.getViewArea();
    const bool keptBank = currentBank.contains(visibleChannel->getBounds())
        && cabinet.revealEndpoint("CHANNEL_3") && cabinet.viewport.getViewArea() == currentBank;
    auto* distantChannel = cabinet.card("CHANNEL_6");
    const int scrollNeeded = distantChannel->getRight() - currentBank.getWidth();
    check("mixer selection keeps visible channels still and scrolls just enough to reveal distant channels",
        keptBank && scrollNeeded > currentBank.getX() && cabinet.revealEndpoint("CHANNEL_6")
        && cabinet.viewport.getViewPositionX() == scrollNeeded
        && cabinet.viewport.getViewArea().contains(distantChannel->getBounds()));
    cabinet.select("OUTPUT");
    const auto mixerScroll = cabinet.viewport.getViewPositionX();
    cabinet.setMixerView(false);
    const bool openedNodes = !cabinet.isMixerView();
    cabinet.setMixerView(true);
    check("view switches retain the horizontal mixer position when returning to OUTPUT",
        mixerScroll > 0 && openedNodes && cabinet.isMixerView() && cabinet.selection() == "OUTPUT"
        && cabinet.viewport.getViewPositionX() == mixerScroll);
    cabinet.setMixerView(false);
    cabinet.select("CHANNEL_1");
    cabinet.setMixerView(true);
    check("a newly selected node channel is revealed from the retained mixer position",
        cabinet.isMixerView() && cabinet.selection() == "CHANNEL_1"
        && cabinet.viewport.getViewArea().contains(cabinet.card("CHANNEL_1")->getBounds()));
    cabinet.configure(endpoints, cables, true, false); cabinet.setMixerView(false, false); cabinet.setNodeOverview(true);
    check("camera gestures preserve every real cable and issue no worker command", cabinet.patchPanel.connections() == cables && commands == 0);
    {
        SignalCabinet firstUse; firstUse.setSize(1004, 600); firstUse.configure(endpoints, cables, true, false);
        check("first cabinet selection prefers the existing OUTPUT over INPUT", firstUse.selection() == "OUTPUT");
        firstUse.setMixerView(true);
        check("first mixer opens the actual OUTPUT insert rack", firstUse.selectedMixerChannel() == "OUTPUT"
            && firstUse.deskProjection().output.inserts == std::vector<juce::String>{"FX", "FX_FAR"}
            && firstUse.card("FX")->isVisible() && firstUse.card("FX")->face == SignalCabinet::Card::Face::insert);
        firstUse.select("INPUT"); firstUse.configure(endpoints, cables, true, false);
        check("explicit INPUT selection survives a cabinet refresh", firstUse.selection() == "INPUT" && firstUse.selectedMixerChannel() == "INPUT");
        firstUse.configure({endpoints[1], endpoints[3]}, {}, false, false);
        check("a removed selection falls back to the surviving OUTPUT", firstUse.selection() == "OUTPUT");
    }
    const auto fullWidth = cabinet.viewport.getWidth();
    check("NODE starts with machine information collapsed and more canvas", !cabinet.nodeInspectorVisible()
        && cabinet.viewport.getX() == cabinet.card("INPUT")->getRight() + 8
        && cabinet.viewport.getRight() == cabinet.card("OUTPUT")->getX() - 8);
    cabinet.focusCard("FX_FAR");
    const auto beforeInformationScale = cabinet.nodeViewScale();
    const auto beforeInformationCentre = (cabinet.nodeCameraPosition()
        + juce::Point<float>{cabinet.viewport.getWidth() * .5f, cabinet.viewport.getHeight() * .5f}) / beforeInformationScale;
    std::vector<juce::Point<int>> beforeInformationPositions;
    std::vector<double> beforeInformationValues;
    for (const auto& card : cabinet.cards)
    {
        beforeInformationPositions.push_back(cabinet.position(card->state.id));
        beforeInformationValues.push_back(card->gain.getValue());
        beforeInformationValues.push_back(card->pan.getValue());
        beforeInformationValues.push_back(card->hostMix.getValue());
    }
    const auto editsBeforeInformation = gainEdits;
    cabinet.setNodeInspectorVisible(true);
    const auto afterInformationCentre = (cabinet.nodeCameraPosition()
        + juce::Point<float>{cabinet.viewport.getWidth() * .5f, cabinet.viewport.getHeight() * .5f}) / cabinet.nodeViewScale();
    check("expanding machine information preserves zoom and centre anchor", cabinet.nodeInspectorVisible()
        && cabinet.viewport.getWidth() == fullWidth - 228 && cabinet.nodeViewScale() == beforeInformationScale
        && afterInformationCentre.getDistanceFrom(beforeInformationCentre) <= 2.f);
    bool socketsFollowViewport = true; int visibleMachineSockets = 0;
    for (const auto& socket : cabinet.patchPanel.ports())
    {
        // Offscreen ports intentionally project to reveal markers at an edge.
        // Compare actual visible jacks, with a real machine in the viewport.
        if (!socket.visible) continue;
        const auto* owner = cabinet.card(socket.machine);
        const auto shown = cabinet.patchPanel.getLocalPoint(owner, owner->socket(socket.output, socket.channel, socket.port));
        socketsFollowViewport &= shown.getDistanceFrom(socket.point) <= .05f;
        if (!SignalCabinet::isTerminal(owner->state)) ++visibleMachineSockets;
    }
    check("machine information toggle keeps visible machine sockets aligned to their actual jacks", socketsFollowViewport && visibleMachineSockets > 0);
    cabinet.setNodeOverview(true);
    const auto fitWithInformation = cabinet.nodeViewScale(); const bool fitWithInformationVisible = allVisible();
    const bool keyboardCollapsedInformation = cabinet.keyPressed(juce::KeyPress('i'));
    check("machine information keyboard toggle refits the whole graph into the wider canvas", keyboardCollapsedInformation
        && !cabinet.nodeInspectorVisible() && cabinet.viewport.getWidth() == fullWidth && fitWithInformationVisible
        && allVisible() && cabinet.nodeViewScale() >= fitWithInformation);
    bool presentationOnly = true; size_t value = 0;
    for (size_t i = 0; i < cabinet.cards.size(); ++i)
    {
        const auto& card = cabinet.cards[i];
        presentationOnly &= cabinet.position(card->state.id) == beforeInformationPositions[i];
        for (const auto current : {card->gain.getValue(), card->pan.getValue(), card->hostMix.getValue()})
            presentationOnly &= current == beforeInformationValues[value++];
    }
    check("machine information changes preserve graph positions cables and audio control values", presentationOnly
        && cabinet.patchPanel.connections() == cables && gainEdits == editsBeforeInformation && commands == 0);
    const auto farBeforeArrange = cabinet.position("FX_FAR");
    cabinet.setNodeOverview(false);
    cabinet.setNodeCameraPosition({-8000.f, -6000.f});
    const bool arrangedAndVisible = cabinet.arrangeMachines() && cabinet.isNodeOverview() && allVisible()
        && cabinet.position("FX_FAR") != farBeforeArrange;
    cabinet.setNodeOverview(false);
    cabinet.setNodeCameraPosition({-8000.f, -6000.f});
    check("arrange and restore bring the whole rack back into view without rewiring",
        arrangedAndVisible && cabinet.arrangeMachines() && cabinet.isNodeOverview() && allVisible()
        && cabinet.position("FX_FAR") == farBeforeArrange && cabinet.patchPanel.connections() == cables);
    if (evidence != juce::File())
    {
        evidence.createDirectory();
        check("production camera component snapshot writes", view.screenshot(evidence.getChildFile("camera-all-1040.png")).isEmpty());
    }
    {
        WorkerMixer rackView({});
        rackView.setWorkspaceNavigationExternal(true);
        rackView.setSize(1040, 480);
        auto& desk = rackView.cabinet;
        std::vector<SignalCabinet::Endpoint> chain{endpoints.front(), endpoints.back()};
        std::vector<MonoPatchPanel::Cable> routes;
        juce::String upstream = "INPUT";
        const auto connect = [&](const juce::String& from, const juce::String& to)
        { for (int channel = 0; channel < 2; ++channel) routes.push_back({from, to, channel, channel, 0}); };
        for (int slot = 0; slot < int(control::maxSlots); ++slot)
        {
            auto fx = endpoints[1];
            fx.id = "RACK-FX-" + juce::String(slot);
            fx.slot = slot; fx.lane = -1; fx.hostMixAvailable = fx.bypassAvailable = true;
            fx.hostMix = .5f;
            connect(upstream, fx.id);
            upstream = fx.id;
            chain.push_back(fx);
        }
        connect(upstream, "OUTPUT");
        desk.configure(chain, routes, false, false);
        rackView.setMixerView(true);
        desk.select("OUTPUT");
        rackView.setVisible(true);
        rackView.addToDesktop(0);
        auto* first = desk.card("RACK-FX-0");
        auto* rack = first ? first->findParentComponentOfClass<SignalCabinet::WorkspaceViewport>() : nullptr;
        auto* last = desk.card("RACK-FX-" + juce::String(int(control::maxSlots) - 1));
        if (last && rack)
        {
            rack->setViewPosition(0, 0);
            const auto bankPosition = desk.viewport.getViewPosition();
            const bool startsOffscreen = !rack->getViewArea().intersects(last->getBounds());
            last->focusGained(juce::Component::focusChangedByMouseClick);
            const bool pointerKeepsPosition = rack->getViewPositionY() == 0;
            last->focusGained(juce::Component::focusChangedByTabKey);
            check("tab to an offscreen machine reveals its rack row without scrolling the channel bank",
                startsOffscreen && pointerKeepsPosition && rack->getViewPositionY() > 0
                && rack->getViewArea().intersects(last->getBounds()) && desk.viewport.getViewPosition() == bankPosition);
        }
        else check("tab to an offscreen machine reveals its rack row without scrolling the channel bank", false);
        int mixEdits = 0;
        desk.actions.hostMix = [&](const juce::String& id, float) { if (id == "RACK-FX-0") ++mixEdits; };
        const auto event = [](juce::Component& target, juce::Component& listener, juce::ModifierKeys mods)
        {
            const auto point = listener.getLocalPoint(&target, target.getLocalBounds().getCentre()).toFloat();
            const auto now = juce::Time::getCurrentTime();
            return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, mods,
                0, 0, 0, 0, 0, &listener, &target, now, point, now, 1, false);
        };
        const juce::MouseWheelDetails detent{0, -.234375f, false, false, false};
        desk.setMachineEditingContext(true);
        if (rack)
        {
            rack->setViewPosition(0, 0);
            const auto bank = desk.viewport.getViewPosition();
            const auto overRack = desk.viewport.getLocalPoint(rack, rack->getLocalBounds().getCentre().toFloat());
            const auto* input = desk.card("INPUT");
            const auto overInput = desk.viewport.getLocalPoint(input, input->getLocalBounds().getCentre().toFloat());
            const bool verticalOverRack = desk.contextCameraWheel(overRack, detent, {});
            const auto scrolled = rack->getViewPositionY();
            const bool verticalOverInput = desk.contextCameraWheel(overInput, detent, {});
            rack->setViewPosition(0, 100000);
            const bool atRackEnd = desk.contextCameraWheel(overRack, detent, {});
            check("drawer wheel scrolls the rack under the pointer and passes other vertical gestures to the outer view",
                verticalOverRack && scrolled > 0 && !verticalOverInput && !atRackEnd && desk.viewport.getViewPosition() == bank
                && desk.patchPanel.connections() == routes);
        }
        else check("drawer wheel scrolls the rack under the pointer and passes other vertical gestures to the outer view", false);
        desk.setMachineEditingContext(false);
        const auto beginScroll = [&]
        {
            if (!rack || !rack->isShowing() || !rack->getVerticalScrollBar().isVisible()) return false;
            rack->setViewPosition(0, 0);
            rack->mouseWheelMove(event(*rack, *rack, {}), detent);
            return rack->wheelMotionActive();
        };
        const bool scrollingBeforePress = beginScroll();
        const int pressPosition = rack ? rack->getViewPositionY() : -1;
        if (first) desk.mouseDown(event(first->bypass, desk, juce::ModifierKeys::leftButtonModifier));
        juce::Timer::callPendingTimersSynchronously();
        check("pressing an insert without a focus change stops rack motion at the current position",
            scrollingBeforePress && !rack->wheelMotionActive() && rack->getViewPositionY() == pressPosition
            && !first->bypass.getToggleState() && desk.selection() == "OUTPUT" && mixEdits == 0);
        if (first) first->utilities.onClick();
        const bool scrollingBeforeEdit = beginScroll();
        const int editPosition = rack ? rack->getViewPositionY() : -1;
        if (first && first->hostMix.isShowing())
            first->hostMix.mouseWheelMove(event(first->hostMix, first->hostMix, juce::ModifierKeys::commandModifier), detent);
        juce::Timer::callPendingTimersSynchronously();
        check("modifier wheel edits the visible knob without leaving rack motion running",
            scrollingBeforeEdit && !rack->wheelMotionActive() && rack->getViewPositionY() == editPosition
            && mixEdits == 1 && desk.patchPanel.connections() == routes);
        rackView.setVisible(false);
        rackView.removeFromDesktop();
    }
    auto* result = new juce::DynamicObject; result->setProperty("cases", juce::var(cases)); result->setProperty("failed", failed);
    result->setProperty("scope", "Production cabinet event callbacks and synchronous Timer delivery with synthetic endpoints; no OS mouse injection, DWM frame time, actual worker or audio proof.");
    return juce::var(result);
}
juce::var WorkerMixer::offlineMachineChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases; int failed = 0, commands = 0;
    const auto check = [&](const char* name, bool ok)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", ok);
        cases.add(juce::var(row)); failed += !ok;
    };
    topology::Snapshot topology; topology.workerPid = GetCurrentProcessId(); topology.workerCreated = 1;
    topology.explicitRouting = true; topology.baseSampleRate = 48000; topology.oversamplingFactor = 1;
    topology.endpoints = {{"INPUT","INPUT",-2,-1,PatchGraph::Kind::source,0},
        {"CHANNEL","CHANNEL",0,-1,PatchGraph::Kind::mixer,8}, {"MIX","MIX",-2,-1,PatchGraph::Kind::mixer,8},
        {"OUTPUT","OUTPUT",-1,-1,PatchGraph::Kind::sink,1}, {"OFFLINE","Offline CLAP",0,0,PatchGraph::Kind::processor,1,false,true}};
    topology.connections = {{"INPUT",0,"OFFLINE",0,0},{"INPUT",1,"OFFLINE",1,0},{"OFFLINE",0,"OUTPUT",0,0},{"OFFLINE",1,"OUTPUT",1,0}};
    control::Snapshot state{}; state.revision = 1; state.laneCount = 1; state.lanes[0].slotCount = 1;
    state.lanes[0].slots[0].hostMix = .625f; state.lanes[0].slots[0].gainDb = -7.5f;
    juce::String("Offline CLAP").copyToUTF8(state.lanes[0].slots[0].name, int(control::nameBytes));
    control::Command lastCommand{};
    WorkerMixer view([&](control::Command command) { ++commands; lastCommand = command; return true; }); view.setSize(1040, 760);
    check("prepared offline metadata and synthetic control snapshot validate", topology::validatePreparedTopology(topology).isEmpty() && !control::validateSnapshot(state));
    const auto folder = evidence.getChildFile("topology"); folder.createDirectory();
    const auto written = topology::writePreparedTopology(folder,topology); topology::Snapshot roundtrip; juce::String readError;
    check("immutable prepared receipt round trips explicit offline display state", written.isEmpty()
        && topology::readPreparedTopology(topology::preparedTopologyFile(folder),topology.workerPid,topology.workerCreated,roundtrip,readError)
        && roundtrip.endpoints.back().offlineExcluded);
    check("legacy prepared receipt without input bindings round trips unchanged", written.isEmpty()
        && roundtrip.endpoints.size() == topology.endpoints.size()
        && std::all_of(roundtrip.endpoints.begin(),roundtrip.endpoints.end(),[](const auto& endpoint) { return endpoint.inputEndpoint.isEmpty(); }));
    auto malformed = juce::JSON::parse(topology::preparedTopologyFile(folder).loadFileAsString());
    malformed["endpoints"][4].getDynamicObject()->setProperty("offlineExcluded","true");
    const auto badFile=folder.getChildFile("malformed.json"); badFile.replaceWithText(juce::JSON::toString(malformed));
    check("prepared receipt rejects textual offline flag", !topology::readPreparedTopology(badFile,topology.workerPid,topology.workerCreated,roundtrip,readError));
    malformed["endpoints"][4].getDynamicObject()->removeProperty("offlineExcluded");
    const auto legacyFile=folder.getChildFile("legacy.json"); legacyFile.replaceWithText(juce::JSON::toString(malformed));
    check("legacy prepared receipt remains explicitly nonexcluded", topology::readPreparedTopology(legacyFile,topology.workerPid,topology.workerCreated,roundtrip,readError)
        && !roundtrip.endpoints.back().offlineExcluded);
    view.setTopology(topology); view.update(state, true, 0, {});
    auto* card = view.cabinet.card("OFFLINE");
    check("running cabinet displays explicit exclusion instead of healthy processor", card && card->state.confirmed && card->state.offlineExcluded
        && card->state.status == u("已停用 · 直通") && !card->state.bypassAvailable && !card->state.hostMixAvailable && !card->state.editable);
    view.endpointCommand("OFFLINE",control::Op::bypass,1); view.endpointCommand("OFFLINE",control::Op::hostMix,.25); view.endpointCommand("OFFLINE",control::Op::editor,1);
    check("excluded bypass MIX and editor cannot submit stale UI commands", commands == 0);
    view.endpointCommand("OFFLINE",control::Op::gainDb,-9);
    check("excluded machine retains real live output trim control", commands == 1);
    check("running offline NODE renders", view.screenshot(evidence.getChildFile("worker-offline-node.png")).isEmpty());
    view.cabinet.setMixerView(true); view.resized();
    card = view.cabinet.card("OFFLINE");
    check("MIXER offline status is actually visible beside the retained trim", card && card->lamp.isVisible()
        && card->lamp.getWidth() > 100 && card->getLocalBounds().contains(card->lamp.getBounds()));
    check("running offline MIXER renders", view.screenshot(evidence.getChildFile("worker-offline-mixer.png")).isEmpty());
    // Synthetic prepared discovery only: exercise the real receipt and live
    // cabinet consumers without claiming an actual worker or audio execution.
    auto inputTopology = topology;
    const juce::String inputId = "11111111-2222-4333-8444-555555555555";
    inputTopology.endpoints[1].inputEndpoint = inputId;
    inputTopology.endpoints[4].id = "FX"; inputTopology.endpoints[4].displayName = "Synthetic FX";
    inputTopology.endpoints[4].offlineExcluded = false;
    inputTopology.endpoints.push_back({inputId,"CHANNEL INPUT",-2,-1,PatchGraph::Kind::mixer,8});
    inputTopology.connections.clear();
    for (int channel = 0; channel < 2; ++channel)
    {
        inputTopology.connections.push_back({"INPUT",channel,inputId,channel,0});
        inputTopology.connections.push_back({inputId,channel,"FX",channel,0});
        inputTopology.connections.push_back({"FX",channel,"CHANNEL",channel,0});
        inputTopology.connections.push_back({"CHANNEL",channel,"MIX",channel,0});
        inputTopology.connections.push_back({"MIX",channel,"OUTPUT",channel,0});
    }
    const auto inputFolder = evidence.getChildFile("input-sum-topology"); inputFolder.createDirectory();
    const auto inputWritten = topology::writePreparedTopology(inputFolder,inputTopology);
    topology::Snapshot inputRoundtrip;
    const bool inputRead = inputWritten.isEmpty() && topology::readPreparedTopology(topology::preparedTopologyFile(inputFolder),
        inputTopology.workerPid,inputTopology.workerCreated,inputRoundtrip,readError);
    check("synthetic channel input binding round trips through immutable prepared receipt", inputRead
        && inputRoundtrip.endpoints.size() == 6 && inputRoundtrip.endpoints[1].inputEndpoint == inputId
        && inputRoundtrip.endpoints.back().id == inputId && inputRoundtrip.connections == inputTopology.connections);
    const auto inputReceipt = juce::JSON::parse(topology::preparedTopologyFile(inputFolder).loadFileAsString());
    bool optionalOnly = inputRead && inputReceipt["endpoints"][1]["inputEndpoint"].toString() == inputId;
    if (const auto* records = inputReceipt["endpoints"].getArray())
    {
        for (int index = 0; index < records->size(); ++index)
            if (index != 1) optionalOnly &= !records->getReference(index).hasProperty("inputEndpoint");
    }
    else optionalOnly = false;
    check("prepared writer emits inputEndpoint only for its channel owner", optionalOnly);
    int bindingCase = 0;
    const auto rejectInputReceipt = [&](const char* name, const juce::var& receipt)
    {
        const auto path = inputFolder.getChildFile("malformed-input-binding-" + juce::String(++bindingCase) + ".json");
        const bool saved = path.replaceWithText(juce::JSON::toString(receipt));
        topology::Snapshot rejected;
        check(name, saved && !topology::readPreparedTopology(path,inputTopology.workerPid,inputTopology.workerCreated,rejected,readError));
    };
    if (inputRead)
    {
        auto invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->setProperty("inputEndpoint",7);
        rejectInputReceipt("prepared reader rejects numeric input binding",invalid);
        invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->setProperty("inputEndpoint","");
        rejectInputReceipt("prepared reader rejects explicitly empty input binding",invalid);
        invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->setProperty("inputEndpoint","UNKNOWN");
        rejectInputReceipt("prepared reader rejects unknown input endpoint",invalid);
        invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->removeProperty("inputEndpoint");
        rejectInputReceipt("prepared reader rejects orphan input SUM",invalid);
        invalid = inputReceipt.clone(); auto* duplicate = new juce::DynamicObject;
        duplicate->setProperty("id","CHANNEL2"); duplicate->setProperty("displayName","CHANNEL2");
        duplicate->setProperty("lane",1); duplicate->setProperty("slot",-1); duplicate->setProperty("kind",int(PatchGraph::Kind::mixer));
        duplicate->setProperty("inputPorts",8); duplicate->setProperty("inputEndpoint",inputId);
        invalid["endpoints"].getArray()->add(juce::var(duplicate));
        rejectInputReceipt("prepared reader rejects duplicate channel ownership of one input SUM",invalid);
        for (const int ownerIndex : {0,2,3,4,5})
        {
            invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->removeProperty("inputEndpoint");
            invalid["endpoints"][ownerIndex].getDynamicObject()->setProperty("inputEndpoint",inputId);
            rejectInputReceipt(("prepared reader rejects nonchannel input owner " + invalid["endpoints"][ownerIndex]["id"].toString()).toRawUTF8(),invalid);
        }
        for (const auto* target : {"INPUT","OUTPUT","MIX","FX","CHANNEL"})
        {
            invalid = inputReceipt.clone(); invalid["endpoints"][1].getDynamicObject()->setProperty("inputEndpoint",target);
            rejectInputReceipt(("prepared reader rejects wrong input target role " + juce::String(target)).toRawUTF8(),invalid);
        }
        invalid = inputReceipt.clone(); invalid.getDynamicObject()->setProperty("explicitRouting",false);
        rejectInputReceipt("prepared reader rejects input binding without explicit routing",invalid);
        invalid = inputReceipt.clone(); invalid["endpoints"][5].getDynamicObject()->setProperty("inputPorts",1);
        rejectInputReceipt("prepared reader rejects input SUM with wrong port capacity",invalid);
    }
    else check("malformed input binding cases require a valid receipt fixture",false);
    view.setTopology(inputRoundtrip); view.update(state,true,0,{});
    auto* inputCard = view.cabinet.card(inputId);
    auto* channelCard = view.cabinet.card("CHANNEL");
    check("synthetic live cabinet preserves real SUM identity and channel binding", inputCard && channelCard
        && inputCard->state.confirmed && channelCard->state.confirmed && channelCard->state.inputEndpoint == inputId
        && inputCard->state.name == "CHANNEL INPUT" && !inputCard->state.gainAvailable
        && !inputCard->state.muteAvailable && !inputCard->state.soloAvailable);
    const int beforeSumCommands = commands;
    view.endpointCommand(inputId,control::Op::gainDb,-6); view.endpointCommand(inputId,control::Op::mute,1);
    view.endpointCommand(inputId,control::Op::solo,1); view.endpointCommand(inputId,control::Op::pan,.5);
    view.endpointCommand(inputId,control::Op::channelAudition,1);
    check("pure input SUM cannot submit gain mute solo pan or audition commands",commands == beforeSumCommands);
    view.cabinet.setMixerView(true); view.cabinet.select("CHANNEL"); view.resized();
    const auto* strip = view.cabinet.deskProjection().strip("CHANNEL");
    auto* fxCard = view.cabinet.card("FX"); inputCard = view.cabinet.card(inputId); channelCard = view.cabinet.card("CHANNEL");
    check("live cabinet folds actual SUM to FX to channel wiring into its channel strip",strip && !strip->complex
        && strip->inputEndpoint == inputId && strip->inserts == std::vector<juce::String>{"FX"}
        && inputCard && !inputCard->isVisible() && fxCard && fxCard->isVisible()
        && fxCard->face == SignalCabinet::Card::Face::insert && channelCard && channelCard->isVisible());
    bool realSumSocket = false, realChannelSocket = false;
    for (const auto& socket : view.cabinet.deskPatchPanel.ports())
    {
        realSumSocket |= socket.machine == inputId && !socket.output && socket.port == 0;
        realChannelSocket |= socket.machine == "CHANNEL" && socket.output;
    }
    check("folded cabinet patch sockets retain actual input SUM and fader endpoint IDs",realSumSocket && realChannelSocket);
    if (channelCard) channelCard->gain.setValue(-6,juce::sendNotificationSync);
    check("folded channel fader still submits its original lane gain command",commands == beforeSumCommands + 1
        && lastCommand.op == control::Op::gainDb && lastCommand.lane == 0 && lastCommand.slot == 0 && lastCommand.value == -6);
    check("synthetic live input SUM cabinet renders without actual worker or audio",view.screenshot(evidence.getChildFile("worker-input-sum-mixer.png")).isEmpty());
    auto* report = new juce::DynamicObject; report->setProperty("count", cases.size()); report->setProperty("failed", failed); report->setProperty("cases", cases);
    report->setProperty("scope", "Synthetic immutable topology and control snapshot through production component; no actual worker, IPC or audio stream.");
    return juce::var(report);
}
void WorkerMixer::setTopology(const topology::Snapshot& value)
{
    const bool workerChanged = wiring.workerPid != value.workerPid || wiring.workerCreated != value.workerCreated;
    if (workerChanged) signalMeterRevision = 0;
    signalTopologyReady = false;presentationReady=false;
    wiring = topology::validatePreparedTopology(value).isEmpty() ? value : topology::Snapshot{};
    cabinet.setSendMetadata(wiring.presentation["sends"]);
    // Mirror the DSP's node ancestry, including indirect and one-channel paths.
    // This receipt changes on the message thread, never in audio callbacks.
    outputLaneMask = 0;
    std::vector<juce::String> ancestors{"OUTPUT"};
    for (size_t ancestryIndex = 0; ancestryIndex < ancestors.size(); ++ancestryIndex)
        for (const auto& cable : wiring.connections)
            if (cable.destination == ancestors[ancestryIndex]
                && std::find(ancestors.begin(), ancestors.end(), cable.source) == ancestors.end())
                ancestors.push_back(cable.source);
    for (const auto& endpoint : wiring.endpoints)
        if (endpoint.slot < 0 && endpoint.lane >= 0 && endpoint.lane < int(control::maxLanes)
            && std::find(ancestors.begin(), ancestors.end(), endpoint.id) != ancestors.end())
            outputLaneMask |= 1u << uint32_t(endpoint.lane);
    refreshCabinet();
    // A same-shaped replacement can reuse cards. Discard slider snapshots
    // until a normal update binds the controls to this receipt.
    for (auto& card : cabinet.cards)
    {
        card->gain.setSignalPeak(0, false);
        card->state.meterSubscale = false;
        if (workerChanged) card->gainMeterRevision = 0;
    }
    // Seed the saved authored presentation once from this immutable worker
    // receipt. Telemetry updates never pull locally moved machines back.
    cabinet.setMixerView(false, false);
    std::vector<std::pair<juce::String, juce::Point<int>>> savedPositions;
    for (const auto& e : cabinet.endpoints())
    {
        const auto point = wiring.presentation["nodes"][juce::Identifier(e.id)];
        const auto valid = [](const juce::var& coordinate)
        { return (coordinate.isInt() || coordinate.isInt64() || coordinate.isDouble()) && std::isfinite(double(coordinate)) && double(coordinate) >= 0 && double(coordinate) <= 16384; };
        if (point.isObject() && valid(point["x"]) && valid(point["y"])) savedPositions.emplace_back(e.id, juce::Point<int>{int(point["x"]), int(point["y"])});
    }
    cabinet.restorePositions(savedPositions);
    std::vector<juce::String> order;
    if (const auto* ids = wiring.presentation["stripOrder"].getArray(); ids && ids->size() <= PatchGraph::maxNodes)
        for (const auto& id : *ids) if (id.isString() && id.toString().length() <= 96) order.push_back(id.toString());
    cabinet.setStripOrder(order); cabinet.setMixerView(wiring.presentation["mode"].toString() == "mixer", false);
    if (wiring.presentation["nodeLayers"].isArray()) cabinet.restoreNodeLayers(wiring.presentation["nodeLayers"]);
    resized();
    if (onViewLayoutChanged) onViewLayoutChanged();
    // Until the control snapshot matches, the cabinet deliberately has
    // no cables. Framing that temporary layout would crop their fixed-size
    // drop, then freeze the camera as if the first real leads were an edit.
    if (wiring.connections.empty() || (connected && topologyMatches())) cabinet.frameFirstView();
    repaint();
}
bool WorkerMixer::inheritPresentation(juce::var& document, const ViewState& view, const topology::Snapshot& prepared)
{
    if (!document.isObject() || topology::validatePreparedTopology(prepared).isNotEmpty()
        || view.positions.empty() || view.positions.size() > size_t(PatchGraph::maxNodes)
        || view.stripOrder.size() > size_t(PatchGraph::maxNodes)) return false;
    const auto previous = document["cabinetPresentation"];
    if (!previous.isVoid() && !previous.isObject()) return false;
    auto presentation = previous.isObject() ? previous.clone() : juce::var(new juce::DynamicObject());
    if (presentation.hasProperty("mode") && presentation["mode"].toString() != "node" && presentation["mode"].toString() != "mixer") return false;
    if (!presentation["nodes"].isVoid() && !presentation["nodes"].isObject()) return false;
    juce::StringArray known, seen;
    for (const auto& endpoint : prepared.endpoints) known.add(endpoint.id);
    auto nodes = juce::var(new juce::DynamicObject());
    if (auto* old = presentation["nodes"].getDynamicObject()) {
        if (old->getProperties().size() > PatchGraph::maxNodes) return false;
        for (const auto& item : old->getProperties()) if (known.contains(item.name.toString())) {
            if (!item.value.isObject()) return false;
            for (const auto* axis : {"x", "y"}) {
                const auto coordinate = item.value[axis];
                if ((!coordinate.isInt() && !coordinate.isInt64() && !coordinate.isDouble())
                    || !std::isfinite(double(coordinate)) || double(coordinate) < 0 || double(coordinate) > 16384) return false;
            }
            nodes.getDynamicObject()->setProperty(item.name, item.value.clone());
        }
    }
    for (const auto& [id, point] : view.positions) if (known.contains(id)) {
        if (seen.contains(id)) return false;
        seen.add(id);
        auto node = nodes[juce::Identifier(id)].isObject() ? nodes[juce::Identifier(id)].clone() : juce::var(new juce::DynamicObject());
        node.getDynamicObject()->setProperty("x", juce::jlimit(0,16384,point.x));
        node.getDynamicObject()->setProperty("y", juce::jlimit(0,16384,point.y));
        nodes.getDynamicObject()->setProperty(juce::Identifier(id), node);
    }
    if (seen.isEmpty()) return false;
    juce::StringArray ordered; juce::Array<juce::var> order;
    const auto append = [&](const juce::String& id) {
        if (known.contains(id) && !ordered.contains(id)) { ordered.add(id); order.add(id); }
    };
    for (const auto& id : view.stripOrder) append(id);
    if (const auto* old = presentation["stripOrder"].getArray()) for (const auto& id : *old) if (id.isString()) append(id.toString());
    for (const auto& id : known) append(id);
    presentation.getDynamicObject()->setProperty("nodes", nodes);
    presentation.getDynamicObject()->setProperty("stripOrder", order);
    presentation.getDynamicObject()->setProperty("mode", view.mixer ? "mixer" : "node");
    if (juce::JSON::toString(presentation).getNumBytesAsUTF8() > 64 * 1024) return false;
    document.getDynamicObject()->setProperty("cabinetPresentation", presentation);
    return true;
}
WorkerMixer::ViewState WorkerMixer::captureViewState() const
{
    ViewState result; result.mixer = cabinet.isMixerView(); result.overview = cabinet.isNodeOverview();
    result.branches = result.mixer ? cabinet.viewport.getViewPosition() : cabinet.nodeCameraPosition().roundToInt();
    result.nodeCamera = cabinet.contextCameraState(); result.nodeCameraCaptured = true;
    if (result.mixer)
    {
        result.nodeCamera.mixer = false; result.nodeCamera.scale = result.nodeCamera.returnScale;
        result.nodeCamera.view = result.nodeCamera.returnView; result.nodeCamera.animated = false;
    }
    result.selection = cabinet.selection(); result.stripOrder = cabinet.stripOrder();
    for (const auto& e : cabinet.endpoints()) result.positions.emplace_back(e.id, cabinet.position(e.id));
    return result;
}
void WorkerMixer::restoreViewState(const ViewState& state)
{
    cabinet.setMixerView(false, false);
    cabinet.restorePositions(state.positions);
    if (!state.nodeCameraCaptured) cabinet.setNodeOverview(state.overview);
    cabinet.setStripOrder(state.stripOrder);
    const bool removed = state.selection.isNotEmpty() && !cabinet.card(state.selection);
    if (removed) cabinet.setNodeOverview(true);
    cabinet.setMixerView(state.mixer, false);
    if (state.mixer && state.nodeCameraCaptured && cabinet.card(state.nodeCamera.rackOwner))
        cabinet.restoreDeskSelection(state.nodeCamera, state.selection);
    else if (!removed && state.selection.isNotEmpty()) cabinet.select(state.selection);
    if (onViewLayoutChanged) onViewLayoutChanged();
    if (state.nodeCameraCaptured && !removed)
    {
        auto camera = state.nodeCamera;
        camera.overview = state.overview;
        if (state.mixer)
        {
            camera.mixer = true; camera.returnScale = camera.scale; camera.returnView = camera.view;
            camera.scale = 1.f; camera.view = state.branches.toFloat();
        }
        cabinet.restoreContextCamera(camera);
    }
    if (state.mixer) cabinet.viewport.setViewPosition(state.branches);
    else if (!removed && (!state.nodeCameraCaptured || state.branches != state.nodeCamera.view.roundToInt()))
        cabinet.setNodeCameraPosition(state.branches.toFloat());
    // Restoring a draft's return position suppresses the cabinet view callback.
    // An unchanged audio snapshot or host size won't rebuild the footer later.
    layoutReadouts();
    repaint();
}
void WorkerMixer::setMixerView(bool mixer)
{
    cabinet.setMixerView(mixer);
}
bool WorkerMixer::isMixerView() const noexcept
{
    return cabinet.isMixerView();
}
void WorkerMixer::update(const control::Snapshot& state, bool available, size_t pending, const juce::String& error, bool editStopped)
{
    if(refreshing){presentationReady=false;return;}
    const bool valid=!control::validateSnapshot(state),nextConnected=available && valid;
    // Keep the edit entry quiet between acknowledgements of the same pointer gesture.
    const bool holdEditDisabled = nextConnected && pending == 0 && !editStopped && !editRouting.isEnabled()
        && std::any_of(cabinet.cards.begin(), cabinet.cards.end(), [](const auto& card)
        {
            return card->gain.hasActivePrimaryDrag() || card->pan.hasActivePrimaryDrag()
                || card->hostMix.hasActivePrimaryDrag();
        });
    const bool canEdit = editStopped || (nextConnected && pending == 0 && !holdEditDisabled);
    if(presentationReady && valid && nextConnected==connected && lastPending==pending && editRouting.isEnabled()==canEdit
        && lastPresentationError==error && lastEditStopped==editStopped && sameControlPresentation(observed,state))
    {
        // Adopt the latest ACK/snapshot even when it has no visual control delta.
        observed = state;
        if (pending == 0) cabinet.reconcileDeferredSliderValues();
        // This snapshot is already validated and has the same lane and slot
        // metadata as the bound presentation. Topology changes clear the
        // binding, so only signal freshness needs rechecking on this path.
        // Workspace and graph handoffs can unlock the cards without a new
        // audio control value. Only recheck while the empty rack is visible.
        if (listenFirst.isVisible()) refreshFirstEffectMode();
        presentSignalMeters(state, nextConnected && signalTopologyReady && control::signalPeaksCurrent(state));
        return;
    }
    const bool wasConnected = connected, wasReady = signalTopologyReady, hadSnapshot = observed.revision != 0;
    const auto previousMatchStatus = matchStatus;
    const bool wasStoppedEdit = stoppedEditHeader();
    presentationReady=false;refreshing = true; connected = nextConnected;
    if (valid) observed = state;
    lastPending=pending;
    editRouting.setEnabled(canEdit);
    refreshCabinet();
    signalTopologyReady = connected && topologyMatches();
    if (signalTopologyReady) signalMeterRevision = std::max(signalMeterRevision, state.revision);
    editRouting.setTooltip(editStopped
        ? u("编辑已保存的声音组合；保存并返回后，下次启动时使用。不会启动声音或改变默认输出。")
        : u("编辑时继续播放当前机架，点「应用修改」后切换。"));
    juce::String auditionName;
    bool selectedAudition = false;
    for (uint32_t lane = 0; lane < observed.laneCount; ++lane)
        if (observed.lanes[lane].flags & control::channelAuditionFlag)
        {
            selectedAudition = true;
            auditionName = juce::String::fromUTF8(observed.lanes[lane].name, int(control::nameBytes));
            if (auditionName.isEmpty()) auditionName = "CHANNEL " + juce::String(lane + 1);
        }
    const bool auditioning = connected && selectedAudition;
    protection.setEnabled(connected); protection.setToggleState((observed.flags & 1) != 0, juce::dontSendNotification);
    const bool difference = connected && (observed.flags & control::differenceAuditionFlag);
    const bool comparing = connected && (observed.flags & control::comparisonAuditionFlags);
    reference.setEnabled(connected && !auditioning); reference.setToggleState(comparing, juce::dontSendNotification);
    reference.setButtonText(!connected ? u("对比原声") : auditioning ? u("通道独听中")
        : comparing ? u("返回处理声") : u("对比原声"));
    reference.setTooltip(auditioning ? u("通道独听期间不能切换原声；先在通道条取消独听。")
        : difference ? u("当前监听处理声减去对齐原声。点击返回处理声。")
        : u("按钮切换到所标声音；亮起时正在对比原声。原声经过延迟对齐，保留主输出增益、静音及保护；可在响度匹配中先比较电平。"));
    reference.setColour(juce::TextButton::buttonColourId, comparing ? juce::Colour(0xff776447) : panel);
    const auto& rms = observed.rms;
    const bool loudness = (observed.flags & control::shortTermMatchFlag) != 0;
    const auto metric = u(loudness ? "短时响度" : "RMS");
    const bool busy = rms.phase == 2 || rms.phase == 3;
    matchMeasure.setEnabled(connected && !difference && !auditioning && !busy && rms.phase != 0);
    matchApply.setEnabled(connected && !difference && !auditioning && rms.phase == 4 && rms.issue == 0 && rms.measuredFrames != 0);
    matchReset.setEnabled(connected && !difference);
    if (auditioning) matchStatus = u("独听 · ") + auditionName + u(" · 返回混音后重新测量");
    else if (!connected) matchStatus = u("连接处理器后可测量原声 / 处理声");
    else if (difference) matchStatus = u("差值监听 · 返回处理声后可匹配响度");
    else if (rms.wetTrimDb < 0 || rms.referenceTrimDb < 0)
        matchStatus = u("片段补偿 · 处理 ") + juce::String(rms.wetTrimDb, 2) + u(" dB / 原声 ") + juce::String(rms.referenceTrimDb, 2) + " dB";
    else if (rms.issue)
    {
        static const char* reasons[] = {"", "参数已变化，请重新测量", "检测到非有限信号", "检测到削波或过载", "信号过低或静音", "需要的衰减超过 12 dB", "峰值余量不足", "测量已过期，请重新测量", "处理已停止"};
        matchStatus = u(reasons[juce::jmin<uint32_t>(rms.issue, 8)]);
    }
    else if (busy) matchStatus = metric + u(loudness ? " · 正在测量3秒片段…" : " · 正在测量1秒片段…");
    else if (rms.phase == 4 && rms.measuredFrames && rms.differenceDb == 0)
        matchStatus = metric + u(" · 本段两路读数一致");
    else if (rms.phase == 4 && rms.measuredFrames)
        matchStatus = u(rms.differenceDb > 0 ? "本段处理声较响 " : "本段原声较响 ")
            + juce::String(std::abs(rms.differenceDb), 2) + u(loudness ? " LU · 点击应用匹配" : " dB RMS · 点击应用匹配");
    else matchStatus = u("尚未匹配 · 播放稳定片段后点击测量");
    matchTools.setTooltip(matchStatus + "\n" + u("展开测量、应用匹配与清除；这些操作不改变真实接线。"));
    const auto duration = wiring.baseSampleRate > 0
        ? juce::String(double(state.latency) * 1000.0 / wiring.baseSampleRate, 2) + " ms" : juce::String();
    const auto frames = juce::String(state.latency) + u(" 输出基础帧");
    shortStatus = u("效果延迟  ") + (state.latency == 0 ? juce::String("0 ms")
        : duration.isNotEmpty() ? duration : juce::String(state.latency) + u(" 帧"));
    fullStatus = error.isNotEmpty() ? error : signalTopologyReady
        ? u("声路已确认") + (pending ? u(" · ") + juce::String(int(pending)) + u(" 项调整待确认") : juce::String())
            + u(" · 整链 DSP 报告延迟 ") + (duration.isNotEmpty() ? duration + " / " : juce::String()) + frames
        : connected ? u("声路未确认 · 调整暂不可用")
        : editStopped && navigationExternal ? (wiring.endpoints.empty() ? u("保存后下次播放生效") : u("上次机位 · 电平已暂停"))
        : u("声路未确认 · 启动系统处理后显示");
    if (signalTopologyReady && !pending && error.isEmpty())
    {
        delayDetails.setButtonText(state.latency ? u("延迟与缓冲   ·   DSP ") + (duration.isEmpty() ? juce::String(state.latency) + u(" 帧") : duration) + u(" ▴")
                                                 : u("延迟与缓冲   ·   查看明细 ▴"));
        delayDetails.setTooltip(u("查看入口排队、处理余量和输出周期。整链 DSP 共 ")
                                + frames + u("。\n") + status.getTooltip());
    }
    lastPresentationError=error;lastEditStopped=editStopped;presentationReady=true;
    resized();
    if (!wasReady && signalTopologyReady) cabinet.frameFirstView();
    refreshing = false;
    // Controls and affected cards invalidate their own bounds. This parent
    // paints only connection and comparison summaries from the snapshot.
    if (navigationExternal)
    {
        if (wasStoppedEdit != stoppedEditHeader() || (!comparisonInHost && (wasReady != signalTopologyReady || previousMatchStatus != matchStatus)))
            repaint({4, 2, getWidth() - 8, 38});
    }
    else
    {
        if (wasConnected != connected || wasReady != signalTopologyReady || hadSnapshot != (observed.revision != 0))
            repaint({12, 10, getWidth() - 24, 68});
        if (previousMatchStatus != matchStatus)
            repaint({12, 84, getWidth() - 24, 48});
    }
}

juce::var WorkerMixer::embeddedToolChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", juce::String("embedded tools: ") + name);
        row->setProperty("passed", passed); cases.add(juce::var(row));
    };
    std::vector<control::Command> sent; int edits=0;
    WorkerMixer view([&](control::Command command){sent.push_back(command);return true;});
    view.onEditRouting=[&](DraftAction, const juce::String&){++edits;};
    control::Snapshot initial{};initial.revision=1;initial.laneCount=1;initial.rms.phase=1;
    view.setSize(1040,760);view.update(initial,true,0,{});view.setMixerView(true);
    const auto originalCabinet=view.cabinet.getBounds(),originalStatus=view.status.getBounds();
    const auto originalRouting=view.editRouting.getBounds(),originalReference=view.reference.getBounds();
    check("standalone keeps existing full height and controls",view.minimumContentHeight()==663
        && originalCabinet==juce::Rectangle<int>(12,141,1016,565) && originalRouting==juce::Rectangle<int>(274,42,130,28));
    const auto originalImage=view.createComponentSnapshot(view.getLocalBounds(),true,1.f);
    view.setWorkspaceNavigationExternal(true);
    for(const bool mixerMode:{false,true})
    {
        view.setMixerView(mixerMode);view.setSize(980,view.minimumContentHeight());
        auto state=initial;view.matchControlsOpen=false;view.update(state,true,0,{});
        const auto body=view.cabinet.getBounds();
        const auto tools=view.matchTools.getBounds(),measure=view.matchMeasure.getBounds(),apply=view.matchApply.getBounds(),reset=view.matchReset.getBounds();
        check("minimum embedded mode preserves full 468px cabinet",view.minimumContentHeight()==540 && body.getHeight()>=SignalCabinet::minimumMixerHeight
            && body.getBottom()<=view.status.getY()-2 && view.getLocalBounds().contains(view.status.getBounds()));
        bool fixed=true,visibility=true,statuses=true;
        const auto stable=[&]
        {
            return body==view.cabinet.getBounds() && tools==view.matchTools.getBounds() && measure==view.matchMeasure.getBounds()
                && apply==view.matchApply.getBounds() && reset==view.matchReset.getBounds();
        };
        view.matchTools.onClick();fixed &= stable();visibility &= view.matchMeasure.isVisible();view.matchTools.onClick();
        for(const auto phase:{2u,3u,4u})
        {
            state.rms.phase=phase;state.rms.measuredFrames=48000;state.rms.differenceDb=3;
            view.update(state,true,0,{});fixed &= stable();
            visibility &= phase==4 ? view.matchApply.isVisible() && view.matchApply.isEnabled() : !view.matchApply.isVisible();
        }
        state.rms.phase=1;state.rms.wetTrimDb=-3;view.update(state,true,0,{});fixed &= stable();
        visibility &= view.matchReset.isVisible() && !view.matchApply.isVisible();statuses &= view.matchStatus.contains("-3.00");
        state.rms.wetTrimDb=0;
        for(uint32_t issue=1;issue<=8;++issue){state.rms.issue=issue;view.update(state,true,0,{});fixed &= stable();statuses &= view.matchStatus.isNotEmpty() && view.matchTools.getTooltip().contains(view.matchStatus);}
        state.rms.issue=0;state.lanes[0].flags=control::channelAuditionFlag;view.update(state,true,0,{});fixed &= stable();
        visibility &= !view.reference.isEnabled() && !view.matchMeasure.isEnabled() && !view.matchApply.isEnabled();
        view.update(state,false,0,{});fixed &= stable();visibility &= !view.reference.isEnabled() && !view.matchReset.isEnabled();
        check("matching disclosure and all result states keep physical slots fixed",fixed);
        check("matching result compensation audition and disconnect keep real actions",visibility && statuses && sent.empty() && edits==0);
        for(const int width:{980,1000,1200})
        {
            view.setSize(width,540);bool separated=true;
            const std::array<juce::Component*,7> controls{{&view.editRouting,&view.reference,&view.protection,&view.matchMeasure,&view.matchApply,&view.matchReset,&view.matchTools}};
            for(size_t i=0;i<controls.size();++i)
            {
                separated &= view.getLocalBounds().contains(controls[i]->getBounds()) && controls[i]->getBottom()<=view.cabinet.getY();
                for(size_t j=i+1;j<controls.size();++j)separated &= !controls[i]->getBounds().intersects(controls[j]->getBounds());
            }
            check("minimum and wider toolbar targets remain separate",separated);
        }
    }
    auto state=initial;view.update(state,true,0,{});
    view.editRouting.onClick();view.reference.setToggleState(true,juce::dontSendNotification);view.reference.onClick();
    view.protection.setToggleState(true,juce::dontSendNotification);view.protection.onClick();view.matchMeasure.onClick();
    state.rms.phase=4;state.rms.measuredFrames=48000;view.update(state,true,0,{});view.matchApply.onClick();view.matchReset.onClick();
    check("compact tools retain original edit and five audio commands",edits==1 && sent.size()==5
        && sent[0].op==control::Op::referenceInput && sent[1].op==control::Op::protection
        && (sent[2].op==control::Op::loudnessMeasure || sent[2].op==control::Op::rmsMeasure)
        && sent[3].op==control::Op::rmsApply && sent[4].op==control::Op::rmsReset);
    view.update(initial,false,0,{});view.editRouting.onClick();view.reference.onClick();view.protection.onClick();view.matchMeasure.onClick();view.matchApply.onClick();view.matchReset.onClick();
    check("disconnected controls send no commands",edits==1 && sent.size()==5);
    view.setWorkspaceNavigationExternal(false);view.setMixerView(true);view.setSize(1040,760);view.update(initial,true,0,{});
    const auto restoredImage=view.createComponentSnapshot(view.getLocalBounds(),true,1.f);
    const juce::Image::BitmapData before(originalImage,juce::Image::BitmapData::readOnly),after(restoredImage,juce::Image::BitmapData::readOnly);
    bool exact=before.pixelStride==after.pixelStride;
    for(int y=0;exact && y<originalImage.getHeight();++y)exact=std::memcmp(before.getLinePointer(y),after.getLinePointer(y),size_t(originalImage.getWidth()*before.pixelStride))==0;
    check("returning standalone restores its complete raster and geometry",exact && view.minimumContentHeight()==663
        && view.cabinet.getBounds()==originalCabinet && view.status.getBounds()==originalStatus
        && view.editRouting.getBounds()==originalRouting && view.reference.getBounds()==originalReference);
    check("standalone evidence renders",view.screenshot(evidence.getChildFile("standalone-restored.png")).isEmpty());
    {
        WorkerMixer empty([&](control::Command command){sent.push_back(command);return true;});
        int opened = 0, chooseRequests = 0, directRequests = 0;
        juce::String starter;
        empty.onEditRouting = [&](DraftAction action, const juce::String& id)
        { ++opened; chooseRequests += action == DraftAction::serialEffect; directRequests += action == DraftAction::listenFirstEffect; starter = id; };
        empty.setWorkspaceNavigationExternal(true);
        empty.setVisible(true); // A hidden root never participates in JUCE hit testing.
        empty.setSize(980, 540);
        topology::Snapshot clean;
        clean.workerPid = GetCurrentProcessId(); clean.workerCreated = 1; clean.explicitRouting = true;
        clean.endpoints = {{"INPUT","INPUT",-2,-1,PatchGraph::Kind::source,0}, {"MIX","MIX",-2,-1,PatchGraph::Kind::mixer,8},
            {"OUTPUT","OUTPUT",-1,-1,PatchGraph::Kind::sink,1}, {"MAIN","MAIN",0,-1,PatchGraph::Kind::mixer,8}};
        clean.connections = {{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}};
        empty.setTopology(clean); empty.update(initial,true,0,{}); empty.setMixerView(true);
        auto* add = dynamic_cast<juce::Button*>(empty.cabinet.findChildWithID("cabinet-add-insert"));
        const auto sentBefore = sent.size();
        auto* warmth = dynamic_cast<juce::Button*>(empty.cabinet.findChildWithID("starterEffect-Warmth"));
        check("a confirmed empty stereo rack shows starter keys and the full library in place of the edit toolbar",
            add && add->isVisible() && add->isEnabled() && !empty.editRouting.isVisible()
            && add->getButtonText() == u("浏览全部效果") && warmth && warmth->isVisible() && warmth->isEnabled()
            && empty.cabinet.getComponentAt(add->getBounds().getCentre()) == add
            && empty.screenshot(evidence.getChildFile("live-empty-first-slot.png")).isEmpty());
        if (warmth) warmth->onClick();
        check("a detached rack cannot act on a stale starter click",
            warmth && !warmth->isShowing() && opened == 0 && sent.size() == sentBefore);
        // The production gesture requires a visible, non-minimised peer.
        // Exercise the real guard and the same mouse hit path used on the desk.
        empty.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        check("a starter can be hit through the presented live rack", warmth && warmth->isShowing()
            && empty.getComponentAt(empty.getLocalArea(warmth, warmth->getLocalBounds()).getCentre()) == warmth);
        if (warmth) warmth->onClick();
        empty.update(initial,true,1,{});
        if (add) add->onClick();
        if (warmth) warmth->onClick();
        check("a starter key opens its exact draft and refuses a second click while busy", opened == 1 && chooseRequests == 1
            && starter == "Warmth" && add && add->isVisible() && !add->isEnabled() && sent.size() == sentBefore);
        empty.setComparisonInHost(true); empty.update(initial, true, 0, {});
        const bool directShown = empty.listenFirst.isVisible() && empty.listenFirst.getToggleState()
            && empty.editFirst.isVisible() && !empty.editFirst.getToggleState()
            && empty.getComponentAt(empty.listenFirst.getBounds().getCentre()) == &empty.listenFirst
            && empty.getComponentAt(empty.editFirst.getBounds().getCentre()) == &empty.editFirst;
        if (warmth) warmth->onClick();
        check("on the host mixer a common effect can be connected in one click without losing draft access",
            directShown && directRequests == 1 && starter == "Warmth" && opened == 2
            && empty.screenshot(evidence.getChildFile("live-first-listen.png")).isEmpty());
        empty.editFirst.onClick();
        if (warmth) warmth->onClick();
        check("draft choice is explicit and reachable without another window",
            directRequests == 1 && chooseRequests == 2 && starter == "Warmth" && empty.editFirst.getToggleState());
        empty.listenFirst.onClick();
        auto silent = initial; silent.lanes[control::masterLane].flags |= 1u;
        empty.update(silent, true, 0, {});
        check("a muted master blocks the cards without silently switching modes", !empty.listenFirst.isEnabled()
            && empty.listenFirst.getToggleState() && empty.editFirst.isEnabled() && warmth && !warmth->isEnabled());
        auto measuring = initial; measuring.rms.phase = 2;
        empty.update(measuring, true, 0, {});
        check("a loudness measurement cannot consume a direct click", !empty.listenFirst.isEnabled()
            && empty.listenFirst.getToggleState() && warmth && !warmth->isEnabled());
        empty.update(initial, true, 0, {});
        empty.setInsertUndo({}, false, InsertUndo::add, u("正在接入…"));
        const bool noOverlap = !empty.listenFirst.isVisible() && !empty.editFirst.isVisible() && empty.undoInsert.isVisible();
        empty.setInsertUndo({}, false, InsertUndo::add);
        check("mode keys recover immediately after a rejected insertion", noOverlap && !empty.undoInsert.isVisible()
            && empty.listenFirst.isVisible() && empty.listenFirst.getToggleState() && warmth && warmth->isEnabled());
        for (const auto& effect : starterEffects)
        {
            const auto record = firstEffectSlot(effect.id);
            const auto builtin = juce::String(effect.id) == "__curve_minimum__" ? "graphic-eq" : effect.id;
            check(("native starter has a unique slot and uses its own processor " + juce::String(effect.id)).toRawUTF8(),
                record.isObject() && record["instanceId"].toString().isNotEmpty() && record["builtin"] == juce::var(builtin)
                && record["bypass"] == juce::var(false));
        }
        check("unlisted effects never enter through the one-click native bank",
            firstEffectSlot("Trim").isVoid() && firstEffectSlot("unknown").isVoid());
        empty.removeFromDesktop();
        empty.setMixerView(false);
        check("advanced wiring still exposes the original edit entry", add && !add->isVisible() && empty.editRouting.isVisible());
        empty.setMixerView(true); empty.update(initial,false,0,{});
        check("an unconfirmed topology cannot offer the empty rack shortcut", add && !add->isVisible() && empty.editRouting.isVisible());
        empty.setComparisonInHost(false);
        empty.update(initial,false,0,{},true);
        check("stopped rack retains positions with a single edit key instead of inactive comparison controls",
            empty.cabinet.isVisible() && empty.editRouting.isVisible() && empty.editRouting.isEnabled()
            && empty.editRouting.getButtonText() == u("编辑效果架") && !empty.reference.isVisible()
            && !empty.matchTools.isVisible() && !empty.protection.isVisible()
            && empty.status.getText() == u("上次机位 · 电平已暂停"));
        empty.update(initial,true,0,{});
        check("restoring the worker restores the same comparison controls and live rack",
            empty.cabinet.isVisible() && empty.reference.isVisible() && empty.matchTools.isVisible() && empty.protection.isVisible());
        empty.setComparisonInHost(true);

        auto hits = [&](juce::Component* c)
        {
            if (!c || !c->isVisible()) return false;
            const auto bounds = empty.getLocalArea(c, c->getLocalBounds());
            auto* target = empty.getComponentAt(bounds.getCentre());
            return empty.getLocalBounds().contains(bounds) && target && (target == c || c->isParentOf(target));
        };
        auto* parallel = empty.cabinet.findChildWithID("cabinet-add-parallel-effect");
        const auto beforeStarter = warmth ? empty.getLocalArea(warmth, warmth->getLocalBounds()) : juce::Rectangle<int>();
        empty.setListeningStack(true);
        const auto compactStarter = warmth ? empty.getLocalArea(warmth, warmth->getLocalBounds()) : juce::Rectangle<int>();
        check("empty listening rack starts with the home choices and a separate mode selector",
            empty.cabinet.listeningStack() && hits(warmth) && hits(add) && hits(&empty.protection)
            && empty.status.getText() == u("效果延迟  0 ms")
            && compactStarter.getY() + 80 <= beforeStarter.getY() && add->getButtonText().contains(u("全部效果和插件"))
            && hits(&empty.listenFirst) && hits(&empty.editFirst) && !hits(parallel) && !empty.editRouting.isVisible()
            && empty.cabinet.getBounds().contains(empty.firstModeBed.getBounds())
            && empty.firstModeBed.getBottom() <= empty.getLocalArea(warmth, warmth->getLocalBounds()).getY()
            && empty.listenFirst.getBounds().getUnion(empty.editFirst.getBounds()) == empty.firstModeBed.getBounds()
            && !empty.listenFirst.getBounds().intersects(empty.editFirst.getBounds())
            && !empty.status.getBounds().intersects(empty.listenFirst.getBounds())
            && empty.screenshot(evidence.getChildFile("daily-empty-live.png")).isEmpty());
        empty.update(silent, true, 0, {});
        const bool muted = warmth && !warmth->isEnabled() && !empty.listenFirst.isEnabled() && hits(&empty.editFirst)
            && empty.screenshot(evidence.getChildFile("daily-empty-muted.png")).isEmpty();
        empty.editFirst.onClick();
        empty.setListeningStack(true, true);
        check("muted listeners can still prepare a draft or find parallel effects without moving the cards",
            muted && hits(warmth) && warmth->isEnabled() && hits(parallel) && hits(&empty.editFirst)
            && !empty.editRouting.isVisible() && compactStarter == empty.getLocalArea(warmth, warmth->getLocalBounds()));
        const bool guarded = empty.editFirst.keyPressed({juce::KeyPress::leftKey, 0, 0})
            && empty.editFirst.getToggleState() && !empty.listenFirst.isEnabled();
        check("an arrow cannot arm immediate listening while muted", guarded && sent.size() == sentBefore);
        const auto originalBounds = empty.getLocalBounds();
        bool compactModes = true;
        for (auto width : {844, 774, 700, 1024, 1340})
        {
            empty.setSize(width, 452);
            const auto choices = empty.firstModeBed.getBounds();
            const auto opening = empty.cabinet.firstModeBounds();
            const auto inFrame = [&](juce::Component* key)
            {
                return empty.getLocalArea(key, key->getLocalBounds());
            };
            const bool inPlace = !opening.isEmpty() ? choices == empty.getLocalArea(&empty.cabinet, opening)
                                                    : choices.getY() >= empty.cabinet.getBottom();
            compactModes &= inPlace;
            compactModes &= hits(&empty.editFirst) && hits(&empty.listenFirst) && hits(&empty.protection)
                && !choices.intersects(empty.status.getBounds()) && !choices.intersects(empty.protection.getBounds())
                && (!hits(parallel) || !choices.intersects(inFrame(parallel)))
                && warmth && hits(warmth) && !choices.intersects(inFrame(warmth));
            if (width == 844)
                compactModes &= empty.screenshot(evidence.getChildFile("daily-mode-tools-844.png")).isEmpty();
        }
        empty.setSize(originalBounds.getWidth(), originalBounds.getHeight());
        check("audition and draft stay clear of the effect bay, parallel key and footer on smaller desks",
            compactModes && warmth && compactStarter == empty.getLocalArea(warmth, warmth->getLocalBounds()));
        empty.update(initial, true, 0, {});
        empty.listenFirst.onClick();
        empty.setInsertUndo({}, false, InsertUndo::add, u("正在接入…"));
        const bool exclusive = hits(&empty.undoInsert) && !empty.firstModeBed.isVisible() && !empty.listenFirst.isVisible() && !empty.editFirst.isVisible();
        empty.setInsertUndo({}, false, InsertUndo::add);
        check("a pending command takes precedence over audition choices without a stale target",
            exclusive && empty.firstModeBed.isVisible() && hits(&empty.listenFirst) && hits(&empty.editFirst) && empty.listenFirst.getToggleState()
            && !empty.undoInsert.isVisible() && sent.size() == sentBefore);
        empty.setListeningStack(false);
        const auto beforeSerial = opened, beforeChoices = chooseRequests;
        auto serial = clean;
        serial.endpoints.push_back({"FX1", "Warmth", -1, 0, PatchGraph::Kind::processor, 1});
        serial.connections = {{"INPUT",0,"FX1",0,0}, {"INPUT",1,"FX1",1,0},
            {"FX1",0,"OUTPUT",0,0}, {"FX1",1,"OUTPUT",1,0}};
        auto populated = initial;
        auto& master = populated.lanes[control::maxLanes];
        master.slotCount = 1;
        master.slots[0].flags = 2; // An editable, closed effect panel.
        master.slots[0].hostMix = 1.f;
        juce::String("Warmth").copyToUTF8(master.slots[0].name, int(control::nameBytes));
        empty.setTopology(serial);
        empty.update(populated,true,0,{});
        empty.setMixerView(true);
        const auto* first = empty.cabinet.card("FX1");
        check("confirmed serial rack puts the add action in the numbered slot after the effect",
            first && first->isVisible() && add && add->isVisible() && add->isEnabled()
            && add->getButtonText() == u("+ 添加效果到草稿")
            && empty.cabinet.getComponentAt(add->getBounds().getCentre()) == add
            && empty.editRouting.getButtonText() == u("编排效果")
            && empty.screenshot(evidence.getChildFile("live-serial-next-slot.png")).isEmpty());
        if (add) add->onClick();
        check("the serial add slot requests the chooser and leaves the live graph untouched", opened == beforeSerial + 1 && chooseRequests == beforeChoices + 1
            && sent.size() == sentBefore && empty.cabinet.deskProjection().output.inserts == std::vector<juce::String>{"FX1"});
        empty.editRouting.onClick();
        check("the edit toolbar opens the draft without asking for the chooser", opened == beforeSerial + 2 && chooseRequests == beforeChoices + 1);

        const auto beforeFold = first ? empty.getLocalArea(first, first->getLocalBounds()) : juce::Rectangle<int>();
        empty.setListeningStack(true);
        const auto folded = first ? empty.getLocalArea(first, first->getLocalBounds()) : juce::Rectangle<int>();
        auto* find = empty.cabinet.findChildWithID("cabinet-find-effect");
        const auto masterArea = empty.protection.getBounds();
        check("daily stereo rack starts at the slots with one heading and an accessible master",
            empty.cabinet.listeningStack() && !folded.isEmpty() && folded.getY() + 80 <= beforeFold.getY()
            && hits(find) && hits(add) && !hits(parallel) && !empty.editRouting.isVisible() && hits(&empty.protection)
            && add->getButtonText() == u("+ 添加效果 · 先编辑再应用")
            && add->getTooltip().contains(u("应用修改")) && !empty.cabinet.getBounds().intersects(masterArea)
            && empty.screenshot(evidence.getChildFile("daily-live-slot.png")).isEmpty());
        empty.setQuickOutputAppend(true);
        const bool quick = hits(add) && add->getButtonText() == u("+ 添加效果") && add->getTooltip().contains(u("试听"));
        empty.setQuickOutputAppend(false);
        check("returning from instant append restores the actual draft command with no audio change",
            quick && hits(add) && add->getTooltip().contains(u("应用修改")) && sent.size() == sentBefore);
        empty.setListeningStack(true, true);
        empty.setInsertUndo("Warmth", true, InsertUndo::add);
        check("advanced actions and undo do not move the slots or cover search or protection",
            hits(parallel) && hits(find) && hits(&empty.editRouting) && hits(&empty.protection) && hits(&empty.undoInsert)
            && empty.protection.getBounds() == masterArea && !parallel->getBounds().intersects(find->getBounds())
            && first && folded == empty.getLocalArea(first, first->getLocalBounds())
            && !empty.status.getBounds().intersects(empty.editRouting.getBounds()) && sent.size() == sentBefore);
        empty.setListeningStack(true);
        empty.setInsertUndo({}, false, InsertUndo::add);
        empty.update(populated, true, 1, {});
        check("a pending command survives the simpler footer without moving the master",
            empty.status.isVisible() && empty.status.getText().contains(u("待确认")) && hits(&empty.protection)
            && empty.protection.getBounds() == masterArea && !empty.status.getBounds().intersects(masterArea));
        empty.update(populated, true, 0, {});
        empty.setListeningStack(false);
        check("full layout and original edit entry return without a worker command",
            first && beforeFold == empty.getLocalArea(first, first->getLocalBounds()) && hits(&empty.editRouting)
            && hits(parallel) && sent.size() == sentBefore);

        auto legacy = clean;
        legacy.connections = {{"INPUT",0,"MAIN",0,0}, {"INPUT",1,"MAIN",1,0},
            {"MAIN",0,"MIX",0,0}, {"MAIN",1,"MIX",1,0},
            {"MIX",0,"OUTPUT",0,0}, {"MIX",1,"OUTPUT",1,0}};
        empty.setTopology(legacy);
        empty.update(initial,true,0,{});
        empty.setMixerView(true);
        empty.cabinet.select("OUTPUT");
        const bool exposed = add && add->isVisible() && add->isEnabled()
            && empty.cabinet.getComponentAt(empty.cabinet.getLocalPoint(add, add->getLocalBounds().getCentre())) == add;
        if (exposed) add->onClick();
        check("a live legacy channel can add its first effect from the selected main output",
            exposed && opened == beforeSerial + 3 && chooseRequests == beforeChoices + 2 && sent.size() == sentBefore
                && empty.screenshot(evidence.getChildFile("live-legacy-main-output-add.png")).isEmpty());

        legacy.connections.back().source = "INPUT";
        empty.setTopology(legacy);
        empty.setMixerView(true);
        check("a split-source output leaves insertion to advanced wiring",
            empty.cabinet.isGuidedEffectsRack() && !empty.cabinet.showsRackDraftSlot());
    }
    for(const bool mixerMode:{false,true})
    {
        const auto named=[&](const char* name,bool passed){const auto text=juce::String(mixerMode ? "Mixer gain ACK: " : "Node gain ACK: ")+name;check(text.toRawUTF8(),passed);};
        bool reject=false;int commands=0;
        WorkerMixer delta([&](control::Command){++commands;return !reject;});delta.setWorkspaceNavigationExternal(true);delta.setSize(1280,840);
        topology::Snapshot wiring;wiring.workerPid=GetCurrentProcessId();wiring.workerCreated=1;wiring.baseSampleRate=48000;wiring.oversamplingFactor=1;wiring.explicitRouting=true;
        wiring.endpoints={{"INPUT","INPUT",-2,-1,PatchGraph::Kind::source,0},{"MIX","MIX",-2,-1,PatchGraph::Kind::mixer,8},{"OUTPUT","OUTPUT",-1,-1,PatchGraph::Kind::sink,1},
            {"A","Channel A",0,-1,PatchGraph::Kind::mixer,8,true},{"B","Channel B",1,-1,PatchGraph::Kind::mixer,8,true}};
        control::Snapshot packet{};packet.revision=1;packet.laneCount=2;
        for(uint32_t lane=0;lane<2;++lane)
        {
            packet.lanes[lane].slotCount=4;packet.lanes[lane].gainDb=-3;
            for(uint32_t slot=0;slot<4;++slot)
            {
                const auto id="fx-"+juce::String(lane*4+slot);wiring.endpoints.push_back({id,"Effect "+juce::String(lane*4+slot+1),int(lane),int(slot),PatchGraph::Kind::processor,1});
                packet.lanes[lane].slots[slot].flags=2;packet.lanes[lane].slots[slot].gainDb=-3;packet.lanes[lane].slots[slot].hostMix=.75f;
                for(int channel=0;channel<2;++channel)wiring.connections.push_back({slot ? "fx-"+juce::String(lane*4+slot-1) : "INPUT",channel,id,channel,0});
            }
            for(int channel=0;channel<2;++channel){wiring.connections.push_back({"fx-"+juce::String(lane*4+3),channel,lane ? "B" : "A",channel,0});wiring.connections.push_back({lane ? "B" : "A",channel,"MIX",channel,int(lane)});}
        }
        for(int channel=0;channel<2;++channel)wiring.connections.push_back({"MIX",channel,"OUTPUT",channel,0});
        delta.setTopology(wiring);
        const bool unpublished = delta.cabinet.patchPanel.connections().empty();
        delta.update(packet,true,0,{});delta.setMixerView(mixerMode);delta.cabinet.select("A");
        if (!mixerMode)
        {
            auto& desk = delta.cabinet;
            const auto visible = desk.getLocalBounds().withY(desk.viewport.getY()).withHeight(desk.viewport.getHeight()).toFloat();
            bool fits = unpublished && desk.isNodeOverview() && desk.patchPanel.connections().size() == wiring.connections.size();
            for (size_t i = 0; i < desk.patchPanel.connections().size(); ++i)
            {
                const auto curve = desk.patchPanel.cableGeometry(i);
                for (const auto p : {curve.from, curve.controlFrom, curve.controlTo, curve.to})
                    fits &= visible.contains(desk.getLocalPoint(&desk.patchPanel, p));
            }
            named("first confirmed patch includes the cable drop on both four-effect branches", fits);
            WorkerMixer moved([&](control::Command){ ++commands; return true; });
            moved.setWorkspaceNavigationExternal(true); moved.setSize(1280,840);
            moved.setTopology(wiring);
            moved.cabinet.setNodeCameraPosition({127.25f, 355.75f});
            const auto oldPose = moved.cabinet.contextCameraState();
            moved.update(packet, true, 0, {});
            named("a manual pan before the initial graph confirmation overrides automatic framing",
                !moved.cabinet.isNodeOverview() && moved.cabinet.nodeViewScale() == oldPose.scale
                && moved.cabinet.nodeCameraPosition() == oldPose.view && commands == 0);
        }
        if (mixerMode)
        {
            auto delayed = packet;
            delayed.latency = 480;
            delta.onOutputSettings = [] {};
            delta.setOutputReadout("DAC", "44.1 kHz", "Opened output");
            delta.update(delayed,true,0,{});
            const bool noReports = !delta.delayDetails.isVisible() && delta.status.getText().contains("10.00 ms")
                && delta.outputReadout.isVisible() && !delta.outputReadout.getBounds().intersects(delta.status.getBounds());
            delta.cabinet.actions.readDelays = [] { return SignalCabinet::DelaySnapshot{}; };
            delta.update(packet,true,0,{});
            const bool compact = delta.delayDetails.isVisible() && delta.delayDetails.getButtonText().contains(u("延迟与缓冲"))
                && !delta.outputReadout.getBounds().intersects(delta.delayDetails.getBounds());
            delta.setOutputReadout({}, {}, {});
            named("live timing without a delayed insert needs an active device and a reader",
                compact && !delta.delayDetails.isVisible() && !delta.cabinet.hasRackDelay());
            delta.setOutputReadout("DAC", "44.1 kHz", "Opened output");
            delta.cabinet.actions.readDelays = {};
            delayed.lanes[0].slots[0].latency = 240;
            delta.update(delayed,true,0,{});
            const bool available = delta.delayDetails.isVisible() && delta.delayDetails.getButtonText().contains("10.00 ms")
                && !delta.status.getBounds().intersects(delta.delayDetails.getBounds())
                && delta.outputReadout.isVisible() && !delta.outputReadout.getBounds().intersects(delta.delayDetails.getBounds());
            const auto rackBeforeDraft = delta.captureViewState();
            delta.setMixerView(false);
            const bool nodes = !delta.delayDetails.isVisible() && delta.status.getText().contains("10.00 ms");
            delta.cabinet.actions.readDelays = [] { return SignalCabinet::DelaySnapshot{}; };
            delta.layoutReadouts();
            named("live nodes use the shared timing readout without a mixer search",
                delta.delayDetails.isVisible() && delta.delayDetails.getButtonText().contains(u("延迟与缓冲"))
                && !delta.cabinet.hasRackDelay() && !delta.delayDetails.getBounds().intersects(delta.outputReadout.getBounds()));
            delta.cabinet.actions.readDelays = {};
            delta.restoreViewState(rackBeforeDraft);
            named("restoring the rack also restores its latency shortcut without a new snapshot",
                delta.delayDetails.isVisible() && delta.outputReadout.isVisible()
                && !delta.outputReadout.getBounds().intersects(delta.delayDetails.getBounds()));
            delta.setMixerView(false);
            delta.setMixerView(true);
            named("only confirmed processor reports offer details, using the chain total", noReports && available
                && nodes && delta.delayDetails.isVisible());
            delta.update(delayed,true,1,{});
            const bool pending = !delta.delayDetails.isVisible() && !delta.outputReadout.isVisible()
                && delta.status.getText().contains(u("待确认"));
            delta.update(delayed,true,0,"worker error");
            const bool error = !delta.delayDetails.isVisible() && !delta.outputReadout.isVisible() && delta.status.getText() == "worker error";
            delta.update(delayed,false,0,{});
            named("pending, error and disconnect take priority over latency", pending && error
                && !delta.delayDetails.isVisible() && !delta.outputReadout.isVisible() && !commands);
            delta.setOutputReadout({}, {}, {});
            delta.update(packet,true,0,{});delta.cabinet.select("A");
        }
        delta.setVisible(true);delta.addToDesktop(0);
        const auto pump=[](DWORD duration){const auto until=GetTickCount64()+duration;while(GetTickCount64()<until){MSG message{};while(PeekMessageW(&message,nullptr,0,0,PM_REMOVE))if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);}Sleep(1);}};
        pump(750);
        struct CardPaints final : juce::ComponentListener
        {
            struct Entry {SignalCabinet::Card* card;uint64_t writes=0;double own=0,subtree=0;};std::vector<Entry> entries;bool active=false;
            WorkerMixer& mixer;
            juce::Component* map = nullptr;
            uint64_t mixerPaints=0, mapPaints=0;
            double mixerSubtreeMs=0, longestMixerPaintMs=0;
            explicit CardPaints(WorkerMixer& root):mixer(root)
            {
                mixer.addComponentListener(this);
                map = root.cabinet.findChildWithID("cabinet-node-map");
                if (map) map->addComponentListener(this);
                for(auto& card:root.cabinet.cards){entries.push_back({card.get()});card->addComponentListener(this);}
            }
            ~CardPaints() override
            {
                mixer.removeComponentListener(this);
                if (map) map->removeComponentListener(this);
                for(auto& entry:entries)entry.card->removeComponentListener(this);
            }
            void componentPainted(juce::Component& component,const juce::ComponentPaintDiagnostics& sample) override
            {
                if (!active) return;
                if (&component == map) ++mapPaints;
                else if (&component == &mixer)
                {
                    ++mixerPaints;
                    const double elapsed = sample.totalPaintDuration.get<std::chrono::duration<double,std::milli>>();
                    mixerSubtreeMs += elapsed;
                    longestMixerPaintMs = std::max(longestMixerPaintMs, elapsed);
                }
                else for(auto& entry:entries)if(entry.card==&component){entry.writes+=sample.wroteToCache;entry.own+=sample.paintDuration.get<std::chrono::duration<double,std::milli>>();entry.subtree+=sample.totalPaintDuration.get<std::chrono::duration<double,std::milli>>();break;}
            }
        } paints(delta);
        const auto camera=delta.captureViewState();const auto layouts=delta.cabinet.nodeLayoutCount();const auto leads=delta.cabinet.patchPanel.connections();
        auto* target=delta.cabinet.card("A");const auto at=juce::Time::getMillisecondCounterHiRes();paints.active=true;
        packet.lanes[0].gainDb=-4;++packet.revision;delta.update(packet,true,0,{});pump(180);paints.active=false;
        uint64_t otherWrites=0;int visibleOthers=0;juce::Array<juce::var> rows;
        for(const auto& entry:paints.entries)
        {
            if(entry.card!=target && entry.card->isShowing()){++visibleOthers;otherWrites+=entry.writes;}
            auto* row=new juce::DynamicObject();row->setProperty("id",entry.card->state.id);row->setProperty("visible",entry.card->isShowing());row->setProperty("writes",juce::int64(entry.writes));row->setProperty("ownWallMs",entry.own);row->setProperty("subtreeWallMs",entry.subtree);rows.add(juce::var(row));
        }
        auto* report=new juce::DynamicObject();report->setProperty("cards",rows);report->setProperty("otherWrites",juce::int64(otherWrites));report->setProperty("visibleOthers",visibleOthers);
        report->setProperty("nodeLayouts",juce::int64(delta.cabinet.nodeLayoutCount()-layouts));report->setProperty("updateAndPumpWallMs",juce::Time::getMillisecondCounterHiRes()-at);
        const auto targetWrites = [&]() -> uint64_t
        {
            for (const auto& entry : paints.entries) if (entry.card == target) return entry.writes;
            return 0;
        };
        const auto firstWrites = targetWrites();
        const auto mapBefore = delta.cabinet.nodeMapPaintCount();
        paints.mixerPaints=paints.mapPaints=0; paints.mixerSubtreeMs=paints.longestMixerPaintMs=0;
        const auto softMove = juce::Time::getMillisecondCounterHiRes();
        paints.active=true;
        for (int step=1;step<=24;++step)
        {
            packet.lanes[0].gainDb=-4.f + float(step)*.05f; ++packet.revision;
            delta.update(packet,true,0,{});
            pump(16);
        }
        packet.lanes[0].gainDb=-4; ++packet.revision; delta.update(packet,true,0,{}); pump(16);
        paints.active=false;
        report->setProperty("sweepAcknowledgements",25); report->setProperty("sweepMixerPaints",juce::int64(paints.mixerPaints));
        report->setProperty("sweepMapVisible", paints.map && paints.map->isShowing());
        // JUCE also sends componentPainted for children skipped by the clip.
        report->setProperty("sweepMapCallbacks", juce::int64(paints.mapPaints));
        const auto mapAfter = delta.cabinet.nodeMapPaintCount();
        report->setProperty("sweepMapPaints", juce::int64(mapAfter - mapBefore));
        report->setProperty("sweepSubtreePaintMs",paints.mixerSubtreeMs);
        report->setProperty("sweepMaxPaintMs",paints.longestMixerPaintMs);
        report->setProperty("sweepTargetWrites",juce::int64(targetWrites()-firstWrites));
        report->setProperty("sweepWallMs",juce::Time::getMillisecondCounterHiRes()-softMove);
        if (!mixerMode && paints.map && paints.map->isShowing())
        {
            paints.map->repaint(); pump(90);
            report->setProperty("explicitMapPaints", juce::int64(delta.cabinet.nodeMapPaintCount() - mapAfter));
            named("the visible navigator paints when explicitly requested", delta.cabinet.nodeMapPaintCount() > mapAfter);
        }
        report->setProperty("scope","Synthetic acknowledged gain updates on a native eight-processor UI. Component paint durations are not presentation FPS.");
        const auto stem=juce::String(mixerMode ? "gain-ack-mixer" : "gain-ack-node");const bool saved=evidence.getChildFile(stem+".json").replaceWithText(juce::JSON::toString(juce::var(report)));
        named("one acknowledged value updates its real control and retains the view",target && target->state.gainDb==-4 && target->gain.getValue()==-4
            && camera.positions==delta.captureViewState().positions && camera.selection==delta.captureViewState().selection && leads==delta.cabinet.patchPanel.connections() && commands==0);
        named("one gain does not rewrite unrelated visible cached machines",saved && visibleOthers>=3 && otherWrites==0);
        named("numeric acknowledgement preserves the Node layout generation",delta.cabinet.nodeLayoutCount()==layouts);
        named("acknowledged value scene renders",delta.screenshot(evidence.getChildFile(stem+".png")).isEmpty());
        const auto deskLayouts = delta.cabinet.mixerLayoutCount();
        const auto nodeLayouts = delta.cabinet.nodeLayoutCount();
        const auto neighbourWrites = [&]
        {
            uint64_t writes = 0;
            for (const auto& entry : paints.entries)
                if (entry.card != target && entry.card->isShowing()) writes += entry.writes;
            return writes;
        };
        const auto neighbours = neighbourWrites();
        bool followsZero = true;
        paints.active = true;
        for (const auto db : {0.f, -3.f, 0.f, 1.f, -4.f})
        {
            packet.lanes[0].gainDb = db; ++packet.revision;
            delta.update(packet, true, 0, {});
            pump(24);
            followsZero &= target->state.gainDb == db && target->gain.getValue() == db;
        }
        paints.active = false;
        named("crossing unity follows the fader without a layout or unrelated cache writes",
            followsZero && commands == 0 && delta.cabinet.nodeLayoutCount() == nodeLayouts
            && delta.cabinet.mixerLayoutCount() == deskLayouts && neighbourWrites() == neighbours);
        reject=true;target->gain.setValue(-17,juce::sendNotificationSync);delta.update(packet,true,0,{});reject=false;
        named("rejected optimistic gain reconciles even with identical acknowledged state",target->gain.getValue()==-4 && commands==1);
        if (!mixerMode)
        {
            const auto acknowledgeGain = [&](float db)
            {
                packet.lanes[0].gainDb = db;
                ++packet.revision;
                delta.update(packet, true, 0, {});
            };
            // Inspect invalidation synchronously, before another paint can
            // hide an unnecessary full rebuild. The node is not rack-primed.
            pump(180);
            const auto* cache = dynamic_cast<const CameraAwareCardCache*>(target->getCachedComponentImage());
            const bool warm = cache && !cache->isRackPrepared() && !cache->needsRackRaster();
            acknowledgeGain(-3.98f);
            named("a new raw gain in the same 0.1 dB step retains the warm channel face",
                warm && !cache->needsRackRaster() && target->state.gainDb == -3.98f
                && target->state.meterRevision == packet.revision && target->gain.getValue() == -4);
            acknowledgeGain(-3);
            named("a changed gain moves the node dial without clearing the whole face",
                warm && !cache->needsRackRaster() && target->state.gainDb == -3 && target->gain.getValue() == -3);
            bool crossed = true;
            for (float db : {0.f, 1.f, -4.f})
            {
                acknowledgeGain(db);
                crossed &= target->state.gainDb == db && target->gain.getValue() == db;
            }
            named("the dial adopts zero and both gain signs without sending a command", crossed && commands == 1);

            auto& dial = target->gain;
            const auto origin = dial.getLocalBounds().getCentre().toFloat();
            const auto now = juce::Time::getCurrentTime();
            const auto gesture = [&](float dy, int mods)
            {
                return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), origin.translated(0, dy),
                    juce::ModifierKeys(mods), 1,0,0,0,0, &dial, &dial, now, origin, now, 1, dy != 0);
            };
            dial.mouseDown(gesture(0, juce::ModifierKeys::leftButtonModifier));
            dial.mouseDrag(gesture(-24, juce::ModifierKeys::leftButtonModifier));
            pump(20); // Deliver the slider notification before the simulated reply.
            const auto local = dial.getValue();
            acknowledgeGain(-5);
            const bool held = dial.hasActivePrimaryDrag() && local != -4 && local != -5
                && dial.getValue() == local && target->state.gainDb == -5;
            dial.mouseUp(gesture(-24, 0));
            const auto released = commands;
            acknowledgeGain(-5);
            named("the held node dial survives a late reply and reconciles on release",
                held && released > 1 && !dial.hasActivePrimaryDrag() && dial.getValue() == -5 && commands == released);
            acknowledgeGain(-4);
        }
        packet.lanes[0].pan=.25f;packet.lanes[0].slots[0].hostMix=.5f;++packet.revision;delta.update(packet,true,0,{});
        named("pan and host mix still adopt their original control values",target->state.pan==.25f && target->pan.getValue()==.25 && delta.cabinet.card("fx-0")->hostMix.getValue()==50);
        const auto beforeMute = commands;
        target->mute.triggerClick(); pump(100);
        const bool waitingForMute = commands == beforeMute + 1 && !target->mute.getToggleState();
        packet.lanes[0].flags=1;++packet.revision;delta.update(packet,true,0,{});const bool muted=target->state.mute && target->mute.getToggleState();
        named("mute switch shows the confirmed state until the worker replies", waitingForMute && muted);
        delta.update(packet,false,0,{});named("status and connection changes retain the complete fallback",muted && !target->state.confirmed && !target->gain.isEnabled());
        if(mixerMode)
        {
            packet.lanes[0].flags=0;packet.lanes[0].slots[0].gainDb=0;packet.lanes[0].slots[0].hostMix=1;++packet.revision;
            delta.setSize(1040,760);delta.update(packet,true,0,{});delta.cabinet.select("A");auto* insert=delta.cabinet.card("fx-0");auto* following=delta.cabinet.card("fx-1");
            const auto compactHeight=insert->getHeight(),compactNext=following->getY();
            packet.lanes[0].slots[0].gainDb=-3;++packet.revision;delta.update(packet,true,0,{});
            named("guided insert gain acknowledgement keeps its compact row and adopted gain",
                compactHeight==44 && insert->getHeight()==compactHeight && following->getY()==compactNext && insert->state.gainDb==-3);

            delta.cabinet.toggleRackWiring();
            packet.lanes[0].slots[0].gainDb=0;++packet.revision;delta.update(packet,true,0,{});
            const auto initialHeight=insert->getHeight(),initialNext=following->getY();
            packet.lanes[0].slots[0].gainDb=-3;++packet.revision;delta.update(packet,true,0,{});
            named("adjusted narrow wired insert expands and moves following rows",
                !delta.cabinet.hasSimpleMixerPresentation() && initialHeight==58 && insert->getHeight()==74
                && following->getY()==initialNext+16 && following->getY()>=insert->getBottom());
            delta.cabinet.toggleRackWiring();
        }
        packet.lanes[0].flags=0;++packet.revision;delta.update(packet,true,0,{});
        const auto stamp = [&]
        {
            LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
            packet.processingTime.blocks = 1; packet.processingTime.blockMilliseconds = 256000.0 / 48000.0;
            packet.processingTime.completedQpc = uint64_t(now.QuadPart);
        };
        const auto weak = [&](const char* id)
        {
            const auto* card = delta.cabinet.card(id);
            return card && card->state.meterSubscale;
        };
        const auto beforeSignals = delta.cabinetRefreshes, beforeSignalLayouts = delta.cabinet.nodeLayoutCount();
        const auto beforeSignalCommands = commands;
        packet.meters.available = 1;
        packet.meters.source = packet.meters.lanes[0] = packet.meters.slots[0][0] = packet.meters.lanes[control::masterLane] = .25f;
        packet.sourcePeak = packet.lanes[0].peak = packet.lanes[0].slots[0].peak = .0002f;
        packet.lanes[control::masterLane].peak = .001f;
        ++packet.revision; stamp(); delta.updateSignalMeters(packet,true);
        named("the current raw block drives the subscale light independently of the display envelope",
            target->gain.segmentLights().subscale && target->state.peak == .25f && weak("INPUT") && weak("fx-0") && !weak("OUTPUT"));
        packet.lanes[0].peak = 0; stamp(); delta.updateSignalMeters(packet,true);
        const bool ignoredReplay = target->gain.segmentLights().subscale;
        ++packet.revision; stamp(); delta.update(packet,true,0,{});
        named("only a new block clears the light at silence without rebuilding the rack",
            ignoredReplay && !target->gain.segmentLights().subscale && target->state.peak == .25f
            && delta.cabinetRefreshes == beforeSignals && delta.cabinet.nodeLayoutCount() == beforeSignalLayouts);
        packet.sourcePeak = 0; packet.lanes[0].peak = packet.lanes[control::masterLane].peak = .0005f;
        ++packet.revision; stamp(); delta.update(packet,true,1,{});
        named("a full control refresh uses the raw block on each endpoint",
            target->gain.segmentLights().subscale && !weak("INPUT") && weak("fx-0") && weak("OUTPUT"));
        target->gain.setVisible(false);
        named("hiding the gain removes the light", !target->gain.segmentLights().subscale);
        target->gain.setVisible(true);
        packet.lanes[0].flags = 1; ++packet.revision; stamp(); delta.updateSignalMeters(packet,true);
        named("mute suppresses the channel and its slots even before the control reply",
            !target->gain.segmentLights().subscale && !weak("fx-0") && weak("OUTPUT"));
        packet.lanes[0].flags = 0; ++packet.revision; stamp(); delta.update(packet,true,0,{});
        const bool unmuted = target->gain.segmentLights().subscale;
        packet.processingTime = {}; ++packet.revision; delta.update(packet,true,0,{});
        named("missing DSP completion clears the light without submitting a command",
            unmuted && !target->gain.segmentLights().subscale && !weak("fx-0") && !weak("OUTPUT") && commands == beforeSignalCommands);
        auto repeated=delta.cabinet.endpoints();std::vector<MonoPatchPanel::Cable> rawLeads;
        for(const auto& edge:wiring.connections)rawLeads.push_back({edge.source,edge.destination,edge.sourceChannel,edge.destinationChannel,edge.inputPort});
        for(auto& endpoint:repeated)if(endpoint.id=="A"){endpoint.peak=.5f;endpoint.meterAvailable=true;endpoint.meterSubscale=true;endpoint.meterRevision+=10000;}
        delta.cabinet.configure(repeated,rawLeads,false,false);const bool meterStarted=target->gain.signalAvailable();
        const bool lowStarted=target->gain.segmentLights().subscale;
        const auto expiry=GetTickCount64()+450;while(GetTickCount64()<expiry){delta.cabinet.configure(repeated,rawLeads,false,false);pump(25);}
        named("identical snapshots never restamp an expired meter",meterStarted && !target->gain.signalAvailable());
        target->updateSignalMeter(.5f,true,target->state.meterRevision,true);
        named("identical snapshots never restamp an expired subscale light",lowStarted && !target->gain.segmentLights().subscale);
        for(auto& endpoint:repeated)if(endpoint.id=="fx-0"){endpoint.positioned=true;endpoint.position={400,300};}
        delta.cabinet.configure(repeated,rawLeads,false,false);delta.cabinet.move("fx-0",{600,400},false);
        delta.cabinet.configure(repeated,rawLeads,false,false);
        named("authoritative saved positions still reconcile local divergence",delta.cabinet.position("fx-0")==juce::Point<int>(400,300));
        delta.setVisible(false);delta.removeFromDesktop();
    }
    return juce::var(cases);
}

void WorkerMixer::paintOverChildren(juce::Graphics&) {}
void WorkerMixer::setInsertUndo(const juce::String& effect, bool enabled, InsertUndo kind, const juce::String& pendingLabel)
{
    const bool busy = pendingLabel.isNotEmpty();
    const bool show = navigationExternal && cabinet.isMixerView() && (busy || effect.isNotEmpty());
    if (show != undoInsert.isVisible())
    {
        undoInsert.setVisible(show);
        refreshFirstEffectMode();
        if (singleHeader) layoutReadouts();
        repaint({4, 2, getWidth() - 8, 38});
    }
    undoInsert.setEnabled(show && enabled && !busy);
    if (show && busy)
    {
        undoInsert.setButtonText(pendingLabel);
        undoInsert.setTooltip(pendingLabel);
        return;
    }
    if (show)
    {
        const auto action = u(kind == InsertUndo::remove ? "撤销移除" : kind == InsertUndo::reorder ? "撤销排序"
            : kind == InsertUndo::parallelMove ? "撤销移动" : kind == InsertUndo::parallel ? "撤销并联" : "撤销添加");
        undoInsert.setButtonText(action);
        undoInsert.setTooltip(action + u("：") + effect);
    }
}
void WorkerMixer::setComparisonInHost(bool enabled)
{
    if (comparisonInHost == enabled) return;
    comparisonInHost = enabled;
    resized(); repaint({4, 2, getWidth() - 8, 38});
}
void WorkerMixer::paintEmbeddedFrame(juce::Graphics& g, bool reuse)
{
    auto& graphics = g.getInternalContext();
    const auto scale = graphics.getPhysicalPixelScaleFactor();
    const auto skin = hifi::currentSkin();
    const auto panel = [&](size_t index, juce::Rectangle<int> bounds, auto draw)
    {
        if (bounds.isEmpty() || !g.clipRegionIntersects(bounds.expanded(2))) return;
        if (!reuse || graphics.isVectorDevice() || !std::isfinite(scale) || scale < 1.f || scale > 2.f)
        { draw(g, bounds); return; }
        const auto pixels = (bounds.toFloat() * scale).getSmallestIntegerContainer();
        if (int64_t(pixels.getWidth()) * pixels.getHeight() > 262144)
        { draw(g, bounds); return; }
        const auto type = graphics.getPreferredImageTypeForTemporaryImages();
        if (!type) { draw(g, bounds); return; }
        auto& plate = chrome[index];
        const auto backend = type->getTypeID();
        if (!plate.image.isValid() || plate.bounds != bounds || plate.skin != skin || plate.scale != scale || plate.backend != backend)
        {
            juce::Image image(juce::Image::ARGB, pixels.getWidth(), pixels.getHeight(), true, *type);
            if (!image.isValid()) { draw(g, bounds); return; }
            {
                juce::Graphics surface(image);
                surface.addTransform(juce::AffineTransform::scale(scale).translated(-pixels.getPosition().toFloat()));
                draw(surface, bounds);
            }
            plate = {std::move(image), bounds, scale, skin, backend};
        }
        g.setOpacity(1.f);
        g.drawImageTransformed(plate.image, juce::AffineTransform::scale(1.f / scale)
            .translated(pixels.getPosition().toFloat() / scale));
    };
    panel(0, {1, 10, 8, getHeight() - 21}, hifi::cabinetSide);
    panel(1, {getWidth() - 9, 10, 8, getHeight() - 21}, hifi::cabinetSide);
    if (!singleHeader) panel(2, {4, 2, getWidth() - 8, 38}, [](auto& g, auto box) { hifi::rackFace(g, box, hifi::RackRole::header); });
    if (singleHeader) panel(3, {12, getHeight() - 36, getWidth() - 24, 34}, hifi::inset);
    else panel(3, {12, getHeight() - 26, getWidth() - 24, 24}, hifi::inset);
}

void WorkerMixer::setStoppedSelection(const juce::String& title, const juce::String& inventory)
{
    if (stoppedTitle == title && stoppedInventory == inventory) return;
    stoppedTitle = title;
    stoppedInventory = inventory;
    if (showSavedSelection()) repaint();
}

void WorkerMixer::paintStoppedSelection(juce::Graphics& g)
{
    // A saved file says nothing about live cabling. Leave the actual
    // instruments and meters unmounted until the worker has identified them.
    const auto area = cabinet.getBounds().reduced(7, 4);
    if (!g.clipRegionIntersects(area)) return;
    hifi::smokedInterior(g, area, {768.f, 905.f}, .49f, .68f);
    auto plate = area.withHeight(122);
    hifi::rackFace(g, plate, hifi::RackRole::header);
    auto glass = plate.reduced(18, 14);
    hifi::inset(g, glass);
    auto text = glass.reduced(16, 8).withRight(editRouting.getX() - 16);
    hifi::screenText(g, u("已保存的声音组合"), text.removeFromTop(20), 13.f, amber);
    hifi::screenText(g, stoppedTitle.isEmpty() ? u("当前预设") : stoppedTitle, text.removeFromTop(32), 21.f, ink);
    hifi::screenText(g, stoppedInventory.isEmpty() ? u("组合内容待核对") : stoppedInventory, text, 15.f, ink);
}

void WorkerMixer::paint(juce::Graphics& g)
{
    g.fillAll(base);
    if (navigationExternal)
    {
        paintEmbeddedFrame(g);
        const juce::Rectangle<int> header{4, 2, getWidth() - 8, 38};
        if (stoppedEditHeader())
        {
            if (g.clipRegionIntersects(header.expanded(2)))
            {
                if (showSavedSelection())
                    hifi::label(g, u(cabinet.isMixerView() ? "效果架" : "高级接线"), {22, 5, 150, 32}, 15, ink);
                else
                    hifi::screenText(g, u("下次播放时使用保存的设置"),
                        {undoInsert.isVisible() ? 344 : 164, 5, getWidth() - 368, 32}, 14, ink);
            }
            if (showSavedSelection()) paintStoppedSelection(g);
        }
        else if (!comparisonInHost && g.clipRegionIntersects(header.expanded(2)))
        {
            const int start = undoInsert.isVisible() ? 332 : 228;
            hifi::inset(g, {start, 4, getWidth() - start - 416, 34});
            hifi::screenBar(g, {float(start + 6), 17.f, 4.f, 4.f}, amber.withAlpha(connected && topologyMatches() ? .85f : .20f));
            hifi::screenText(g, matchStatus, {start + 16, 5, getWidth() - start - 436, 32}, 13, ink, juce::Justification::centredLeft, 2);
        }
        return;
    }
    for (const int x : {1, getWidth() - 9})
    {
        const juce::Rectangle<int> side{x, 10, 8, getHeight() - 21};
        if (g.clipRegionIntersects(side.expanded(2))) hifi::cabinetSide(g, side);
    }
    hifi::rackFace(g, {12, 10, getWidth() - 24, 68}, hifi::RackRole::header);
    hifi::label(g, "YourRack / LIVE SIGNAL CABINET", {28, 18, 390, 16}, 10, amber);
    hifi::label(g, u("实时声路机柜"), {27, 37, 240, 29}, 22, ink);
    hifi::label(g, connected && topologyMatches() ? u("已确认实际声路") : connected ? u("控制已确认 · 声路未确认") : observed.revision ? u("上次机位 · 当前未确认") : u("等待处理器"),
                {getWidth() - 263, 18, 235, 18}, 11, connected ? amber : muted);
    hifi::inset(g, {12, 84, getWidth() - 24, 48});
    hifi::label(g, "LEVEL MATCH", {28, 89, 170, 14}, 9, amber);
    hifi::label(g, matchStatus, {28, 107, getWidth() - 535, 19}, 11, ink);
    hifi::inset(g, {12, getHeight() - 47, getWidth() - 24, 33});
}
void WorkerMixer::resized()
{
    cabinet.setListeningStack(listeningStackRequested && navigationExternal && comparisonInHost && signalTopologyReady,
                               stackTools);
    if (singleHeader != cabinet.listeningStack())
    {
        singleHeader = cabinet.listeningStack();
        repaint();
    }
    if (navigationExternal)
    {
        if (!stoppedEditHeader() && !singleHeader) editRouting.setBounds(8, 7, 96, 28);
        reference.setBounds(110, 7, 112, 28);
        // Reserve the same master position with or without an undo action.
        if (singleHeader)
        {
            protection.setBounds(getWidth() - 118, getHeight() - 33, 96, 28);
            undoInsert.setBounds(protection.getX() - 108, protection.getY(), 100, 28);
            editRouting.setBounds(undoInsert.getX() - 104, protection.getY(), 96, 28);
        }
        else
        {
            undoInsert.setBounds(228, 7, 96, 28);
            protection.setBounds(getWidth() - 104, 7, 96, 28);
        }
        matchMeasure.setBounds(getWidth() - 410, 7, 60, 28); matchApply.setBounds(getWidth() - 346, 7, 72, 28);
        matchReset.setBounds(getWidth() - 270, 7, 72, 28); matchTools.setBounds(getWidth() - 194, 7, 84, 28);
    }
    else
    {
    editRouting.setBounds(274, 42, 130, 28);
    reference.setBounds(getWidth() - 564, 42, 270, 28); protection.setBounds(getWidth() - 280, 44, 251, 24);
    // Keep each operation in one physical slot as measurements arrive.
    matchMeasure.setBounds(getWidth() - 482, 94, 95, 28); matchApply.setBounds(getWidth() - 377, 94, 95, 28); matchReset.setBounds(getWidth() - 272, 94, 113, 28);
    }
    const auto& rms = observed.rms;
    const bool activeMatch = rms.phase == 2 || rms.phase == 3 || rms.phase == 4 || rms.issue != 0
        || rms.wetTrimDb != 0 || rms.referenceTrimDb != 0;
    const bool localComparison = !comparisonInHost && !stoppedEditHeader();
    reference.setVisible(localComparison);
    matchTools.setVisible(localComparison);
    matchMeasure.setVisible(localComparison && matchControlsOpen);
    matchApply.setVisible(localComparison && (matchControlsOpen || matchApply.isEnabled()));
    matchReset.setVisible(localComparison && (matchControlsOpen || activeMatch));
    protection.setVisible(!stoppedEditHeader());
    cabinet.setVisible(!showSavedSelection());
    matchTools.setButtonText(u(matchControlsOpen ? "响度匹配  ▴" : "响度匹配  ▾"));
    if (navigationExternal)
    {
        const int top = singleHeader ? 0 : 44;
        cabinet.setBounds(12, top, getWidth() - 24, juce::jmax(250, getHeight() - top - (singleHeader ? 38 : 28)));
        const bool hasDraftSlot = cabinet.showsRackDraftSlot();
        const bool emptyRack = hasDraftSlot && cabinet.isStereoPassThrough();
        if (stoppedEditHeader())
        {
            editRouting.setButtonText(u(cabinet.isMixerView() ? "编辑效果架" : "编辑接线"));
            if (showSavedSelection())
                editRouting.setBounds(cabinet.getRight() - 208, cabinet.getY() + 43, 164, 44);
            else editRouting.setBounds(12, 5, 134, 32);
        }
        else editRouting.setButtonText(u(hasDraftSlot && !emptyRack ? "编排效果" : "编辑机架"));
        editRouting.setVisible(singleHeader ? stackTools && !emptyRack : stoppedEditHeader() || !emptyRack);
        refreshFirstEffectMode();
        layoutReadouts();
        return;
    }
    refreshFirstEffectMode();
    layoutReadouts();
    editRouting.setButtonText(u("编辑机架"));
    editRouting.setVisible(true);
    matchTools.setBounds(getWidth() - 149, 94, 120, 28);
    cabinet.setBounds(12, 141, getWidth() - 24, juce::jmax(250, getHeight() - 195));
}
void WorkerMixer::placeFirstMode(juce::Rectangle<int> strip)
{
    firstModeBed.setBounds(strip);
    listenFirst.setBounds(strip.removeFromLeft(strip.getWidth() / 2));
    editFirst.setBounds(strip);
}

void WorkerMixer::refreshFirstEffectMode()
{
    const bool show = navigationExternal && comparisonInHost && cabinet.showsRackDraftSlot()
        && cabinet.showsStarterEffects() && !undoInsert.isVisible() && connected && signalTopologyReady;
    firstModeBed.setVisible(show);
    listenFirst.setVisible(show); editFirst.setVisible(show);
    if (show)
    {
        if (!singleHeader) placeFirstMode({12, 5, 230, 32});
        const auto& rms = observed.rms;
        const auto reason = lastEditStopped ? "播放后可直接试听"
            : observed.flags & control::comparisonAuditionFlags ? "切回处理声后可试听"
            : observed.lanes[control::masterLane].flags & 1u ? "解除输出静音后可试听"
            : rms.phase == 2 || rms.phase == 3 ? "正在测量响度，完成后可试听"
            : rms.wetTrimDb != 0 || rms.referenceTrimDb != 0 ? "清除响度匹配后可试听"
            : cabinet.actions.liveInsertChangeReady && !cabinet.actions.liveInsertChangeReady() ? "等待声路确认"
            : nullptr;
        const bool direct = !preferFirstDraft;
        listenFirst.setEnabled(!reason && editRouting.isEnabled()); editFirst.setEnabled(editRouting.isEnabled());
        listenFirst.setToggleState(direct, juce::dontSendNotification);
        editFirst.setToggleState(!direct, juce::dontSendNotification);
        firstModeBed.select(!direct, direct ? listenFirst.isEnabled() : editFirst.isEnabled());
        cabinet.setFirstEffectListening(direct, direct && reason ? u(reason) : juce::String(), singleHeader);
    }
    else cabinet.setFirstEffectListening(false);
}
void WorkerMixer::layoutReadouts()
{
    const bool confirmed = navigationExternal && getHeight() >= 144 && signalTopologyReady
        && lastPresentationError.isEmpty() && !lastPending;
    const bool liveDevice = outputReadout.device.isNotEmpty() && outputReadout.format.isNotEmpty() && onOutputSettings;
    const bool offerDelay = confirmed && getWidth() >= 390 && (cabinet.hasRackDelay()
        || (getHeight() >= 224 && liveDevice && cabinet.supportsLiveTiming()));
    delayDetails.setVisible(offerDelay);
    // Leave faults and pending commands intact. The everyday strip needs
    // only the processor delay, not a second copy of the route diagnostics.
    const bool simple = singleHeader && confirmed;
    status.setVisible(!simple || !offerDelay);
    status.setText(simple ? shortStatus : offerDelay ? u("声路已确认") : fullStatus, juce::dontSendNotification);
    auto row = juce::Rectangle<int>(25, getHeight() - 26, getWidth() - 50, 24);
    if (singleHeader)
    {
        const bool first = cabinet.isStereoPassThrough() && cabinet.showsRackDraftSlot();
        const auto header = cabinet.firstModeBounds();
        if (listenFirst.isVisible())
            placeFirstMode(!header.isEmpty() ? getLocalArea(&cabinet, header)
                           : juce::Rectangle<int>(protection.getX() - 214, protection.getY() - 2, 206, 32));
        const auto right = (listenFirst.isVisible() && header.isEmpty() ? firstModeBed.getX()
            : !first && stackTools ? editRouting.getX() : undoInsert.isVisible() ? undoInsert.getX() : protection.getX()) - 8;
        row = {25, getHeight() - 32, juce::jmax(1, right - 25), 26};
    }
    const int delayAllowance = simple && liveDevice ? juce::jlimit(202, 264, row.getWidth() - 406) : 264;
    const int room = row.getWidth() - (simple ? (offerDelay ? delayAllowance : 192) : (offerDelay ? 350 : 404));
    const bool showOutput = confirmed && room >= 406 && liveDevice;
    outputReadout.setVisible(showOutput);
    if (showOutput) outputReadout.setBounds(row.removeFromRight(juce::jmin(572, room)));
    if (offerDelay)
    {
        status.setBounds(row.removeFromLeft(simple ? 0 : 86));
        delayDetails.setBounds(row.removeFromLeft(252).withTrimmedLeft(4));
    }
    else if (navigationExternal) status.setBounds(row);
    else status.setBounds(25, getHeight() - 45, getWidth() - 50, 27);
}
juce::String WorkerMixer::screenshot(const juce::File& file)
{
    auto stream = file.createOutputStream(); juce::PNGImageFormat png;
    if (!stream || !stream->setPosition(0)) return "Cannot create mixer screenshot.";
    stream->truncate(); return png.writeImageToStream(createComponentSnapshot(getLocalBounds(), true, 1.5f), *stream) ? juce::String() : "Cannot write mixer screenshot.";
}
}
