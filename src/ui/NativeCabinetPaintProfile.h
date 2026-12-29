#pragma once
#include "SignalCabinet.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#include <chrono>
#include <memory>
#include <utility>
#if JUCE_DIRECT2D_METRICS
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_graphics/native/juce_Direct2DMetrics_windows.h>
#endif

namespace aura
{
// Explicit child-process developer capture only. An independent opt-in can
// drive finite JUCE viewport wheel calls; no OS input, audio or parameters.
// Component walls overlap descendants.
class NativeCabinetPaintProfile final : private juce::Timer, private juce::ComponentListener
{
public:
    static std::unique_ptr<NativeCabinetPaintProfile> fromEnvironment(juce::Component& root)
    {
        const auto path = juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_PROFILE", {});
        if (path.isEmpty()) return {};
        auto* messages = juce::MessageManager::getInstanceWithoutCreating();
        if (!messages || !messages->isThisTheMessageThread() || !juce::File::isAbsolutePath(path)
            || path.containsChar(0) || path.length() >= 32768) return {};
        const juce::File file(path);
        auto* peer = root.getPeer(); DWORD owner = 0;
        const auto hwnd = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
        if (!file.hasFileExtension("json") || file.exists() || !file.getParentDirectory().isDirectory()
            || !hwnd || !IsWindow(hwnd) || !GetWindowThreadProcessId(hwnd, &owner) || owner != GetCurrentProcessId()) return {};
        return std::unique_ptr<NativeCabinetPaintProfile>(new NativeCabinetPaintProfile(root, file));
    }
    ~NativeCabinetPaintProfile() override { finish("observer-destroyed"); }
    void finish(const char* reason)
    {
        if (finished) return;
        finished = true; active = false; stopTimer();
        const auto ended = juce::Time::getHighResolutionTicks();
        const auto threadEnd = cpu(false), processEnd = cpu(true);
        for (size_t index = 0; index < componentCount; ++index)
            if (entries[index].component) entries[index].component->removeComponentListener(this);
        auto* object = new juce::DynamicObject; juce::var result(object);
        object->setProperty("reason", reason); object->setProperty("captured", captured);
        object->setProperty("pid", juce::int64(GetCurrentProcessId())); object->setProperty("messageThreadId", juce::int64(threadId));
        object->setProperty("requestedUtc", requestedUtc); object->setProperty("startedUtc", startedUtc);
        object->setProperty("completedUtc", juce::Time::getCurrentTime().toISO8601(true));
        object->setProperty("settleRequestedMs", 30000); object->setProperty("captureRequestedMs", 20000);
        object->setProperty("settleActualMs", captured ? ms(started - requested) : -1.0);
        const double wall = captured ? ms(ended - started) : 0;
        object->setProperty("captureWallMs", wall);
        const double threadMs = captured && threadStart >= 0 && threadEnd >= threadStart ? double(threadEnd - threadStart) / 10000.0 : -1;
        const double processMs = captured && processStart >= 0 && processEnd >= processStart ? double(processEnd - processStart) / 10000.0 : -1;
        object->setProperty("messageThreadCpuMs", threadMs); object->setProperty("processCpuMs", processMs);
        object->setProperty("messageThreadOneCorePercent", wall > 0 && threadMs >= 0 ? threadMs * 100 / wall : -1);
        object->setProperty("processOneCorePercent", wall > 0 && processMs >= 0 ? processMs * 100 / wall : -1);
        object->setProperty("captureStartQpc", juce::String(started)); object->setProperty("captureEndQpc", juce::String(ended));
        object->setProperty("qpcFrequency", juce::String(juce::Time::getHighResolutionTicksPerSecond()));
        object->setProperty("before", before); object->setProperty("after", scene());
        object->setProperty("nativeD2DMetrics", finishNativeMetrics());
        object->setProperty("trackedComponents", int(componentCount)); object->setProperty("componentCapacity", int(entries.size()));
        object->setProperty("untrackedSelectedAtStart", juce::int64(untrackedAtStart));
        object->setProperty("untrackedSelectedAtEnd", root ? juce::int64(scan(*root, false)) : juce::int64(-1));
        object->setProperty("deletedComponents", juce::int64(deleted));
        object->setProperty("rootPaintCallbacks", juce::int64(rootCallbacks));
        object->setProperty("storedRootFrames", int(frameCount)); object->setProperty("rootFrameCapacity", int(frames.size()));
        object->setProperty("droppedRootFrames", juce::int64(droppedFrames));
        juce::Array<juce::var> rows;
        for (size_t index = 0; index < componentCount; ++index)
        {
            const auto& entry = entries[index]; auto* row = new juce::DynamicObject;
            row->setProperty("kind", entry.kind); row->setProperty("id", entry.id); row->setProperty("label", entry.label);
            row->setProperty("visibleAtStart", entry.visibleAtStart); row->setProperty("deleted", entry.component == nullptr);
            row->setProperty("boundsAtStart", entry.bounds); row->setProperty("paintCallbacks", juce::int64(entry.callbacks));
            row->setProperty("ownWallMs", entry.own); row->setProperty("subtreeWallMs", entry.total);
            row->setProperty("maxOwnWallMs", entry.maxOwn); row->setProperty("maxSubtreeWallMs", entry.maxTotal);
            row->setProperty("cacheReads", juce::int64(entry.reads)); row->setProperty("cacheWrites", juce::int64(entry.writes));
            rows.add(juce::var(row));
        }
        object->setProperty("componentPaints", rows);
        juce::Array<juce::var> samples;
        for (size_t index = 0; index < frameCount; ++index)
        {
            const auto& frame = frames[index]; auto* row = new juce::DynamicObject;
            row->setProperty("callbackQpc", juce::String(frame.completed)); row->setProperty("callbackOffsetMs", ms(frame.completed - started));
            row->setProperty("estimatedStartOffsetMs", ms(frame.completed - started) - frame.total);
            row->setProperty("inclusiveWallMs", frame.total); row->setProperty("ownWallMs", frame.own);
            row->setProperty("callbackIntervalMs", frame.interval); row->setProperty("mixer", frame.mixer);
            row->setProperty("cameraScale", frame.scale); row->setProperty("cameraAnimating", frame.animating);
            row->setProperty("viewportWidth", frame.width); row->setProperty("viewportHeight", frame.height);
            row->setProperty("viewX", frame.viewX); row->setProperty("viewY", frame.viewY);
            samples.add(juce::var(row));
        }
        object->setProperty("rootComponentPaints", samples);
        object->setProperty("apiWheelRequested", wheelRequested);
        juce::Array<juce::var> wheelSamples;
        for (size_t index = 0; index < wheelCount; ++index)
        {
            const auto& sample = wheels[index]; auto* row = new juce::DynamicObject;
            row->setProperty("accepted", sample.accepted);
            row->setProperty("beginQpc", juce::String(sample.begin));
            row->setProperty("endQpc", juce::String(sample.end));
            row->setProperty("deltaY", sample.delta); row->setProperty("scaleBefore", sample.scale);
            row->setProperty("animatingAfter", sample.animating);
            wheelSamples.add(juce::var(row));
        }
        object->setProperty("apiWheelCalls", wheelSamples);
        object->setProperty("interpretation", "Actual native authoring-child ComponentPaintDiagnostics; root callback QPC is completion, estimated start subtracts inclusive wall. Callbacks are not WM_PAINT, DWM presentation/FPS, GPU completion or input latency. Card subtree includes cache image composition; own may be zero. Subtree durations overlap and must not be summed. Aggregate GetThreadTimes/GetProcessTimes use OS accounting granularity; observer overhead is included. Tracking is a capture-start snapshot; new components are counted as missing at end. No input, audio, parameter values, screenshots or window text captured; toolbar button title/text fallback is UI attribution only.");
        object->setProperty("apiWheelInterpretation", "Only YOURRACK_NATIVE_PAINT_WHEEL=1 enables synthetic JUCE viewport calls during capture seconds 3..18, at most 150 calls. These are not native messages or physical input; no real cursor is moved. No catch-up bursts. No captured user input or parameter edits.");
        const auto json = juce::JSON::toString(result); const auto bytes = json.toUTF8();
        const auto handle = CreateFileW(output.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE)
        { DWORD written = 0; WriteFile(handle, bytes.getAddress(), DWORD(bytes.sizeInBytes() - 1), &written, nullptr); CloseHandle(handle); }
    }
private:
    void beginNativeMetrics()
    {
       #if JUCE_DIRECT2D_METRICS
        auto* peer = root ? root->getPeer() : nullptr;
        const auto hwnd = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
        DWORD owner = 0;
        auto* hub = juce::Direct2DMetricsHub::getInstanceWithoutCreating();
        if (!hub || !hwnd || !IsWindow(hwnd) || !GetWindowThreadProcessId(hwnd, &owner) || owner != GetCurrentProcessId()) return;
        const juce::ScopedLock lock(hub->lock);
        if (auto metrics = hub->getMetricsForWindowHandle(hwnd))
        {
            metrics->reset();
            nativeMetricsWindow = hwnd; nativeMetricsPeer = peer;
        }
       #endif
    }
    juce::var finishNativeMetrics() const
    {
        auto* result = new juce::DynamicObject; juce::var value(result);
       #if JUCE_DIRECT2D_METRICS
        result->setProperty("compiled", true);
        result->setProperty("resetAtCapture", nativeMetricsWindow != nullptr);
        auto* peer = root ? root->getPeer() : nullptr;
        const auto hwnd = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
        DWORD owner = 0;
        const bool same = nativeMetricsWindow && peer == nativeMetricsPeer && hwnd == nativeMetricsWindow
            && IsWindow(hwnd) && GetWindowThreadProcessId(hwnd, &owner) && owner == GetCurrentProcessId();
        result->setProperty("sameOwnedPeer", same);
        auto* hub = juce::Direct2DMetricsHub::getInstanceWithoutCreating();
        struct Reading { juce::int64 count = 0; double mean = 0, minimum = 0, maximum = 0, deviation = 0; };
        std::array<Reading, 3> readings{};
        bool found = false;
        if (hub && same)
        {
            // Copy only numbers under the upstream lock; JSON file output is
            // performed later by finish(), after the lock and Ptr are gone.
            const juce::ScopedLock lock(hub->lock);
            if (auto metrics = hub->getMetricsForWindowHandle(hwnd))
            {
                found = true; size_t item = 0;
                for (const int index : {juce::Direct2DMetrics::messageThreadPaintDuration,
                    juce::Direct2DMetrics::endDrawDuration, juce::Direct2DMetrics::present1Duration})
                {
                    const auto& accumulator = metrics->getAccumulator(size_t(index));
                    auto& reading = readings[item++]; reading.count = juce::int64(accumulator.getCount());
                    if (reading.count > 0)
                    {
                        reading.mean = accumulator.getAverage(); reading.minimum = accumulator.getMinValue();
                        reading.maximum = accumulator.getMaxValue(); reading.deviation = accumulator.getStandardDeviation();
                    }
                }
            }
        }
        result->setProperty("metricsFound", found);
        if (found)
        {
            result->setProperty("windowHandle", juce::String(uint64_t(reinterpret_cast<uintptr_t>(hwnd))));
            const std::array<const char*, 3> names{"messageThreadPaintDuration", "endDrawDuration", "present1Duration"};
            juce::Array<juce::var> rows;
            for (size_t item = 0; item < readings.size(); ++item)
            {
                const auto& reading = readings[item]; auto* row = new juce::DynamicObject;
                row->setProperty("name", names[item]); row->setProperty("count", reading.count);
                if (reading.count > 0)
                {
                    row->setProperty("meanMs", reading.mean); row->setProperty("minMs", reading.minimum);
                    row->setProperty("maxMs", reading.maximum); row->setProperty("stdDevMs", reading.deviation);
                }
                rows.add(juce::var(row));
            }
            result->setProperty("accumulators", rows);
        }
       #else
        result->setProperty("compiled", false);
       #endif
        result->setProperty("interpretation", "Pinned upstream JUCE optional metrics, reset at capture start for the exact own peer. Cumulative accumulator statistics, not getSum last-frame values. messageThreadPaintDuration includes paint attempts; present1Duration includes its entire wrapper and possible early returns. Categories are not paired frame samples; do not sum or subtract their maxima/means. Instrumented CPU wall time includes metrics/observer overhead, not GPU completion, presented FPS or ordinary-window lag proof.");
        return value;
    }
    struct Entry
    {
        juce::Component* component = nullptr; juce::String kind, id, label, bounds; bool visibleAtStart = false;
        uint64_t callbacks = 0, reads = 0, writes = 0;
        double own = 0, total = 0, maxOwn = 0, maxTotal = 0;
    };
    struct Frame
    {
        juce::int64 completed = 0; double total = 0, own = 0, interval = -1;
        float scale = 0, viewX = 0, viewY = 0; int width = 0, height = 0; bool mixer = false, animating = false;
    };
    struct Wheel
    {
        juce::int64 begin = 0, end = 0; float delta = 0, scale = 0; bool accepted = false, animating = false;
    };
    NativeCabinetPaintProfile(juce::Component& component, juce::File file)
        : root(&component), rootAddress(&component), output(std::move(file)), requested(juce::Time::getHighResolutionTicks()),
          threadId(GetCurrentThreadId()), requestedUtc(juce::Time::getCurrentTime().toISO8601(true))
    {
        wheelRequested = juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_WHEEL", {}) == "1";
        startTimer(100);
    }
    static double ms(juce::int64 ticks) { return juce::Time::highResolutionTicksToSeconds(ticks) * 1000.0; }
    static juce::int64 cpu(bool process)
    {
        FILETIME created{}, exited{}, kernel{}, user{};
        const bool valid = process ? GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) != FALSE
                                   : GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user) != FALSE;
        return valid ? juce::int64((uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime)
                     + juce::int64((uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime) : -1;
    }
    bool tracked(const juce::Component& component) const
    {
        for (size_t index = 0; index < componentCount; ++index) if (entries[index].component == &component) return true;
        return false;
    }
    size_t select(juce::Component& component, const char* kind, bool attach)
    {
        if (tracked(component)) return 0;
        if (!attach) return 1;
        if (componentCount == entries.size()) { ++untrackedAtStart; return 0; }
        auto& entry = entries[componentCount++]; entry.component = &component; entry.kind = kind;
        entry.id = component.getComponentID(); entry.label = entry.id;
        if (entry.label.isEmpty()) if (auto* button = dynamic_cast<juce::Button*>(&component))
            entry.label = button->getTitle().isNotEmpty() ? button->getTitle() : button->getButtonText();
        if (entry.label.isEmpty()) entry.label = kind;
        entry.label = entry.label.substring(0, 96); entry.bounds = component.getBounds().toString(); entry.visibleAtStart = component.isShowing();
        component.addComponentListener(this); return 0;
    }
    size_t scan(juce::Component& component, bool attach)
    {
        size_t missing = 0;
        if (&component == rootAddress) missing += select(component, "RackView", attach);
        if (auto* current = dynamic_cast<SignalCabinet*>(&component))
        {
            if (attach && !cabinet) cabinet = current;
            missing += select(component, "SignalCabinet", attach);
            for (auto* child : component.getChildren()) if (dynamic_cast<juce::Button*>(child) || dynamic_cast<juce::Label*>(child))
                missing += select(*child, "cabinet-toolbar", attach);
        }
        if (dynamic_cast<SignalCabinet::Card*>(&component)) return missing + select(component, "Card", attach);
        if (dynamic_cast<MonoPatchPanel*>(&component) && component.isShowing()) missing += select(component, "MonoPatchPanel", attach);
        for (auto* child : component.getChildren()) missing += scan(*child, attach);
        if (&component == rootAddress) for (auto* child : component.getChildren())
            if (dynamic_cast<juce::Button*>(child) || dynamic_cast<juce::Label*>(child)) missing += select(*child, "rack-toolbar-footer", attach);
        return missing;
    }
    juce::var scene() const
    {
        auto* object = new juce::DynamicObject; object->setProperty("rootAvailable", root != nullptr);
        if (root)
        {
            object->setProperty("rootBounds", root->getBounds().toString()); object->setProperty("rootShowing", root->isShowing());
            object->setProperty("rootOpaque", root->isOpaque());
            if (auto* peer = root->getPeer())
            {
                const auto hwnd = static_cast<HWND>(peer->getNativeHandle());
                DWORD owner = 0;
                const bool owned = hwnd && IsWindow(hwnd) && GetWindowThreadProcessId(hwnd, &owner) && owner == GetCurrentProcessId();
                object->setProperty("hwnd", juce::String(uint64_t(reinterpret_cast<uintptr_t>(hwnd))));
                object->setProperty("nativeOwned", owned);
                object->setProperty("nativeVisible", owned && IsWindowVisible(hwnd) != FALSE);
                object->setProperty("nativeChild", owned && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0);
                object->setProperty("dpiScale", peer->getPlatformScaleFactor());
                const auto engine = peer->getCurrentRenderingEngine();
                const auto names = peer->getAvailableRenderingEngines();
                object->setProperty("renderingEngineIndex", engine);
                object->setProperty("renderingEngine", juce::isPositiveAndBelow(engine, names.size()) ? names[engine] : "unknown");
            }
        }
        if (cabinet)
        {
            object->setProperty("cabinetBounds", cabinet->getBounds().toString()); object->setProperty("mixer", cabinet->isMixerView());
            object->setProperty("viewportBounds", cabinet->viewport.getBounds().toString()); object->setProperty("cameraScale", cabinet->nodeViewScale());
            object->setProperty("viewPosition", (cabinet->isMixerView() ? cabinet->viewport.getViewPosition().toFloat()
                : cabinet->nodeCameraPosition()).toString());
            object->setProperty("cameraAnimating", cabinet->nodeCameraAnimating());
        }
        return juce::var(object);
    }
    void timerCallback() override
    {
        if (!root) { finish("root-destroyed"); return; }
        const auto now = juce::Time::getHighResolutionTicks();
        if (!captured && ms(now - requested) >= 30000)
        {
            scan(*root, true); before = scene(); started = juce::Time::getHighResolutionTicks();
            beginNativeMetrics();
            threadStart = cpu(false); processStart = cpu(true); startedUtc = juce::Time::getCurrentTime().toISO8601(true);
            captured = active = true;
        }
        else if (active && ms(now - started) >= 20000) finish("completed");
        if (active && wheelRequested && cabinet && !cabinet->isMixerView()
            && ms(now - started) >= 3000 && ms(now - started) < 18000 && wheelCount < wheels.size())
        {
            // Target the viewport itself, never a knob, fader or text editor.
            // Use the same bounded JUCE path as the existing camera fixture.
            auto& viewport = cabinet->viewport;
            constexpr std::array<juce::Point<float>, 5> anchors{{{.5f, .5f}, {.28f, .32f}, {.72f, .32f}, {.28f, .68f}, {.72f, .68f}}};
            const auto anchor = anchors[wheelAnchor];
            const auto point = viewport.getLocalBounds().toFloat().getRelativePoint(anchor.x, anchor.y);
            const auto time = juce::Time::getCurrentTime();
            juce::MouseEvent event(juce::Desktop::getInstance().getMainMouseSource(), point, {},
                0, 0, 0, 0, 0, &viewport, &viewport, time, point, time, 0, false);
            juce::MouseWheelDetails wheel{}; wheel.deltaY = (wheelCount / 8) % 2 ? -.06f : .06f;
            auto& sample = wheels[wheelCount++]; sample.scale = cabinet->nodeViewScale(); sample.delta = wheel.deltaY;
            sample.begin = juce::Time::getHighResolutionTicks(); sample.accepted = viewport.wheel && viewport.wheel(event, wheel);
            sample.end = juce::Time::getHighResolutionTicks(); sample.animating = cabinet->nodeCameraAnimating();
            if (!sample.accepted) wheelAnchor = (wheelAnchor + 1) % anchors.size();
        }
    }
    void componentBeingDeleted(juce::Component& component) override
    {
        for (size_t index = 0; index < componentCount; ++index) if (entries[index].component == &component)
        { entries[index].component = nullptr; ++deleted; }
        if (&component == rootAddress) finish("root-destroyed");
    }
    void componentPainted(juce::Component& component, const juce::ComponentPaintDiagnostics& diagnostics) override
    {
        if (!active) return;
        using Milliseconds = std::chrono::duration<double, std::milli>;
        const auto own = diagnostics.paintDuration.get<Milliseconds>(), total = diagnostics.totalPaintDuration.get<Milliseconds>();
        for (size_t index = 0; index < componentCount; ++index) if (entries[index].component == &component)
        {
            auto& entry = entries[index]; ++entry.callbacks; entry.own += own; entry.total += total;
            entry.maxOwn = juce::jmax(entry.maxOwn, own); entry.maxTotal = juce::jmax(entry.maxTotal, total);
            entry.reads += diagnostics.readFromCache; entry.writes += diagnostics.wroteToCache; break;
        }
        if (&component != rootAddress) return;
        ++rootCallbacks; const auto now = juce::Time::getHighResolutionTicks();
        if (frameCount < frames.size())
        {
            auto& frame = frames[frameCount++]; frame.completed = now; frame.own = own; frame.total = total;
            frame.interval = previousRoot ? ms(now - previousRoot) : -1;
            if (cabinet)
            {
                frame.scale = cabinet->nodeViewScale(); frame.animating = cabinet->nodeCameraAnimating(); frame.mixer = cabinet->isMixerView();
                frame.width = cabinet->viewport.getWidth(); frame.height = cabinet->viewport.getHeight();
                const auto position = frame.mixer ? cabinet->viewport.getViewPosition().toFloat() : cabinet->nodeCameraPosition();
                frame.viewX = position.x; frame.viewY = position.y;
            }
        }
        else ++droppedFrames;
        previousRoot = now;
    }
    juce::Component::SafePointer<juce::Component> root; juce::Component* rootAddress = nullptr;
    juce::Component::SafePointer<SignalCabinet> cabinet;
    juce::File output; juce::int64 requested = 0, started = 0, previousRoot = 0, threadStart = -1, processStart = -1;
    DWORD threadId = 0; juce::String requestedUtc, startedUtc; juce::var before;
    bool captured = false, active = false, finished = false;
   #if JUCE_DIRECT2D_METRICS
    HWND nativeMetricsWindow = nullptr;
    const juce::ComponentPeer* nativeMetricsPeer = nullptr;
   #endif
    std::array<Entry, 128> entries{}; size_t componentCount = 0;
    std::array<Frame, 2048> frames{}; size_t frameCount = 0;
    bool wheelRequested = false; std::array<Wheel, 150> wheels{}; size_t wheelCount = 0, wheelAnchor = 0;
    uint64_t untrackedAtStart = 0, deleted = 0, rootCallbacks = 0, droppedFrames = 0;
};
}
