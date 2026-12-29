#include "SystemPlaybackProbe.h"
#include "transport/SystemRoute.h"
#include "session/SessionSchema.h"
#include <cmath>

namespace aura
{
namespace
{
struct Step { uint64_t atMs; control::Op op; double value; const char* name; };
constexpr Step steps[] = {
    {10000, control::Op::gainDb, -36, "master-gain-minus-36"},
    {20000, control::Op::gainDb, -30, "master-gain-minus-30"},
    {30000, control::Op::mute, 1, "master-mute-on"},
    {35000, control::Op::mute, 0, "master-mute-off"},
    {45000, control::Op::referenceInput, 1, "reference-input-on"},
    {50000, control::Op::referenceInput, 0, "reference-input-off"}};
constexpr int stepCount = int(std::size(steps));

juce::var liveSnapshot(const control::Snapshot& s)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("revision", juce::String(s.revision)); o->setProperty("laneCount", int(s.laneCount));
    o->setProperty("latency", int(s.latency)); o->setProperty("inputPeak", s.inputPeak); o->setProperty("outputPeak", s.outputPeak);
    o->setProperty("flags", int(s.flags));
    juce::Array<juce::var> lanes;
    for (uint32_t i = 0; i <= s.laneCount && i <= control::maxLanes; ++i)
    {
        const auto index = i == s.laneCount ? control::masterLane : i;
        const auto& lane = s.lanes[index]; auto* l = new juce::DynamicObject();
        l->setProperty("index", int(index)); l->setProperty("name", juce::String::fromUTF8(lane.name, int(control::nameBytes)));
        l->setProperty("gainDb", lane.gainDb); l->setProperty("pan", lane.pan); l->setProperty("peak", lane.peak);
        l->setProperty("flags", int(lane.flags)); l->setProperty("latency", int(lane.latency));
        juce::Array<juce::var> slots;
        for (uint32_t j = 0; j < lane.slotCount && j < control::maxSlots; ++j)
        {
            auto* slot = new juce::DynamicObject();
            slot->setProperty("name", juce::String::fromUTF8(lane.slots[j].name, int(control::nameBytes)));
            slot->setProperty("flags", int(lane.slots[j].flags)); slot->setProperty("latency", int(lane.slots[j].latency));
            slots.add(juce::var(slot));
        }
        l->setProperty("slots", juce::var(slots)); lanes.add(juce::var(l));
    }
    o->setProperty("lanes", juce::var(lanes)); auto* rms = new juce::DynamicObject();
    rms->setProperty("phase", int(s.rms.phase)); rms->setProperty("issue", int(s.rms.issue));
    rms->setProperty("metric", (s.flags & control::shortTermMatchFlag) ? "short-term-loudness" : "rms");
    rms->setProperty("referenceRms", s.rms.referenceRms); rms->setProperty("wetRms", s.rms.wetRms);
    rms->setProperty("differenceDb", s.rms.differenceDb); rms->setProperty("wetTrimDb", s.rms.wetTrimDb);
    rms->setProperty("referenceTrimDb", s.rms.referenceTrimDb); rms->setProperty("measuredFrames", juce::String(s.rms.measuredFrames));
    o->setProperty("rms", juce::var(rms)); return juce::var(o);
}
bool matches(const control::Snapshot& s, const Step& step)
{
    if (step.op == control::Op::gainDb) return std::abs(s.lanes[control::masterLane].gainDb - step.value) < 1.0e-5;
    if (step.op == control::Op::mute) return bool(s.lanes[control::masterLane].flags & 1) == bool(step.value);
    return bool(s.flags & 4) == bool(step.value);
}
const char* phaseName(RouteProcess::Phase p)
{
    switch (p)
    {
        case RouteProcess::Phase::idle: return "idle";
        case RouteProcess::Phase::starting: return "starting";
        case RouteProcess::Phase::active: return "active";
        case RouteProcess::Phase::stopping: return "stopping";
        case RouteProcess::Phase::stopped: return "stopped";
        case RouteProcess::Phase::faulted: return "faulted";
    }
    return "unknown";
}
juce::var ownerSnapshot(const RouteProcess::Snapshot& s)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("phase", phaseName(s.phase)); o->setProperty("processId", juce::int64(s.processId));
    o->setProperty("ownerCreated", juce::String(s.ownerCreated)); o->setProperty("winError", juce::int64(s.winError));
    o->setProperty("reason", s.reason); o->setProperty("exitCodeValid", s.exitCodeValid); o->setProperty("exitCode", juce::int64(s.exitCode));
    o->setProperty("forced", s.forced); o->setProperty("cleanupComplete", s.cleanupComplete);
    o->setProperty("cleanupPending", s.cleanupPending); o->setProperty("cleanupDeadlineExpired", s.cleanupDeadlineExpired);
    o->setProperty("cleanupError", juce::int64(s.cleanupError)); o->setProperty("stopSignalSent", s.stopSignalSent);
    o->setProperty("jobSnapshotsComplete", s.jobSnapshotsComplete); o->setProperty("retainedProcessesExited", s.retainedProcessesExited);
    o->setProperty("retainedDescendants", juce::int64(s.retainedDescendants));
    juce::Array<juce::var> ids;
    for (DWORD i = 0; i < s.retainedIdentityCount; ++i) ids.add(juce::int64(s.retainedProcessIds[i]));
    o->setProperty("retainedProcessIds", juce::var(ids)); o->setProperty("retainedIdentitiesTruncated", s.retainedIdentitiesTruncated);
    return juce::var(o);
}
}
SystemPlaybackProbe::~SystemPlaybackProbe()
{
    stopTimer(); controls.close();
    if (!done) route.requestStop(); // RouteProcess retains the exact owned-job fallback.
    if (reportHandle != INVALID_HANDLE_VALUE) CloseHandle(reportHandle);
}
void SystemPlaybackProbe::start(const juce::String& config, const juce::String& report, const juce::File& exe)
{
    if (started || done) return;
    started = GetTickCount64();
    if (!juce::File::isAbsolutePath(report) || !juce::File::isAbsolutePath(config))
    { failure = "absolute-paths-required"; finish(); return; }
    configurationFile = juce::File(config); reportFile = juce::File(report);
    // The caller supplies an existing parent; reserve without replacing anything.
    reportHandle = CreateFileW(report.toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (reportHandle == INVALID_HANDLE_VALUE) { failure = "fresh-report-create: " + juce::String(GetLastError()); finish(); return; }
    if (!configurationFile.existsAsFile() || configurationFile.getSize() <= 0 || configurationFile.getSize() >= 65536
        || juce::JSON::parse(configurationFile.loadFileAsString(), configuration).failed())
    { failure = "configuration-file-or-json"; finish(); return; }
    SystemRoute::Configuration parsed;
    const auto invalid = SystemRoute::parseConfiguration(configuration, parsed);
    if (invalid.isNotEmpty() || configuration["outputMode"].toString() != "exclusive"
        || int(configuration["sampleRate"]) != 48000 || int(configuration["periodFrames"]) != 256
        || int(configuration["workerQuanta"]) != 3 || int(configuration["prefillFrames"]) != 1024
        || int(configuration["runSeconds"]) != 0 || int(configuration["timingTraceSeconds"]) != 0)
    { failure = "qualification-configuration-contract: " + invalid; finish(); return; }
    juce::var sessionRoot;
    if (!parsed.session.existsAsFile() || parsed.session.getSize() <= 0 || parsed.session.getSize() > 32 * 1024 * 1024
        || juce::JSON::parse(parsed.session.loadFileAsString(), sessionRoot).failed() || !session::shape(sessionRoot)
        || (!sessionRoot["master"]["gainDb"].isDouble() && !sessionRoot["master"]["gainDb"].isInt() && !sessionRoot["master"]["gainDb"].isInt64())
        || !std::isfinite(double(sessionRoot["master"]["gainDb"])) || std::abs(double(sessionRoot["master"]["gainDb"]) + 30) >= 1.0e-5
        || !sessionRoot["master"]["mute"].isBool() || bool(sessionRoot["master"]["mute"]))
    { failure = "qualification-session-master-minus-30-unmuted-required"; finish(); return; }
    routeDirectory = reportFile.getSiblingFile(reportFile.getFileNameWithoutExtension() + "-route");
    if (!CreateDirectoryW(routeDirectory.getFullPathName().toWideCharPointer(), nullptr))
    { failure = "fresh-route-directory-create: " + juce::String(GetLastError()); finish(); return; }
    statusFile = routeDirectory.getChildFile("status.json");
    if (!publish()) { failure = "report-write"; finish(); return; }
    const bool launched = route.launch(exe, configurationFile, statusFile, 10000, 10000);
    checkpoint("launch");
    if (!launched) fail("route-launch");
    if (route.terminal() && route.snapshot().cleanupComplete) { finish(); return; }
    startTimer(25);
}
void SystemPlaybackProbe::requestStop() { if (!done) fail("probe-cancelled"); }
void SystemPlaybackProbe::fail(const juce::String& reason)
{
    if (failure.isEmpty()) failure = reason;
    stopping = true; route.requestStop();
}
void SystemPlaybackProbe::checkpoint(const char* event)
{
    if (checkpoints.size() >= 80) { fail("checkpoint-capacity-exceeded"); return; }
    const auto now = GetTickCount64(); auto* o = new juce::DynamicObject();
    o->setProperty("event", event); o->setProperty("probeElapsedMs", juce::int64(now - started));
    o->setProperty("activeElapsedMs", baseline ? juce::var(juce::int64(now - baseline)) : juce::var());
    o->setProperty("elapsedMs", baseline ? juce::var(juce::int64(now - baseline)) : juce::var());
    o->setProperty("monotonicMs", juce::String(now)); o->setProperty("routeOwner", ownerSnapshot(route.snapshot()));
    o->setProperty("routeStatus", route.snapshot().routeStatus); o->setProperty("controlCurrent", controls.current());
    o->setProperty("controlConnected", controls.connected()); o->setProperty("workerPid", juce::int64(controls.attachedPid()));
    o->setProperty("controlPending", int(controls.pendingCount())); o->setProperty("controlError", controls.lastError());
    o->setProperty("controlSnapshot", liveSnapshot(controls.snapshot())); checkpoints.add(juce::var(o)); sampledAt = now;
    if (!publish()) fail("report-write");
}
bool SystemPlaybackProbe::publish()
{
    if (reportHandle == INVALID_HANDLE_VALUE) return false;
    auto* o = new juce::DynamicObject();
    o->setProperty("schema", "aura-system-playback-probe-v1"); o->setProperty("terminal", done);
    o->setProperty("passed", done && failure.isEmpty()); o->setProperty("failure", failure);
    o->setProperty("claim", "Route/control completion only; evaluate cumulative backend energies separately for real DSP behavior.");
    o->setProperty("durationMs", 60000); o->setProperty("baselineMonotonicMs", baseline ? juce::var(juce::String(baseline)) : juce::var());
    o->setProperty("configurationFile", configurationFile.getFullPathName()); o->setProperty("configuration", configuration);
    o->setProperty("statusFile", statusFile.getFullPathName());
    o->setProperty("sessionSnapshot", routeDirectory == juce::File() ? juce::String() : routeDirectory.getChildFile("worker-session.aura").getFullPathName());
    o->setProperty("checkpoints", juce::var(checkpoints)); o->setProperty("commandReceipts", juce::var(receipts));
    o->setProperty("routeOwner", ownerSnapshot(route.snapshot())); o->setProperty("finalRouteStatus", route.snapshot().routeStatus);
    const auto text = juce::JSON::toString(juce::var(o)); const auto size = text.getNumBytesAsUTF8(); DWORD written = 0;
    LARGE_INTEGER beginning{};
    const bool ok = size < 2 * 1024 * 1024 && SetFilePointerEx(reportHandle, beginning, nullptr, FILE_BEGIN)
        && WriteFile(reportHandle, text.toRawUTF8(), DWORD(size), &written, nullptr) && written == size && SetEndOfFile(reportHandle);
    reportWriteFailed |= !ok; return ok;
}
void SystemPlaybackProbe::finish()
{
    if (done) return;
    stopTimer(); done = true;
    if (failure.isEmpty())
    {
        const auto& s = route.snapshot(); const auto status = s.routeStatus;
        if (!baseline || nextCommand != stepCount || awaiting || !s.cleanupComplete || s.winError || s.cleanupError || s.forced
            || !s.exitCodeValid || s.exitCode != 0 || s.phase != RouteProcess::Phase::stopped
            || status["phase"].toString() != "stopped" || int(status["error"]) != 0
            || !bool(status["backendStopCompleted"]) || !bool(status["workerCleanupComplete"]) || bool(status["workerForced"])
            || !bool(status["workerExitCodeValid"]) || int(status["workerExitCode"]) != 0 || !bool(status["sessionSnapshotSaved"]))
            failure = "incomplete-route-control-or-cleanup-outcome";
    }
    if (!publish() && failure.isEmpty()) failure = "report-write";
    controls.close();
    if (reportHandle != INVALID_HANDLE_VALUE)
    {
        if (!FlushFileBuffers(reportHandle)) reportWriteFailed = true;
        if (!CloseHandle(reportHandle)) reportWriteFailed = true;
        reportHandle = INVALID_HANDLE_VALUE;
    }
    if (onComplete) onComplete(reportWriteFailed ? 3 : failure.isEmpty() ? 0 : 1);
}
void SystemPlaybackProbe::timerCallback()
{
    const auto now = GetTickCount64(); const auto owner = route.poll();
    controls.poll();
    if (route.terminal())
    {
        if (!stopping && failure.isEmpty()) fail("route-ended-before-probe-stop");
        if (owner.cleanupComplete || owner.cleanupDeadlineExpired)
        { checkpoint("terminal"); finish(); return; }
    }
    if (stopping) return;
    if (!baseline)
    {
        if (now - started >= 10000) { fail("route-control-startup-timeout"); return; }
        if (owner.phase == RouteProcess::Phase::active && owner.routeStatus["phase"].toString() == "running")
        {
            if (!controls.connected()) controls.attach(owner, route);
            if (controls.current())
            {
                const auto& s = controls.snapshot();
                if (!matches(s, steps[1]) || (s.lanes[control::masterLane].flags & 1) || (s.flags & 4) || controls.pendingCount())
                { fail("baseline-master-minus-30-unmuted-reference-off-required"); return; }
                baseline = now; checkpoint("baseline");
            }
        }
        return;
    }
    if (owner.phase != RouteProcess::Phase::active || owner.routeStatus["phase"].toString() != "running"
        || !controls.current() || controls.lastError().isNotEmpty())
    {
        if (awaiting)
        {
            auto* receipt = receipts.getReference(receipts.size() - 1).getDynamicObject();
            receipt->setProperty("acknowledged", controls.pendingCount() == 0);
            receipt->setProperty("failure", "route-or-control-unavailable: " + controls.lastError());
            receipt->setProperty("observedActiveMs", juce::int64(now - baseline));
            receipt->setProperty("snapshot", liveSnapshot(controls.snapshot()));
        }
        fail("active-route-or-control-unavailable: " + controls.lastError()); checkpoint("active-failure"); return;
    }
    if (awaiting)
    {
        auto* receipt = receipts.getReference(receipts.size() - 1).getDynamicObject();
        if (!controls.pendingCount())
        {
            const bool deadlineSatisfied = now - commandAt <= 2000;
            const bool confirmed = deadlineSatisfied && controls.snapshot().revision > beforeRevision && matches(controls.snapshot(), steps[nextCommand]);
            receipt->setProperty("acknowledged", true); receipt->setProperty("confirmed", confirmed);
            receipt->setProperty("deadlineSatisfied", deadlineSatisfied);
            receipt->setProperty("acknowledgedActiveMs", juce::int64(now - baseline));
            receipt->setProperty("ackLatencyMs", juce::int64(now - commandAt)); receipt->setProperty("snapshot", liveSnapshot(controls.snapshot()));
            awaiting = false;
            if (!confirmed) { fail("command-state-unconfirmed"); checkpoint("command-unconfirmed"); return; }
            ++nextCommand; checkpoint("command-acknowledged");
        }
        else if (now - commandAt >= 2000)
        { receipt->setProperty("failure", "acknowledgement-timeout"); fail("command-acknowledgement-timeout"); checkpoint("command-timeout"); return; }
    }
    if (!awaiting && nextCommand < stepCount && now - baseline >= steps[nextCommand].atMs)
    {
        if (controls.pendingCount()) { fail("unexpected-pending-command"); return; }
        const auto step = steps[nextCommand]; auto* receipt = new juce::DynamicObject();
        receipt->setProperty("name", step.name); receipt->setProperty("sequence", nextCommand + 1); receipt->setProperty("op", int(step.op));
        receipt->setProperty("lane", int(control::masterLane)); receipt->setProperty("slot", 0); receipt->setProperty("value", step.value);
        receipt->setProperty("scheduledActiveMs", juce::int64(step.atMs)); receipt->setProperty("sentActiveMs", juce::int64(now - baseline));
        receipt->setProperty("acknowledged", false); receipt->setProperty("confirmed", false);
        beforeRevision = controls.snapshot().revision; receipt->setProperty("beforeRevision", juce::String(beforeRevision));
        receipt->setProperty("beforeRouteStatusRevision", juce::String(owner.statusRevision));
        const bool sent = controls.send({0, step.op, control::masterLane, 0, step.value});
        receipt->setProperty("sent", sent); receipt->setProperty("sendError", controls.lastError()); receipts.add(juce::var(receipt));
        commandAt = now; awaiting = sent;
        if (!sent) fail("command-send: " + controls.lastError());
        checkpoint("command-sent");
    }
    if (!stopping && now - sampledAt >= 1000) checkpoint("sample");
    if (!stopping && now - baseline >= 60000)
    { checkpoint("requested-stop"); stopping = true; route.requestStop(); }
}
}
