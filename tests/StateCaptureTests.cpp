#include "audio/PluginLibrary.h"
#include "audio/PendingParameterValue.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <future>
#include <thread>

namespace aura
{
namespace
{
using Counter = uint64_t (*)(int);
using Lv2Mode = void (*)(int, int, int);
using VstMode = void (*)(int, int);
constexpr float tolerance = 0.000002f;
bool near(float a, float b) { return std::isfinite(a) && std::abs(a - b) <= tolerance; }
void fill(juce::AudioBuffer<float>& buffer)
{
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        juce::FloatVectorOperations::fill(buffer.getWritePointer(channel), .2f, buffer.getNumSamples());
}
bool samplesEqual(const juce::AudioBuffer<float>& buffer, float expected)
{
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
        for (int sample = 0; sample < buffer.getNumSamples(); ++sample)
            if (!near(buffer.getSample(channel, sample), expected)) return false;
    return true;
}
struct Report
{
    juce::Array<juce::var> checks;
    juce::var diagnostics{new juce::DynamicObject()};
    int failed = 0;
    void check(const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject();
        item->setProperty("name", name); item->setProperty("passed", passed);
        checks.add(juce::var(item)); if (!passed) ++failed;
    }
    void note(const juce::String& key, const juce::var& value)
    { diagnostics.getDynamicObject()->setProperty(key, value); }
    juce::var finish()
    {
        auto* result = new juce::DynamicObject();
        result->setProperty("suite", "real plugin state producers");
        result->setProperty("count", checks.size()); result->setProperty("failed", failed);
        result->setProperty("checks", juce::var(checks)); result->setProperty("diagnostics", diagnostics);
        return juce::var(result);
    }
};
juce::AudioProcessorParameter* gainParameter(juce::AudioProcessor& processor)
{
    for (auto* parameter : processor.getParameters())
        if (parameter->getName(128).equalsIgnoreCase("Gain")) return parameter;
    return nullptr;
}
bool descriptor(PluginLibrary& library, const juce::File& file, const juce::String& format,
                juce::PluginDescription& result)
{
    for (const auto& item : library.scan(file))
        if (item.pluginFormatName == format) { result = item; return true; }
    return false;
}
void prepare(juce::AudioProcessor& processor)
{
    processor.setRateAndBufferSizeDetails(48000, 256);
    processor.prepareToPlay(48000, 256);
}
bool processOnce(juce::AudioProcessor& processor, float expected)
{
    juce::AudioBuffer<float> buffer(2, 256); juce::MidiBuffer midi;
    fill(buffer); processor.processBlock(buffer, midi); return samplesEqual(buffer, expected);
}
// No message-thread sleep or pause handshake is used. The plugin's save latch
// independently observes a completed block on this same hosted instance.
class Processing final
{
public:
    explicit Processing(juce::AudioProcessor& p) : processor(p), thread([this]
    {
        try
        {
            juce::AudioBuffer<float> buffer(2, 256); juce::MidiBuffer midi;
            while (!stop.load(std::memory_order_acquire))
            {
                fill(buffer); midi.clear(); processor.processBlock(buffer, midi);
                const float value = buffer.getSample(0, 0);
                if ((!near(value, .05f) && !near(value, .16f)) || !samplesEqual(buffer, value))
                    invalidOutput.store(true);
                lastOutput.store(value, std::memory_order_release);
                blocks.fetch_add(1, std::memory_order_release);
                std::this_thread::yield();
            }
        }
        catch (...) { exception.store(true); }
        exited.store(true, std::memory_order_release);
    }) {}
    ~Processing() { join(); processor.releaseResources(); }
    void join()
    { stop.store(true, std::memory_order_release); if (thread.joinable()) thread.join(); }
    bool observes(float value)
    {
        const auto start = blocks.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline && !exited.load(std::memory_order_acquire))
        {
            if (blocks.load(std::memory_order_acquire) > start && near(lastOutput.load(std::memory_order_acquire), value))
                return true;
            std::this_thread::yield();
        }
        return false;
    }
    std::atomic<uint64_t> blocks{0};
    std::atomic<float> lastOutput{0};
    std::atomic<bool> invalidOutput{false}, exception{false}, exited{false};
private:
    juce::AudioProcessor& processor;
    std::atomic<bool> stop{false};
    std::thread thread;
};
struct Lv2Reset { Lv2Mode mode; ~Lv2Reset() { if (mode) mode(0, 0, 0); } };
struct VstReset { VstMode mode; ~VstReset() { if (mode) mode(0, 0); } };
void runLv2(Report& report, const juce::File& bundle)
{
    juce::DynamicLibrary module;
    const bool loaded = module.open(bundle.getChildFile("AuraStatePort.dll").getFullPathName());
    report.check("native LV2 fixture module opens", loaded); if (!loaded) return;
    const auto mode = reinterpret_cast<Lv2Mode>(module.getFunction("AuraLv2StateMode"));
    const auto counter = reinterpret_cast<Counter>(module.getFunction("AuraLv2StateCounter"));
    const auto setMarker = reinterpret_cast<int (*)(float)>(module.getFunction("AuraLv2StateSetMarker"));
    const auto getMarker = reinterpret_cast<float (*)()>(module.getFunction("AuraLv2StateGetMarker"));
    report.check("native LV2 producer exports resolve", mode && counter && setMarker && getMarker);
    if (!mode || !counter || !setMarker || !getMarker) return;
    Lv2Reset reset{mode}; mode(0, 0, 0);
    PluginLibrary library; juce::PluginDescription desc;
    const bool discovered = descriptor(library, bundle, "LV2", desc);
    report.check("real PluginLibrary scans LV2 producer", discovered); if (!discovered) return;
    report.note("lv2Uri", desc.fileOrIdentifier);
    auto slot = library.create(desc, 48000, 256, bundle.getFullPathName());
    report.check("real PluginLibrary creates LV2 producer", slot && slot->processor);
    if (!slot || !slot->processor) { report.note("lv2CreateError", slot ? slot->error : "null slot"); return; }
    auto& processor = *slot->processor;
    auto* gain = gainParameter(processor);
    report.check("LV2 raw input gain is exposed as JUCE parameter", gain != nullptr); if (!gain) return;
    prepare(processor); gain->setValueNotifyingHost(.25f);
    const auto overlapStart = counter(3), timeoutStart = counter(4);
    int completed = 0, reloaded = 0; bool portOnly = false, propertyState = false;
    {
        Processing audio(processor);
        report.check("independent LV2 processing reaches gain 0.25", audio.observes(.05f));
        for (int capture = 0; capture < 64; ++capture)
        {
            const bool property = capture >= 32; const float chosen = property ? .8f : .25f;
            if (capture == 32)
            {
                gain->setValueNotifyingHost(chosen);
                report.check("independent LV2 processing reaches gain 0.8", audio.observes(.16f));
            }
            mode(0, property ? 1 : 0, 1);
            const auto before = counter(3), propertyBefore = counter(7);
            juce::MemoryBlock state("historical", 10);
            processor.getStateInformation(state);
            mode(0, property ? 1 : 0, 0); // New instances may prepare while the original continues.
            const bool captured = state.getSize() > 0 && counter(3) == before + 1 && !audio.exited.load();
            report.check("LV2 concurrent capture " + juce::String(capture), captured);
            if (!captured) break; // A failed bounded latch cannot turn this into 64 two-second waits.
            ++completed;
            if (property) propertyState |= counter(7) == propertyBefore + 1;
            else portOnly |= counter(7) == propertyBefore;
            auto fresh = library.create(desc, 48000, 256, bundle.getFullPathName());
            bool restored = fresh && fresh->processor;
            if (restored)
            {
                fresh->processor->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
                prepare(*fresh->processor);
                restored = processOnce(*fresh->processor, .2f * chosen);
                fresh->processor->releaseResources();
            }
            report.check("LV2 fresh-instance raw gain reload " + juce::String(capture), restored);
            if (restored) ++reloaded;
        }
        mode(1, 1, 0); const auto failures = counter(2);
        juce::MemoryBlock failedState("previous nonempty provider state", 32);
        processor.getStateInformation(failedState);
        report.check("actual LV2 save failure erases prior nonempty block", failedState.getSize() == 0 && counter(2) == failures + 1);
        mode(0, 1, 0);
        audio.join();
        report.check("LV2 output stays correct throughout concurrent capture", !audio.invalidOutput.load() && !audio.exception.load());
        report.check("LV2 processing thread joins before destruction or restore", audio.exited.load());
        report.note("lv2AudioBlocks", static_cast<juce::int64>(audio.blocks.load()));
    }
    report.check("all 64 LV2 captures overlap same-instance processing", completed == 64 && counter(3) - overlapStart == 64);
    report.check("all 64 LV2 states restore chosen gain in new instances", reloaded == 64);
    report.check("both port-only and opaque-property LV2 states are captured", portOnly && propertyState);
    report.check("LV2 save latch has no timeout", counter(4) == timeoutStart);
    report.note("lv2Captures", completed); report.note("lv2Reloads", reloaded);
    slot.reset(); // Marker access below is restricted to a single, quiesced instance.
    {
        ProcessGraph engine; engine.protection = false;
        auto insert = library.create(desc, 48000, 256, bundle.getFullPathName());
        const bool created = insert && insert->processor;
        report.check("LV2 state-failure graph creates real producer", created); if (!created) return;
        engine.lanes[0]->slots.push_back(std::move(insert));
        mode(0, 1, 0);
        report.check("LV2 state-failure graph initially prepares", engine.prepare(48000, 256).isEmpty());
        report.check("quiesced single LV2 instance accepts nondefault opaque marker", setMarker(29.75f) == 1 && near(getMarker(), 29.75f));
        mode(1, 1, 0); const auto before = counter(2);
        juce::String error; const auto rejected = engine.session(&error);
        report.check("ProcessGraph rejects actual LV2 producer save failure", rejected.isVoid() && error.contains("LV2") && counter(2) == before + 1);
        report.note("lv2SessionFailure", error);
        const auto prepareError = engine.prepare(96000, 256);
        report.check("LV2 prepare rejects internal producer state failure", prepareError.isNotEmpty() && prepareError.containsIgnoreCase("state capture"));
        juce::AudioBuffer<float> input(2, 256), output(2, 256); fill(input); fill(output);
        engine.process(input.getArrayOfReadPointers(), 2, output.getArrayOfWritePointers(), 2, 256);
        report.check("failed LV2 preparation leaves graph processing at silence", samplesEqual(output, 0));
        report.check("failed LV2 prepare retains opaque marker in old instance", near(getMarker(), 29.75f));
        mode(0, 1, 0);
        report.check("LV2 prepare recovers after producer failure clears", engine.prepare(96000, 256).isEmpty());
        report.check("successful reprepare restores actual nondefault opaque marker", near(getMarker(), 29.75f));
        error.clear(); report.check("LV2 session capture recovers after producer failure", !engine.session(&error).isVoid() && error.isEmpty());
        engine.release(); report.note("lv2PreparationFailure", prepareError);
    }
    report.check("all hosted LV2 fixture instances are reclaimed", counter(6) == 0);
}
void runVst3(Report& report, const juce::File& plugin)
{
    juce::DynamicLibrary module;
    const auto binary = plugin.isDirectory() ? plugin.getChildFile("Contents/x86_64-win/AuraStateFailure.vst3") : plugin;
    const bool loaded = module.open(binary.getFullPathName());
    report.check("native VST3 fixture module opens", loaded); if (!loaded) return;
    const auto mode = reinterpret_cast<VstMode>(module.getFunction("AuraVst3StateSetFailure"));
    const auto counter = reinterpret_cast<Counter>(module.getFunction("AuraVst3StateCounter"));
    const auto setGain = reinterpret_cast<int (*)(float)>(module.getFunction("AuraVst3StateSetGain"));
    report.check("native VST3 producer exports resolve", mode && counter && setGain); if (!mode || !counter || !setGain) return;
    VstReset reset{mode}; mode(0, 0);
    PluginLibrary library; juce::PluginDescription desc;
    const bool discovered = descriptor(library, plugin, "VST3", desc);
    report.check("real PluginLibrary scans VST3 producer", discovered); if (!discovered) return;
    auto slot = library.create(desc, 48000, 256);
    report.check("real PluginLibrary creates native VST3 component and controller", slot && slot->processor);
    if (!slot || !slot->processor) { report.note("vst3CreateError", slot ? slot->error : "null slot"); return; }
    auto& processor = *slot->processor; prepare(processor);
    report.check("native VST3 component processes actual stereo gain", processOnce(processor, .1f));
    report.check("native VST3 component accepts observable nondefault gain", setGain(.8f) == 1 && processOnce(processor, .16f));
    const auto components = counter(0), controllers = counter(2);
    juce::MemoryBlock valid; processor.getStateInformation(valid);
    auto xml = juce::AudioProcessor::getXmlFromBinary(valid.getData(), static_cast<int>(valid.getSize()));
    auto* component = xml ? xml->getChildByName("IComponent") : nullptr;
    juce::MemoryBlock componentState;
    const bool actualBytes = component && componentState.fromBase64Encoding(component->getAllSubText()) && componentState.getSize() == 8;
    report.check("VST3 successful component bytes with optional kNotImplemented controller are accepted",
                 valid.getSize() > 0 && counter(0) == components + 1 && counter(2) == controllers + 1
                 && actualBytes && xml->getChildByName("IEditController") == nullptr);
    mode(1, 0); auto failures = counter(1); auto state = valid;
    processor.getStateInformation(state);
    report.check("actual VST3 component getState failure erases prior block", state.getSize() == 0 && counter(1) == failures + 1);
    {
        const auto live = counter(5);
        auto blocked = library.create(desc, 48000, 256, {}, "00000000000000000000000000000001");
        report.check("required VST3 CID fails closed when real component cannot save preset", !blocked->processor
            && blocked->error.contains("identity could not be verified") && blocked->identity["kind"].toString() == "vst3-cid");
        report.check("failed VST3 identity verification reclaims new component", counter(5) == live);
    }
    mode(0, 1); failures = counter(3); state = valid;
    processor.getStateInformation(state);
    report.check("actual VST3 controller state failure erases prior block", state.getSize() == 0 && counter(3) == failures + 1);
    mode(0, 0); state.reset(); processor.getStateInformation(state);
    report.check("VST3 capture recovers with optional controller state absent", state.getSize() > 0);
    processor.releaseResources(); slot.reset();
    {
        auto fresh = library.create(desc, 48000, 256);
        const bool created = fresh && fresh->processor;
        report.check("VST3 state reload creates independent real instance", created);
        if (created)
        {
            fresh->processor->setStateInformation(valid.getData(), static_cast<int>(valid.getSize()));
            prepare(*fresh->processor);
            report.check("VST3 component state reload processes nondefault expected output", processOnce(*fresh->processor, .16f));
            fresh->processor->releaseResources();
        }
    }
    {
        ProcessGraph engine; engine.protection = false;
        auto insert = library.create(desc, 48000, 256);
        const bool created = insert && insert->processor;
        report.check("VST3 state-failure graph creates real producer", created); if (!created) return;
        insert->missingState = valid; // Historical bytes must never conceal a fresh provider failure.
        engine.lanes[0]->slots.push_back(std::move(insert));
        report.check("VST3 state-failure graph prepares", engine.prepare(48000, 256).isEmpty());
        mode(1, 0); failures = counter(1); juce::String error;
        report.check("ProcessGraph rejects actual VST3 component state failure", engine.session(&error).isVoid() && error.contains("VST3") && counter(1) == failures + 1);
        report.note("vst3ComponentFailure", error);
        mode(0, 1); failures = counter(3); error.clear();
        report.check("ProcessGraph rejects actual VST3 controller state failure", engine.session(&error).isVoid() && error.contains("VST3") && counter(3) == failures + 1);
        report.note("vst3ControllerFailure", error);
        mode(0, 0); error.clear();
        report.check("ProcessGraph accepts successful VST3 component with absent optional controller state", !engine.session(&error).isVoid() && error.isEmpty());
        engine.release();
    }
    report.check("all hosted VST3 fixture components are reclaimed", counter(5) == 0);
    report.note("vst3ComponentSaves", static_cast<juce::int64>(counter(0)));
    report.note("vst3ControllerSaves", static_cast<juce::int64>(counter(2)));
}
} // namespace
juce::var runStateCaptureTests(const juce::File& executable, const juce::File& evidence)
{
    Report report;
    {
        PendingParameterValue value; value.set(.5f, false);
        // An old plugin report arrives on the processing owner while the UI's
        // new target is awaiting its next block. The target must still be sent.
        std::promise<void> ready, deliver;
        auto readyFuture = ready.get_future(), deliverFuture = deliver.get_future();
        bool reportAccepted = true; float sent = 0;
        std::thread processor([&]
        { ready.set_value(); deliverFuture.wait(); reportAccepted = value.fromProcessor(.5f); });
        readyFuture.wait(); value.set(.8f, true); deliver.set_value(); processor.join();
        report.check("late LV2 processor report preserves pending host target and dirty flag",
            !reportAccepted && near(value.get(), .8f) && value.pending());
        report.check("preserved LV2 host target is handed to the next processing block once",
            value.take(sent) && near(sent, .8f) && !value.pending() && !value.take(sent));
        report.check("LV2 processor reports remain available after pending target delivery",
            value.fromProcessor(.7f) && near(value.get(), .7f));
        value.set(.2f, true); value.set(.9f, true);
        report.check("successive LV2 host edits retain the newest unsent target",
            !value.fromProcessor(.2f) && value.take(sent) && near(sent, .9f));
    }
    report.note("executable", executable.getFullPathName()); report.note("evidenceDirectory", evidence.getFullPathName());
    report.note("scope", "Native Windows plugin producer/host/offline graph; no hardware or device start.");
    report.check("state captures execute on JUCE message thread", juce::MessageManager::getInstance()->isThisTheMessageThread());
    const juce::File lv2(AURA_STATE_LV2_PATH), vst3(AURA_STATE_VST3_PATH);
    report.note("lv2Bundle", lv2.getFullPathName()); report.note("vst3Plugin", vst3.getFullPathName());
    try { runLv2(report, lv2); }
    catch (const std::exception& exception) { report.check("LV2 test finishes without unexpected exception", false); report.note("lv2UnexpectedException", exception.what()); }
    catch (...) { report.check("LV2 test finishes without unknown exception", false); }
    try { runVst3(report, vst3); }
    catch (const std::exception& exception) { report.check("VST3 test finishes without unexpected exception", false); report.note("vst3UnexpectedException", exception.what()); }
    catch (...) { report.check("VST3 test finishes without unknown exception", false); }
    return report.finish();
}
} // namespace aura
