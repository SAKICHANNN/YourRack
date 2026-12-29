#pragma once
#include <juce_core/juce_core.h>
#include "audio/PatchGraph.h"
#include "LiveSessionReceipt.h"
#include "SessionSnapshot.h"
#include <vector>
#include <cmath>

namespace aura::topology
{
// Immutable discovery data from the prepared worker, not a command channel or a session save.
struct Endpoint
{
    juce::String id, displayName;
    int lane = -2, slot = -1;
    PatchGraph::Kind kind = PatchGraph::Kind::processor;
    int inputPorts = 1;
    bool cabinetVisible = false;
    bool offlineExcluded = false;
    juce::String inputEndpoint; // Optional pure input SUM owned by this channel fader.
    juce::String controlFamily; // Optional built-in fader navigation, never inferred from display names.
};
struct Connection
{
    juce::String source;
    int sourceChannel = 0;
    juce::String destination;
    int destinationChannel = 0, inputPort = 0;
    bool operator==(const Connection&) const = default;
};
struct Snapshot
{
    DWORD workerPid = 0;
    uint64_t workerCreated = 0;
    bool explicitRouting = false;
    std::vector<Endpoint> endpoints;
    std::vector<Connection> connections;
    juce::var presentation;
    double baseSampleRate = 0;
    int oversamplingFactor = 0; // Missing in legacy receipts: internal clock unknown.
};
inline juce::File preparedTopologyFile(const juce::File& directory)
{ return directory.getChildFile("prepared-topology.json"); }
inline juce::String validatePreparedTopology(const Snapshot& value)
{
    if ((value.baseSampleRate != 0 || value.oversamplingFactor != 0)
        && (!std::isfinite(value.baseSampleRate) || value.baseSampleRate < 8000
            || (value.oversamplingFactor != 1 && value.oversamplingFactor != 2 && value.oversamplingFactor != 4 && value.oversamplingFactor != 8)
            || value.baseSampleRate * value.oversamplingFactor > 384000))
        return "Invalid prepared processing clock.";
    if (!value.workerPid || !value.workerCreated || value.endpoints.size() < 4 || value.endpoints.size() > 91
        || value.connections.size() > size_t(PatchGraph::maxConnections)) return "Invalid prepared topology bounds or identity.";
    std::vector<PatchGraph::Node> nodes;
    std::vector<PatchGraph::Connection> cables;
    bool branch[8]{}, slots[9][8]{};
    int laneCount = 0, inputs = 0, sums = 0, outputs = 0;
    for (size_t index = 0; index < value.endpoints.size(); ++index)
    {
        const auto& endpoint = value.endpoints[index];
        if (endpoint.offlineExcluded && (endpoint.kind != PatchGraph::Kind::processor || endpoint.slot < 0))
            return "Invalid excluded prepared machine.";
        if (endpoint.controlFamily.isNotEmpty() && (endpoint.offlineExcluded || endpoint.slot < 0
            || endpoint.kind != PatchGraph::Kind::processor
            || (endpoint.controlFamily != "intuitive-voicing" && endpoint.controlFamily != "intuitive-tone")))
            return "Invalid prepared control family.";
        if (endpoint.id.isEmpty() || endpoint.id.length() > 96 || endpoint.displayName.length() > 256)
            return "Invalid prepared machine identifier or name.";
        for (const auto ch : endpoint.id)
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
                || ch == '-' || ch == '_' || ch == '.')) return "Invalid prepared machine identifier.";
        for (size_t previous = 0; previous < index; ++previous)
            if (value.endpoints[previous].id == endpoint.id) return "Duplicate prepared machine identifier.";
        const bool fixedInput = endpoint.id == "INPUT", fixedSum = endpoint.id == "MIX", fixedOutput = endpoint.id == "OUTPUT";
        if (fixedInput)
        {
            if (endpoint.kind != PatchGraph::Kind::source || endpoint.lane != -2 || endpoint.slot != -1 || endpoint.inputPorts != 0)
                return "Invalid prepared input.";
            ++inputs;
        }
        else if (fixedSum)
        {
            if (endpoint.kind != PatchGraph::Kind::mixer || endpoint.lane != -2 || endpoint.slot != -1 || endpoint.inputPorts != 8)
                return "Invalid prepared main mixer.";
            ++sums;
        }
        else if (fixedOutput)
        {
            if (endpoint.kind != PatchGraph::Kind::sink || endpoint.lane != -1 || endpoint.slot != -1 || endpoint.inputPorts != 1)
                return "Invalid prepared monitor.";
            ++outputs;
        }
        else if (endpoint.kind == PatchGraph::Kind::mixer)
        {
            if (endpoint.lane == -2)
            {
                if (!value.explicitRouting || endpoint.slot != -1 || endpoint.inputPorts != 8)
                    return "Invalid prepared channel input mixer.";
            }
            else
            {
                if (endpoint.lane < 0 || endpoint.lane >= 8 || endpoint.slot != -1 || endpoint.inputPorts != 8 || branch[endpoint.lane])
                    return "Invalid prepared branch mixer.";
                branch[endpoint.lane] = true; laneCount = juce::jmax(laneCount, endpoint.lane + 1);
            }
        }
        else
        {
            if (endpoint.kind != PatchGraph::Kind::processor || endpoint.lane < -1 || endpoint.lane >= 8
                || endpoint.slot < 0 || endpoint.slot >= 8 || (endpoint.inputPorts != 1 && endpoint.inputPorts != 2)) return "Invalid prepared processor location.";
            const int lane = endpoint.lane == -1 ? 8 : endpoint.lane;
            if (slots[lane][endpoint.slot]) return "Duplicate prepared processor location.";
            slots[lane][endpoint.slot] = true;
        }
        nodes.push_back({int(index), endpoint.kind, 0,
            endpoint.kind == PatchGraph::Kind::processor ? endpoint.inputPorts : 1});
    }
    if (inputs != 1 || sums != 1 || outputs != 1 || !laneCount) return "Missing prepared fixed endpoints.";
    for (int lane = 0; lane < 9; ++lane)
    {
        if (lane < laneCount && !branch[lane]) return "Non-contiguous prepared branches.";
        bool gap = false;
        for (int slot = 0; slot < 8; ++slot)
        {
            if (!slots[lane][slot]) gap = true;
            else if (gap || (lane < 8 && !branch[lane])) return "Non-contiguous prepared processor locations.";
        }
    }
    const auto find = [&](const juce::String& id) -> int
    { for (size_t index = 0; index < value.endpoints.size(); ++index) if (value.endpoints[index].id == id) return int(index); return -1; };
    // A pure SUM has no channel controls. Only its existing channel fader
    // owns the binding, and every extra SUM must have exactly one owner.
    std::vector<bool> claimedInputs(value.endpoints.size(), false);
    for (const auto& endpoint : value.endpoints)
    {
        if (endpoint.inputEndpoint.isEmpty()) continue;
        if (!value.explicitRouting || endpoint.kind != PatchGraph::Kind::mixer || endpoint.lane < 0)
            return "Invalid prepared channel input binding owner.";
        const int input = find(endpoint.inputEndpoint);
        if (input < 0) return "Unknown prepared channel input endpoint.";
        const auto& target = value.endpoints[size_t(input)];
        if (target.id == "MIX" || target.kind != PatchGraph::Kind::mixer || target.lane != -2
            || target.slot != -1 || target.inputPorts != 8 || claimedInputs[size_t(input)])
            return "Invalid or duplicate prepared channel input binding.";
        claimedInputs[size_t(input)] = true;
    }
    for (size_t index = 0; index < value.endpoints.size(); ++index)
    {
        const auto& endpoint = value.endpoints[index];
        if (endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == -2 && endpoint.id != "MIX"
            && !claimedInputs[index]) return "Unowned prepared channel input mixer.";
    }
    for (const auto& edge : value.connections)
    {
        const int source = find(edge.source), destination = find(edge.destination);
        if (source < 0 || destination < 0 || edge.inputPort < 0 || edge.inputPort >= value.endpoints[size_t(destination)].inputPorts)
            return "Unknown prepared cable endpoint or input port.";
        cables.push_back({source, edge.sourceChannel, destination, edge.destinationChannel, edge.inputPort});
    }
    // Only structural validation: no processor, plug-in library or physical stream is constructed.
    PatchGraph validation;
    return validation.prepare(nodes, cables, 1);
}
inline juce::String writePreparedTopology(const juce::File& directory, const Snapshot& value)
{
    if (const auto error = validatePreparedTopology(value); error.isNotEmpty()) return error;
    if (!directory.isDirectory()) return "Missing prepared topology directory.";
    auto* object = new juce::DynamicObject;
    const juce::var root(object);
    object->setProperty("workerPid", juce::int64(value.workerPid));
    object->setProperty("workerCreated", juce::String(std::to_string(value.workerCreated)));
    object->setProperty("explicitRouting", value.explicitRouting);
    if (value.baseSampleRate > 0)
    {
        auto* clock = new juce::DynamicObject();
        clock->setProperty("baseSampleRate", value.baseSampleRate);
        clock->setProperty("oversampling", value.oversamplingFactor);
        object->setProperty("processingClock", juce::var(clock));
    }
    if (!value.presentation.isVoid())
    {
        if (!value.presentation.isObject() || juce::JSON::toString(value.presentation).getNumBytesAsUTF8() > 64 * 1024)
            return "Invalid cabinet presentation metadata.";
        object->setProperty("presentation", value.presentation.clone());
    }
    juce::Array<juce::var> endpoints, connections;
    for (const auto& endpoint : value.endpoints)
    {
        auto* record = new juce::DynamicObject;
        record->setProperty("id", endpoint.id); record->setProperty("displayName", endpoint.displayName);
        record->setProperty("lane", endpoint.lane); record->setProperty("slot", endpoint.slot);
        record->setProperty("kind", int(endpoint.kind)); record->setProperty("inputPorts", endpoint.inputPorts);
        record->setProperty("cabinetVisible", endpoint.cabinetVisible);
        if (endpoint.offlineExcluded) record->setProperty("offlineExcluded", true);
        if (endpoint.inputEndpoint.isNotEmpty()) record->setProperty("inputEndpoint", endpoint.inputEndpoint);
        if (endpoint.controlFamily.isNotEmpty()) record->setProperty("controlFamily", endpoint.controlFamily);
        endpoints.add(juce::var(record));
    }
    for (const auto& edge : value.connections)
    {
        auto* record = new juce::DynamicObject;
        record->setProperty("source", edge.source); record->setProperty("sourceChannel", edge.sourceChannel);
        record->setProperty("destination", edge.destination); record->setProperty("destinationChannel", edge.destinationChannel);
        record->setProperty("inputPort", edge.inputPort); connections.add(juce::var(record));
    }
    object->setProperty("endpoints", endpoints); object->setProperty("connections", connections);
    const auto text = juce::JSON::toString(root);
    if (text.getNumBytesAsUTF8() > 1024 * 1024) return "Oversized prepared topology.";
    const auto pending = directory.getChildFile("prepared-topology.pending");
    SessionSnapshot destination;
    if (const auto error = destination.reserve(pending); error.isNotEmpty()) return error;
    if (const auto error = destination.write(root); error.isNotEmpty()) return error;
    // Same-directory publish after complete write/flush/close. Never overwrite a foreign receipt.
    if (!MoveFileW(pending.getFullPathName().toWideCharPointer(), preparedTopologyFile(directory).getFullPathName().toWideCharPointer()))
        return "Cannot publish prepared topology: " + juce::String(GetLastError());
    return {};
}
inline bool readPreparedTopology(const juce::File& file, DWORD pid, uint64_t created, Snapshot& result, juce::String& error)
{
    result = {}; error.clear();
    const auto fail = [&](const juce::String& message) { error = message; return false; };
    if (!pid || !created) return fail("Invalid expected prepared worker identity.");
    const HANDLE handle = CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return fail("Prepared topology unavailable.");
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{handle};
    LARGE_INTEGER bytes{};
    if (!GetFileSizeEx(handle, &bytes) || bytes.QuadPart <= 0 || bytes.QuadPart > 1024 * 1024) return fail("Invalid prepared topology size.");
    juce::MemoryBlock content(size_t(bytes.QuadPart));
    DWORD read = 0;
    if (!ReadFile(handle, content.getData(), DWORD(bytes.QuadPart), &read, nullptr) || read != DWORD(bytes.QuadPart))
        return fail("Incomplete prepared topology read.");
    const auto text = juce::String::fromUTF8(static_cast<const char*>(content.getData()), int(content.getSize()));
    if (size_t(text.getNumBytesAsUTF8()) != content.getSize()
        || !aura::detail::completeLiveReceiptJson(static_cast<const char*>(content.getData()), content.getSize()))
        return fail("Incomplete prepared topology JSON.");
    const auto root = juce::JSON::parse(text);
    if (!root.isObject() || (!root["workerPid"].isInt() && !root["workerPid"].isInt64())
        || juce::int64(root["workerPid"]) != juce::int64(pid) || !root["workerCreated"].isString()
        || root["workerCreated"].toString() != juce::String(std::to_string(created)) || !root["explicitRouting"].isBool())
        return fail("Prepared topology worker identity mismatch.");
    const auto* endpoints = root["endpoints"].getArray(); const auto* connections = root["connections"].getArray();
    if (!endpoints || !connections || endpoints->size() > 91 || connections->size() > PatchGraph::maxConnections)
        return fail("Invalid prepared topology collections.");
    Snapshot candidate{pid, created, bool(root["explicitRouting"]), {}, {}};
    if (root.hasProperty("processingClock"))
    {
        const auto clock = root["processingClock"], base = clock["baseSampleRate"], factor = clock["oversampling"];
        if (!clock.isObject() || (!base.isDouble() && !base.isInt() && !base.isInt64()) || !factor.isInt())
            return fail("Invalid prepared processing clock.");
        candidate.baseSampleRate = double(base); candidate.oversamplingFactor = int(factor);
        if (candidate.baseSampleRate == 0 || candidate.oversamplingFactor == 0)
            return fail("Invalid prepared processing clock.");
    }
    if (root.getDynamicObject()->hasProperty("presentation"))
    {
        if (!root["presentation"].isObject() || juce::JSON::toString(root["presentation"]).getNumBytesAsUTF8() > 64 * 1024)
            return fail("Invalid cabinet presentation metadata.");
        candidate.presentation = root["presentation"].clone();
    }
    for (const auto& record : *endpoints)
    {
        if (!record.isObject() || !record["id"].isString() || !record["displayName"].isString()
            || !record["lane"].isInt() || !record["slot"].isInt() || !record["kind"].isInt() || !record["inputPorts"].isInt()
            || (record.getDynamicObject()->hasProperty("cabinetVisible") && !record["cabinetVisible"].isBool())
            || (record.hasProperty("offlineExcluded") && !record["offlineExcluded"].isBool())
            || (record.hasProperty("controlFamily") && !record["controlFamily"].isString())
            || (record.hasProperty("inputEndpoint") && (!record["inputEndpoint"].isString() || record["inputEndpoint"].toString().isEmpty())))
            return fail("Invalid prepared endpoint record.");
        candidate.endpoints.push_back({record["id"].toString(), record["displayName"].toString(), int(record["lane"]), int(record["slot"]),
            PatchGraph::Kind(int(record["kind"])), int(record["inputPorts"]), bool(record["cabinetVisible"]), bool(record["offlineExcluded"]),
            record["inputEndpoint"].toString(), record["controlFamily"].toString()});
    }
    for (const auto& record : *connections)
    {
        if (!record.isObject() || !record["source"].isString() || !record["destination"].isString()
            || !record["sourceChannel"].isInt() || !record["destinationChannel"].isInt() || !record["inputPort"].isInt())
            return fail("Invalid prepared cable record.");
        candidate.connections.push_back({record["source"].toString(), int(record["sourceChannel"]), record["destination"].toString(),
            int(record["destinationChannel"]), int(record["inputPort"])});
    }
    if (const auto validation = validatePreparedTopology(candidate); validation.isNotEmpty()) return fail(validation);
    result = std::move(candidate); return true;
}
}
