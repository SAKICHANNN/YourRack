#include "ApoRackProfile.h"
#include "audio/ChannelAlignmentKernel.h"
#include "audio/CrossfeedKernel.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/PeakLimiterKernel.h"
#include "audio/PluginLibrary.h"
#include "audio/StereoFieldProfile.h"
#include "audio/StereoFieldProcessor.h"
#include <juce_cryptography/juce_cryptography.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <set>

namespace aura
{
namespace
{
struct ApoEffect
{
    const char* id;
    const char* file;
    size_t bytes;
};

// Historical APO order, also used for the CAPX stage IDs. Gain, faders,
// cabling and host mixing are validated separately from effect state.
constexpr std::array<ApoEffect, 5> effects{{
    {"parametric-eq", "eq-profile.eqp", ParametricEqKernel::stateSize},
    {"crossfeed", "crossfeed-profile.xfd", CrossfeedKernel::stateSize},
    {"stereo-field", "stereo-field-profile.stf", StereoFieldKernel::stateSize},
    {"channel-alignment", "channel-alignment-profile.chn", ChannelAlignmentKernel::stateSize},
    {"peak-limiter", "peak-limiter-profile.lmp", PeakLimiterKernel::stateSize}
}};

struct CablePair
{
    juce::String destination;
    unsigned channels = 0;
};

juce::String wording(ApoProfileLanguage language, const char* english, const char* chinese)
{
    return language == ApoProfileLanguage::chinese ? juce::String::fromUTF8(chinese) : juce::String(english);
}

juce::String serialMachines(const ProcessGraph& graph, std::vector<const Slot*>& machines, ApoProfileLanguage language)
{
    std::map<juce::String, CablePair> pairs;
    std::set<juce::String> destinations;
    for (const auto& cable : graph.routingConnections())
    {
        if (cable.inputPort || cable.sourceChannel != cable.destinationChannel
            || cable.sourceChannel < 0 || cable.sourceChannel > 1)
            return wording(language, "Use a straight stereo connection without sends, sidechains or swapped channels.",
                           "请使用立体声直连，取消发送、侧链和交叉接线。");
        auto& pair = pairs[cable.source];
        const auto channel = 1u << unsigned(cable.sourceChannel);
        if ((pair.channels && pair.destination != cable.destination) || (pair.channels & channel))
            return wording(language, "The APO accepts one stereo chain. Remove parallel branches before exporting.",
                           "APO 只接受一条立体声串联链，请先移除并联分支。");
        pair = {cable.destination, pair.channels | channel};
    }
    for (const auto& entry : pairs)
        if (entry.second.channels != 3 || !destinations.insert(entry.second.destination).second)
            return wording(language, "Every step of the APO chain needs one left and one right connection.",
                           "请接通每一段的左右声道，确保每段只有一组立体声线。");

    const auto endpoints = graph.routingEndpoints();
    std::set<juce::String> visited;
    juce::String id(ProcessGraph::inputMachineId);
    while (id != ProcessGraph::outputMachineId)
    {
        const auto edge = pairs.find(id);
        if (edge == pairs.end() || !visited.insert(id).second)
            return wording(language, "Connect INPUT to OUTPUT through one stereo chain.",
                           "请将输入、效果和输出连成一条立体声链。");
        id = edge->second.destination;
        const auto node = std::find_if(endpoints.begin(), endpoints.end(), [&](const auto& endpoint) { return endpoint.id == id; });
        if (node == endpoints.end())
            return wording(language, "The stereo chain refers to an unavailable machine.",
                           "接线中有无法读取的效果，请重新接线后保存预设。");
        if (node->slot >= 0)
        {
            const auto& lane = node->lane < 0 ? graph.master : *graph.lanes[size_t(node->lane)];
            machines.push_back(lane.slots[size_t(node->slot)].get());
        }
    }
    size_t slotCount = graph.master.slots.size();
    for (const auto& lane : graph.lanes) slotCount += lane->slots.size();
    if (visited.size() != pairs.size() || slotCount != machines.size())
        return wording(language, "The rack contains machines or cables outside the exported stereo chain.",
                       "请把所有效果连进同一条立体声链，并移除链外的接线。");
    return {};
}

bool hasOnlySupportedMachines(const juce::var& rack)
{
    const auto validLane = [](const juce::var& lane)
    {
        const auto* slots = lane["slots"].getArray();
        return slots && std::all_of(slots->begin(), slots->end(), [](const auto& slot)
        {
            const auto id = slot["builtin"].toString();
            const auto identity = slot["identity"];
            return identity["format"].toString() == "Internal" && identity["kind"].toString() == "builtin"
                && identity["value"].toString() == id && identity["builtinVersion"] == juce::var(1)
                && std::any_of(effects.begin(), effects.end(), [&](const auto& effect) { return id == effect.id; });
        });
    };
    const auto* lanes = rack["lanes"].getArray();
    return lanes && validLane(rack["master"]) && std::all_of(lanes->begin(), lanes->end(), validLane);
}
}

juce::Result exportApoRackProfile(const juce::File& session, const juce::File& destination)
{
    return exportApoRackProfile(session, destination, ApoProfileLanguage::english);
}

juce::Result exportApoRackProfile(const juce::File& session, const juce::File& destination, ApoProfileLanguage language)
{
    const auto say = [language](const char* english, const char* chinese) { return wording(language, english, chinese); };
    const auto fail = [&](const char* english, const char* chinese) { return juce::Result::fail(say(english, chinese)); };
    if (destination.exists()) return fail("Choose a new APO profile directory.", "请使用新的 APO 配置文件夹。");
    juce::FileInputStream input(session);
    constexpr auto maxRackBytes = 32 * 1024 * 1024;
    const auto length = input.getTotalLength();
    if (input.failedToOpen() || length <= 0 || length > maxRackBytes)
        return fail("Open a saved YourRack session under 32 MiB.", "请打开一个可读取且小于 32 MiB 的已保存预设。");
    juce::MemoryBlock document;
    input.readIntoMemoryBlock(document, int(length + 1));
    if (document.getSize() != size_t(length))
        return fail("The session changed while reading it. Save the rack and try again.", "读取时预设已变化，请重新保存再导出。");
    const auto* data = static_cast<const char*>(document.getData());
    const auto size = int(document.getSize());
    juce::var rack;
    if (!juce::CharPointer_UTF8::isValidString(data, size)
        || juce::JSON::parse(juce::String::fromUTF8(data, size), rack).failed() || !rack.isObject()
        || (rack["schema"] != juce::var(2) && rack["schema"] != juce::var(3)))
        return fail("Save the rack in the current YourRack session format before exporting.",
                    "请用当前版本的 YourRack 保存预设，再重新导出。");
    if (!hasOnlySupportedMachines(rack))
        return fail("Use Parametric EQ, Crossfeed, Stereo Field, Channel Alignment or Peak Limiter for an APO profile.",
                    "这份预设中有效果无法导出。APO 支持最小相位参数 EQ、耳机串音、立体声场、声道校准和峰值限幅器。");

    PluginLibrary library(PluginLibrary::FormatLoading::onDemand);
    auto graph = std::make_unique<ProcessGraph>();
    if (auto error = graph->loadSession(rack, library); error.isNotEmpty())
        return juce::Result::fail(say("", "无法读取预设。\n") + error);
    if (graph->hasMissing())
        return fail("A native effect has missing or invalid saved settings.", "有内置效果的参数缺失或损坏，请修复预设后重试。");
    if (graph->getOversamplingFactor() != 1 || graph->getOutputGuardMode() != ProcessGraph::OutputGuardMode::hardClip
        || graph->protection.load())
        return fail("Use 1x processing and turn off MASTER protection. Add the Peak Limiter machine for APO peak protection.",
                    "请设为 1× 处理并关闭总输出保护。需要峰值保护时，可在链尾加入峰值限幅器。");
    const auto centeredStrip = [](const Lane& lane)
    { return lane.pan.load() == 0 && !lane.mute.load() && !lane.solo.load(); };
    const auto inputDb = graph->sourceGainDb.load();
    if (inputDb > 0)
        return fail("APO export supports INPUT attenuation. Set INPUT to 0 dB or lower.",
                    "APO 导出支持输入衰减，请将输入电平设为 0 dB 或更低。");
    const auto inputGain = juce::Decibels::decibelsToGain(inputDb);
    const auto outputDb = graph->master.gainDb.load();
    if (outputDb > 0)
        return fail("APO export supports OUTPUT attenuation. Set OUTPUT to 0 dB or lower.",
                    "APO 导出支持输出衰减，请将输出音量设为 0 dB 或更低。");
    const auto outputGain = juce::Decibels::decibelsToGain(outputDb);
    if (!centeredStrip(graph->master)
        || !std::all_of(graph->lanes.begin(), graph->lanes.end(), [&](const auto& lane)
            { return lane->gainDb.load() == 0 && centeredStrip(*lane); }))
        return fail("Reset mixer levels to 0 dB, center pan and clear mute and solo before exporting.",
                    "请将混音台的电平复位到 0 dB、声像回中，并关闭静音与独听。");

    std::vector<const Slot*> machines;
    if (auto error = serialMachines(*graph, machines, language); error.isNotEmpty()) return juce::Result::fail(error);
    if (machines.empty()) return fail("Add a supported effect before exporting an APO profile.", "请先添加一个 APO 支持的效果。");
    std::array<juce::MemoryBlock, effects.size()> payloads;
    std::vector<size_t> order;
    for (const auto* machine : machines)
    {
        if (machine->bypass.load() || machine->offlineExcluded || machine->nodeGainDb.load() != 0
            || machine->hostMix.load() != 1 || machine->externalSidechain)
            return juce::Result::fail(machine->description.name + say(
                " must be enabled, at 0 dB node gain and 100% wet with its main inputs.",
                " 需启用，使用主输入、0 dB 增益和 100% 处理声。"));
        const auto effect = std::find_if(effects.begin(), effects.end(),
            [&](const auto& spec) { return machine->builtin == spec.id; });
        if (effect == effects.end()) return fail("An effect in this chain cannot be exported.", "此链中有效果无法导出。");
        const auto index = size_t(effect - effects.begin());
        auto& payload = payloads[index];
        if (payload.getSize() != 0)
            return juce::Result::fail(machine->description.name + say(
                " can only appear once in an APO profile.", " 在同一份 APO 配置中只能出现一次。"));
        if (auto* eq = dynamic_cast<ParametricEqProcessor*>(machine->processor.get()))
            eq->getCurrentProfileState(payload); // Only the selected A/B bank is audible.
        else if (auto* field = dynamic_cast<StereoFieldProcessor*>(machine->processor.get()))
        {
            StereoFieldProfileBytes bytes{};
            if (encodeStereoFieldProfile(field->settings(), bytes))
                payload.replaceAll(bytes.data(), bytes.size());
        }
        else
            machine->processor->getStateInformation(payload);
        if (payload.getSize() != effect->bytes)
            return juce::Result::fail(say("Cannot export saved settings for ", "无法导出此效果的参数。\n") + machine->description.name);
        order.push_back(index);
    }

    std::error_code directoryError;
    const auto fullPath = destination.getFullPathName();
    const std::filesystem::path path(reinterpret_cast<const char8_t*>(fullPath.toRawUTF8()));
    if (!std::filesystem::create_directory(path, directoryError))
        return fail("Cannot create the new APO profile directory.", "无法创建配置文件夹，请选择可写入的位置。");
    juce::Array<juce::var> files;
    for (const auto i : order)
    {
        const auto& payload = payloads[i];
        if (!destination.getChildFile(effects[i].file).replaceWithData(payload.getData(), payload.getSize()))
            return juce::Result::fail(say("Cannot save the APO state file for ", "无法写入此效果的配置。\n") + effects[i].id);
        auto* entry = new juce::DynamicObject();
        entry->setProperty("effect", effects[i].id);
        entry->setProperty("file", effects[i].file);
        entry->setProperty("bytes", int(payload.getSize()));
        entry->setProperty("sha256", juce::SHA256(payload).toHexString());
        files.add(juce::var(entry));
    }
    auto* manifest = new juce::DynamicObject();
    // Old packagers must reject profiles they would process in the wrong order.
    const bool reordered = !std::is_sorted(order.begin(), order.end());
    manifest->setProperty("schema", outputGain != 1.f ? 4 : (reordered ? 3 : (inputGain == 1.f ? 1 : 2)));
    if (inputGain != 1.f)
        manifest->setProperty("inputGainLinear", double(inputGain));
    if (outputGain != 1.f)
        manifest->setProperty("outputGainLinear", double(outputGain));
    manifest->setProperty("sourceSha256", juce::SHA256(document).toHexString());
    manifest->setProperty("profiles", juce::var(files));
    // The manifest is the commit point. Before it exists the package tool
    // cannot adopt a directory left behind by an interrupted write.
    return destination.getChildFile("apo-profile.json").replaceWithText(juce::JSON::toString(juce::var(manifest)))
        ? juce::Result::ok() : fail("Cannot save the APO profile manifest.", "无法写入 APO 配置清单。");
}
}
