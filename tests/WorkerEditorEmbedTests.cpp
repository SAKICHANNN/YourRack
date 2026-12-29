#include "audio/PluginLibrary.h"
#include "audio/ProcessGraph.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "transport/WorkerProcess.h"
#include "transport/WorkerControlClient.h"
#include "transport/WorkerControlBridge.h"
#include "transport/LiveSessionReceipt.h"
#include "transport/PreparedTopology.h"
#include "ui/NativeAuthoringHost.h"
#include <cmath>

namespace aura
{
namespace
{
struct HiddenEditorHost
{
    HWND parent = nullptr, slot = nullptr;
    control::EditorHost description{};
    juce::String nonce;
    HiddenEditorHost()
    {
        parent = CreateWindowExW(0, L"STATIC", L"AURA hidden editor fixture", WS_POPUP,
            137, 83, 1200, 900, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        slot = parent ? CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            29, 41, 700, 440, parent, nullptr, GetModuleHandleW(nullptr), nullptr) : nullptr;
        nonce = juce::Uuid().toString();
        description.hwnd = uint64_t(reinterpret_cast<uintptr_t>(slot));
        description.ownerPid = GetCurrentProcessId(); description.ownerCreated = nativeProcessCreation(GetCurrentProcess());
        std::copy_n(nonce.toRawUTF8(), description.nonce.size(), description.nonce.begin());
        if (slot) SetPropW(slot, ("AuraCabinetHost-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1)));
    }
    ~HiddenEditorHost() { if (slot) DestroyWindow(slot); if (parent) DestroyWindow(parent); }
    void loseBinding() { if (slot) RemovePropW(slot, ("AuraCabinetHost-" + nonce).toWideCharPointer()); }
    bool holdsHiddenChild(const control::EditorSurface& surface) const
    {
        const auto child = reinterpret_cast<HWND>(uintptr_t(surface.hwnd));
        return slot && child && GetParent(child) == slot && surface.nonce == description.nonce
            && (GetWindowLongPtrW(child, GWL_STYLE) & WS_CHILD) && !IsWindowVisible(child) && !IsWindowVisible(parent);
    }
};
void pumpEditorFixture()
{
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
    {
        if (message.message == WM_QUIT) { PostQuitMessage(int(message.wParam)); break; }
        TranslateMessage(&message); DispatchMessageW(&message);
    }
    Sleep(2);
}
template<class Predicate> bool awaitEditorFixture(Predicate predicate, DWORD budget = 3000)
{
    const auto deadline = GetTickCount64() + budget;
    do { if (predicate()) return true; pumpEditorFixture(); } while (GetTickCount64() < deadline);
    return predicate();
}
bool hasVisibleTopLevel(DWORD pid)
{
    struct Search { DWORD pid; bool visible = false; } search{pid};
    EnumWindows([](HWND window, LPARAM context) -> BOOL
    {
        auto& state = *reinterpret_cast<Search*>(context); DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != state.pid || !IsWindowVisible(window)) return TRUE;
        // Windows can create these untitled input indicators in the process
        // after a native message pump. They are separate from editor peers.
        WCHAR type[64]{};
        GetClassNameW(window, type, int(std::size(type)));
        if (GetWindowTextLengthW(window) == 0 && (std::wcscmp(type, L"UAC_InputIndicatorOverlayWnd") == 0
            || std::wcscmp(type, L"UAC Input Indicator") == 0)) return TRUE;
        state.visible = true;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.visible;
}
HWND nativeFixtureChild(HWND parent)
{
    HWND result = nullptr;
    EnumChildWindows(parent, [](HWND child, LPARAM context) -> BOOL
    {
        WCHAR title[128]{}; GetWindowTextW(child, title, int(std::size(title)));
        if (std::wcscmp(title, L"AURA native CLAP GUI fixture") == 0)
        { *reinterpret_cast<HWND*>(context) = child; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}
bool captureHiddenEditor(HWND child, const juce::File& file, bool& varied)
{
    RECT bounds{}; varied = false;
    if (!child || !GetClientRect(child, &bounds) || bounds.right <= 0 || bounds.bottom <= 0
        || bounds.right > 2048 || bounds.bottom > 2048) return false;
    BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = bounds.right; info.bmiHeader.biHeight = -bounds.bottom;
    info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr; const auto bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    const auto dc = CreateCompatibleDC(nullptr);
    if (!bitmap || !dc || !bits) { if (bitmap) DeleteObject(bitmap); if (dc) DeleteDC(dc); return false; }
    const auto previous = SelectObject(dc, bitmap);
    std::fill_n(static_cast<uint32_t*>(bits), size_t(bounds.right) * bounds.bottom, 0u);
    DWORD_PTR ignored = 0;
    // Render the verified hidden worker child into memory. No surface is shown.
    // Native Win32 children support WM_PRINT; JUCE-only pixels may be absent.
    const bool printed = SendMessageTimeoutW(child, WM_PRINT, reinterpret_cast<WPARAM>(dc),
        PRF_CLIENT | PRF_CHILDREN | PRF_ERASEBKGND, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &ignored) != 0;
    // DefWindowProc can skip hidden descendants. Ask each real native STATIC
    // child to render explicitly, still without showing it or its parent.
    struct NativePrint { HWND root; HDC dc; } native{child, dc};
    EnumChildWindows(child, [](HWND part, LPARAM context) -> BOOL
    {
        auto& target = *reinterpret_cast<NativePrint*>(context);
        WCHAR windowClass[32]{}; GetClassNameW(part, windowClass, int(std::size(windowClass)));
        if (_wcsicmp(windowClass, L"STATIC") != 0) return TRUE;
        RECT area{}; GetClientRect(part, &area); POINT origin{}; MapWindowPoints(part, target.root, &origin, 1);
        const int saved = SaveDC(target.dc); SetViewportOrgEx(target.dc, origin.x, origin.y, nullptr);
        IntersectClipRect(target.dc, 0, 0, area.right, area.bottom); DWORD_PTR ignored = 0;
        SendMessageTimeoutW(part, WM_PRINT, reinterpret_cast<WPARAM>(target.dc), PRF_CLIENT | PRF_ERASEBKGND,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &ignored);
        RestoreDC(target.dc, saved); return TRUE;
    }, reinterpret_cast<LPARAM>(&native));
    juce::Image image(juce::Image::RGB, bounds.right, bounds.bottom, true);
    const auto* pixels = static_cast<const uint32_t*>(bits); const auto first = pixels[0] & 0xffffffu;
    for (int y = 0; y < bounds.bottom; ++y) for (int x = 0; x < bounds.right; ++x)
    {
        const auto rgb = pixels[size_t(y) * bounds.right + x] & 0xffffffu; varied |= rgb != first;
        image.setPixelAt(x, y, juce::Colour(0xff000000u | rgb));
    }
    SelectObject(dc, previous); DeleteDC(dc); DeleteObject(bitmap);
    auto stream = file.createOutputStream(); juce::PNGImageFormat png;
    return printed && stream && png.writeImageToStream(image, *stream);
}

juce::int64 openTimingTick()
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

bool probeGraphicEqOpen(const juce::File& executable, const juce::File& source,
                        const juce::File& directory, bool expectPreparedPeer, bool expectStagedChild)
{
    constexpr int trials = 8;
    constexpr auto rate = 384000u;
    constexpr auto expectedLatency = 65535u + MatrixConvolver::latencySamples;
    if (directory.createDirectory().failed()) return false;

    juce::Component cabinet;
    cabinet.setOpaque(true);
    cabinet.setBounds(100, 100, 1000, 660);
    cabinet.addToDesktop(juce::ComponentPeer::windowIsTemporary | juce::ComponentPeer::windowIgnoresMouseClicks);
    cabinet.setVisible(true);
    NativeAuthoringHost host;
    if (!host.create(cabinet)) return false;
    host.place(cabinet, cabinet.getLocalBounds());

    const auto snapshot = directory.getChildFile("stop.aura");
    transport::WorkerProcess worker;
    if (!worker.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
        transport::WorkerProcess::Kind::graph, 10000, snapshot.getFullPathName().toWideCharPointer(), rate)) return false;
    const bool prepared = awaitEditorFixture([&] { return worker.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
    const auto pid = worker.snapshot().processId;
    const auto process = prepared ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid) : nullptr;
    WorkerControlClient client;
    bool jobMember = false;
    const bool attached = process && !worker.queryJobMembership(process, jobMember) && jobMember
        && client.attachVerified(worker.mappingName() + L"-Control", GetCurrentProcessId(), pid, process);
    if (process) CloseHandle(process);
    const bool bound = attached && awaitEditorFixture([&] { client.poll(); return client.current(); })
        && client.bindEditorHost(host.editorDescription());
    const auto boundAt = openTimingTick();
    HWND preparedPeer = nullptr;
    if (bound && expectPreparedPeer)
    {
        const auto slot = reinterpret_cast<HWND>(static_cast<uintptr_t>(host.editorDescription().hwnd));
        uint64_t revisionWhenPeerAppeared = 0;
        const auto hidden = awaitEditorFixture([&]
        {
            client.poll(); preparedPeer = GetWindow(slot, GW_CHILD);
            DWORD owner = 0;
            if (!preparedPeer || IsWindowVisible(preparedPeer) || (GetWindowLongPtrW(preparedPeer, GWL_STYLE) & WS_VISIBLE)
                || !GetWindowThreadProcessId(preparedPeer, &owner) || owner != pid || client.snapshot().editor.hwnd) return false;
            // CreateWindow makes the HWND discoverable during peer construction.
            // Wait for subsequent worker telemetry to bound completion of the
            // previous idle message-thread pass before measuring a settled open.
            if (!revisionWhenPeerAppeared) revisionWhenPeerAppeared = client.snapshot().revision;
            return client.snapshot().revision > revisionWhenPeerAppeared + 1 && !hasVisibleTopLevel(pid);
        });
        if (!hidden) preparedPeer = nullptr;
    }
    const auto preparedAt = openTimingTick();
    bool reusedPreparedPeer = false;

    juce::Array<juce::var> requests;
    for (int i = 0; bound && i < trials; ++i)
    {
        const auto requested = openTimingTick();
        if (!client.send({0, control::Op::editor, 0, 0, 1}) || !awaitEditorFixture([&]
            { client.poll(); return !client.pendingCount() && host.accepts(client.snapshot().editor, pid); })) break;
        const auto accepted = openTimingTick();
        const auto child = reinterpret_cast<HWND>(uintptr_t(client.snapshot().editor.hwnd));
        const bool staged = !(GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE);
        if (i == 0) reusedPreparedPeer = preparedPeer
            && client.snapshot().editor.hwnd == uint64_t(reinterpret_cast<uintptr_t>(preparedPeer));
        const auto revealing = openTimingTick();
        host.show();
        const auto slotShown = openTimingTick();
        requests.add(juce::var(new juce::DynamicObject()));
        auto& record = *requests.getLast().getDynamicObject();
        record.setProperty("requestedQpc", requested);
        record.setProperty("acceptedQpc", accepted);
        record.setProperty("showRequestedQpc", revealing);
        record.setProperty("slotShownQpc", slotShown);
        record.setProperty("staged", staged);

        // Leave the slot visible on the isolated desktop so Windows dispatches
        // its normal paint. No WM_PRINT or forced update supplies the time.
        const auto until = GetTickCount64() + (i == 0 ? 500 : 175);
        while (GetTickCount64() < until) pumpEditorFixture();
        host.hide();
        if (!client.send({0, control::Op::editor, 0, 0, 0}) || !awaitEditorFixture([&]
            { client.poll(); return !client.pendingCount() && !client.snapshot().editor.hwnd && client.lastError().isEmpty(); })) break;
        record.setProperty("closed", true);
    }
    const bool stopped = worker.stop() && worker.snapshot().cleanupComplete && !worker.snapshot().forced
        && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0;
    client.close();
    const auto timing = juce::JSON::parse(directory.getChildFile("editor-open-timing.json"));
    bool valid = stopped && requests.size() == trials && timing.size() == trials
        && worker.snapshot().sampleRate == rate && worker.snapshot().latencyFrames == expectedLatency
        && (!expectPreparedPeer || reusedPreparedPeer);
    for (int i = 0; i < juce::jmin(requests.size(), timing.size()); ++i)
    {
        auto& row = *requests[i].getDynamicObject();
        const auto workerTiming = timing[i];
        row.setProperty("worker", workerTiming);
        valid &= bool(row.getProperty("closed")) && bool(workerTiming["accepted"])
            && !bool(workerTiming["reused"])
            && juce::int64(row.getProperty("requestedQpc")) <= juce::int64(workerTiming["beganQpc"])
            && juce::int64(workerTiming["mountedQpc"]) <= juce::int64(row.getProperty("acceptedQpc"));
        if (expectStagedChild) valid &= bool(row.getProperty("staged"))
            && juce::int64(workerTiming["firstPaintQpc"]) >= juce::int64(row.getProperty("showRequestedQpc"));
        if (expectPreparedPeer) valid &= juce::int64(workerTiming["firstPaintQpc"]) >= juce::int64(workerTiming["beganQpc"])
            && juce::int64(workerTiming["firstVisiblePaintQpc"]) >= juce::int64(row.getProperty("showRequestedQpc"))
            && bool(workerTiming["preparedPeer"]) == (i == 0);
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    juce::var report(new juce::DynamicObject());
    auto& data = *report.getDynamicObject();
    data.setProperty("exe", executable.getFullPathName());
    data.setProperty("rate", int(worker.snapshot().sampleRate));
    data.setProperty("latencyFrames", int(worker.snapshot().latencyFrames));
    data.setProperty("qpcFrequency", juce::int64(frequency.QuadPart));
    data.setProperty("boundQpc", boundAt);
    data.setProperty("preparedQpc", preparedPeer ? preparedAt : juce::int64(0));
    data.setProperty("reusedPreparedPeer", reusedPreparedPeer);
    data.setProperty("workerStopped", stopped);
    data.setProperty("workerForced", worker.snapshot().forced);
    data.setProperty("workerExitCode", worker.snapshot().exitCodeValid ? juce::int64(worker.snapshot().exitCode) : juce::int64(-1));
    data.setProperty("valid", valid);
    data.setProperty("opens", requests);
    return directory.getChildFile("opening.json").replaceWithText(juce::JSON::toString(report)) && valid;
}
}
juce::var runWorkerEditorEmbedTests(const juce::File& executable, const juce::File& directory, const juce::File& installedPlugin)
{
    directory.createDirectory(); juce::Array<juce::var> cases, captures, selectedEffects; int failed = 0;
    auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed);
        cases.add(juce::var(item)); failed += !passed;
    };
    if (installedPlugin == juce::File() && juce::SystemStats::getEnvironmentVariable("AURA_ISOLATED_EQ_OPEN_PROBE", {}) == "1")
    {
        WCHAR desktop[128]{};
        const auto isolated = GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
            desktop, sizeof(desktop), nullptr) && juce::String(desktop).startsWith("YourRackV965_EqOpen_");
        check("latency probe runs only on its private measurement desktop", isolated);
        if (isolated)
        {
            PluginLibrary library;
            ProcessGraph graph;
            auto slot = library.builtin("graphic-eq");
            auto* effect = slot ? dynamic_cast<GraphicEqProcessor*>(slot->processor.get()) : nullptr;
            std::string error;
            const GraphicEqCurve curve{{{20, 0}, {1000, 0}, {20000, 0}}, 0};
            const bool authored = effect && effect->setPhaseMode(GraphicEqProcessor::PhaseMode::linearPhase, error)
                && effect->setCurve(curve, error);
            if (authored) graph.lanes[0]->slots.push_back(std::move(slot));
            const auto source = directory.getChildFile("long-linear-eq.aura");
            const bool saved = authored && source.replaceWithText(juce::JSON::toString(graph.session()));
            check("384 kHz linear Graphic EQ fills the prebuilt hidden peer and paints", saved
                && probeGraphicEqOpen(executable, source, directory.getChildFile("current"), true, true));
            const auto baseline = juce::SystemStats::getEnvironmentVariable("AURA_EQ_OPEN_BASELINE_EXE", {});
            if (baseline.isNotEmpty())
                check("same pressure session reaches the real cabinet with the baseline worker", saved
                    && juce::File::isAbsolutePath(baseline) && juce::File(baseline).existsAsFile()
                    && probeGraphicEqOpen(juce::File(baseline), source, directory.getChildFile("baseline"),
                        juce::SystemStats::getEnvironmentVariable("AURA_EQ_OPEN_BASELINE_PREWARM", {}) == "1", false));
        }
    }
    if (installedPlugin == juce::File())
    {
        // Real JUCE-owned HWND bridge, hidden native parent: no vendor, audio or
        // visible desktop popup. Ancestor resize is the regression trigger,
        // even when the bridge's global position and native size do not change.
        HiddenEditorHost host;
        juce::Component surface, container, board;
        juce::Viewport viewport;
        juce::HWNDComponent native;
        surface.setOpaque(true); surface.setBounds(0, 0, 500, 360);
        surface.addAndMakeVisible(container); container.setBounds(20, 20, 300, 230);
        container.addAndMakeVisible(viewport); viewport.setBounds(0, 0, 280, 210);
        viewport.setScrollBarsShown(true, true);
        board.setSize(600, 400); board.addAndMakeVisible(native); native.setBounds(0, 0, 600, 400);
        viewport.setViewedComponent(&board, false);
        native.setHWND(CreateWindowExW(0, L"STATIC", L"AURA JUCE native clip fixture", WS_POPUP,
            0, 0, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr));
        NativeHwndViewportClip clipper; clipper.attach(board);
        surface.addToDesktop(0, host.slot); surface.setVisible(true); pumpEditorFixture();
        const auto hwnd = static_cast<HWND>(native.getHWND());
        auto regionBox = [&]
        {
            const auto region = CreateRectRgn(0, 0, 0, 0); RECT rect{};
            const auto type = region && hwnd ? GetWindowRgn(hwnd, region) : ERROR;
            if (type != ERROR) GetRgnBox(region, &rect);
            if (region) DeleteObject(region);
            return std::pair(type, juce::Rectangle<int>(int(rect.left), int(rect.top), int(rect.right - rect.left), int(rect.bottom - rect.top)));
        };
        const auto scale = surface.getPeer()->getPlatformScaleFactor();
        const auto expected = [&](juce::Rectangle<int> r) { return (r.toFloat() * scale).getSmallestIntegerContainer(); };
        const auto initial = regionBox(); RECT fullBefore{}; GetWindowRect(hwnd, &fullBefore);
        check("native bridge clips to viewport content clear of both scrollbars", hwnd && initial.first == SIMPLEREGION
            && initial.second == expected(viewport.getViewArea()) && !IsWindowVisible(hwnd) && !IsWindowVisible(host.parent));
        container.setSize(110, 90);
        const auto smaller = regionBox(); RECT fullAfter{}; GetWindowRect(hwnd, &fullAfter);
        check("ancestor shrink clips synchronously without native movement or vendor resize", smaller.first == SIMPLEREGION
            && smaller.second == expected({0, 0, 110, 90}) && EqualRect(&fullBefore, &fullAfter));
        container.setSize(300, 230); viewport.setViewPosition(140, 80);
        check("scrolled oversized native bridge clips to the exposed content offset", regionBox().second == expected(viewport.getViewArea()));
        viewport.setViewPosition(0, 0); container.setVisible(false);
        check("hidden ancestor empties native bridge region", regionBox().first == NULLREGION);
        container.setVisible(true);
        check("reshown ancestor restores the native content region", regionBox().second == initial.second);
        // A late native bridge is discovered through actual child notifications.
        auto late = std::make_unique<juce::HWNDComponent>(); late->setBounds(0, 0, 600, 400);
        late->setHWND(CreateWindowExW(0, L"STATIC", L"AURA late native clip fixture", WS_POPUP,
            0, 0, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr));
        board.addAndMakeVisible(*late); pumpEditorFixture();
        const auto lateRegion = CreateRectRgn(0, 0, 0, 0);
        check("late native subtree receives clipping after hierarchy notification", lateRegion
            && GetWindowRgn(static_cast<HWND>(late->getHWND()), lateRegion) == SIMPLEREGION);
        if (lateRegion) DeleteObject(lateRegion);
        late.reset(); pumpEditorFixture(); container.setSize(160, 120);
        check("deleted native subtree leaves remaining clipping usable", regionBox().second == expected({0, 0, 160, 120}));
        clipper.detach(); viewport.setViewedComponent(nullptr, false); surface.removeFromDesktop();
    }
    auto runWorker = [&](const juce::String& label, const juce::File& plugin)
    {
        const auto laneDirectory = directory.getChildFile(label); laneDirectory.createDirectory();
        PluginLibrary library; ProcessGraph graph; graph.protection = false;
        bool configured = false;
        if (plugin == juce::File())
        {
            graph.lanes[0]->slots.push_back(library.builtin("Trim"));
            graph.lanes[0]->slots.push_back(library.builtin("parametric-eq")); configured = true;
        }
        else
        {
            const auto descriptions = library.scan(plugin);
            for (const auto& description : descriptions)
            {
                auto slot = library.create(description, 48000, transport::frames, plugin.getFullPathName());
                if (slot && slot->processor)
                {
                    auto* selected = new juce::DynamicObject();
                    selected->setProperty("name", description.name); selected->setProperty("format", description.pluginFormatName);
                    selected->setProperty("path", description.fileOrIdentifier); selected->setProperty("version", description.version);
                    selected->setProperty("isInstrument", description.isInstrument);
                    selectedEffects.add(juce::var(selected));
                    graph.lanes[0]->slots.push_back(std::move(slot)); configured = true; break;
                }
            }
        }
        const auto authoredPresentation = juce::JSON::parse("{\"mode\":\"mixer\",\"nodes\":{\"INPUT\":{\"x\":80,\"y\":110},\"OUTPUT\":{\"x\":480,\"y\":110}},\"stripOrder\":[\"INPUT\",\"OUTPUT\"]}");
        if (installedPlugin != juce::File())
            check(label + ": selected effect advertises a native editor", configured
                && graph.lanes[0]->slots[0]->processor->hasEditor());
        configured &= graph.setPresentation(authoredPresentation);
        if (!graph.lanes[0]->sessionRecord.isObject()) graph.lanes[0]->sessionRecord = juce::var(new juce::DynamicObject());
        graph.lanes[0]->sessionRecord.getDynamicObject()->setProperty("cabinetVisible", true);
        juce::String error; const auto state = graph.session(&error);
        const auto source = laneDirectory.getChildFile("source.aura"), saved = laneDirectory.getChildFile("saved.aura");
        configured &= state.isObject() && error.isEmpty() && source.replaceWithText(juce::JSON::toString(state));
        check(label + ": controlled session prepared", configured);
        HiddenEditorHost host; transport::WorkerProcess worker; WorkerControlClient client;
        bool ready = configured && worker.launch(executable.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer(),
            transport::WorkerProcess::Kind::graph, 10000, saved.getFullPathName().toWideCharPointer())
            && awaitEditorFixture([&] { return worker.poll().phase == transport::WorkerProcess::Phase::ready; }, 10000);
        HANDLE process = ready ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, worker.snapshot().processId) : nullptr;
        bool member = false;
        ready = ready && process && !worker.queryJobMembership(process, member) && member
            && client.attachVerified(worker.mappingName() + L"-Control", GetCurrentProcessId(), worker.snapshot().processId, process)
            && awaitEditorFixture([&] { client.poll(); return client.current(); });
        if (process) CloseHandle(process);
        check(label + ": exact owned worker attaches to real control mapping", ready);
        topology::Snapshot actualTopology; juce::String topologyError;
        const bool discovered = ready && topology::readPreparedTopology(topology::preparedTopologyFile(laneDirectory),
            client.attachedPid(), client.attachedCreated(), actualTopology, topologyError);
        bool visibleChannel = false;
        for (const auto& endpoint : actualTopology.endpoints)
            visibleChannel |= endpoint.kind == PatchGraph::Kind::mixer && endpoint.lane == 0 && endpoint.cabinetVisible;
        check(label + ": prepared real worker retains authored view and optional channel", discovered && visibleChannel
            && juce::JSON::toString(actualTopology.presentation) == juce::JSON::toString(authoredPresentation));
        auto wrong = host.description; ++wrong.ownerCreated;
        check(label + ": wrong parent creation cannot bind", ready && !client.bindEditorHost(wrong));
        const bool bound = ready && client.bindEditorHost(host.description);
        check(label + ": hidden parent binds once with exact integer identity", bound && !client.bindEditorHost(host.description));
        auto command = [&](control::Op operation, double value, uint32_t slot = 0, uint32_t lane = 0)
        {
            return bound && client.send({0, operation, lane, slot, value})
                && awaitEditorFixture([&] { client.poll(); return !client.pendingCount(); }) && client.lastError().isEmpty();
        };
        const bool opened = command(control::Op::editor, 1);
        const auto surface = client.snapshot().editor;
        const auto child = reinterpret_cast<HWND>(static_cast<uintptr_t>(surface.hwnd)); DWORD childPid = 0;
        if (child) GetWindowThreadProcessId(child, &childPid);
        check(label + ": same worker supplies actual hidden child and nonce", opened && child && childPid == worker.snapshot().processId
            && childPid != GetCurrentProcessId() && host.holdsHiddenChild(surface) && !hasVisibleTopLevel(childPid));
        check(label + ": accepted child stays staged before slot reveal", child && !(GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE));
        if (opened && child) ShowWindow(host.slot, SW_SHOWNOACTIVATE);
        check(label + ": only the accepted slot can reveal its child", opened && child && awaitEditorFixture([&]
            { return (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) && !IsWindowVisible(child); }));
        check(label + ": child DPI agrees with parent", opened && child
            && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(child), GetWindowDpiAwarenessContext(host.slot)));
        RECT hostScreen{}, childScreen{};
        check(label + ": nonzero screen origin keeps child aligned with its host", opened && child
            && GetWindowRect(host.slot, &hostScreen) && GetWindowRect(child, &childScreen)
            && EqualRect(&hostScreen, &childScreen));
        juce::Array<juce::var> nativeDescendants;
        if (installedPlugin != juce::File() && opened && child)
        {
            // Pinned JUCE VST3 windows attach the vendor view through a native
            // HWNDComponent; a GenericAudioProcessorEditor has no native child.
            struct NativeChildren { DWORD worker; juce::Array<juce::var>& records; } descendants{childPid, nativeDescendants};
            EnumChildWindows(child, [](HWND native, LPARAM context) -> BOOL
            {
                auto& found = *reinterpret_cast<NativeChildren*>(context); DWORD pid = 0;
                GetWindowThreadProcessId(native, &pid);
                if (pid != found.worker || found.records.size() >= 32) return TRUE;
                WCHAR name[128]{}; GetClassNameW(native, name, int(std::size(name))); RECT bounds{};
                GetClientRect(native, &bounds);
                auto* record = new juce::DynamicObject(); record->setProperty("class", juce::String(name));
                record->setProperty("pid", juce::int64(pid)); record->setProperty("width", int(bounds.right));
                record->setProperty("height", int(bounds.bottom)); found.records.add(juce::var(record)); return TRUE;
            }, reinterpret_cast<LPARAM>(&descendants));
            check(label + ": real worker editor has an owned native view beyond generic fallback", !nativeDescendants.isEmpty());
        }
        if (plugin != juce::File() && installedPlugin == juce::File())
        {
            const auto native = opened ? nativeFixtureChild(child) : nullptr; DWORD nativePid = 0;
            if (native) GetWindowThreadProcessId(native, &nativePid);
            check(label + ": real native CLAP descendant belongs to the same hidden worker surface", native
                && nativePid == childPid && IsChild(child, native) && !IsWindowVisible(native));
        }
        SetWindowPos(host.slot, nullptr, 0, 0, 810, 530, SWP_NOZORDER | SWP_NOACTIVATE);
        RECT bounds{};
        check(label + ": actual child follows physical parent resize", opened && awaitEditorFixture([&]
        { client.poll(); return child && GetClientRect(child, &bounds) && bounds.right == 810 && bounds.bottom == 530; }));
        if (plugin != juce::File() && installedPlugin == juce::File())
        {
            const auto native = nativeFixtureChild(child);
            const auto nativeParent = native ? GetParent(native) : nullptr;
            SetWindowPos(host.slot, nullptr, 0, 0, 120, 100, SWP_NOZORDER | SWP_NOACTIVATE);
            const auto region = CreateRectRgn(0, 0, 0, 0); RECT clip{};
            check(label + ": oversized native canvas is clipped clear of viewport scrollbars", region && nativeParent
                && awaitEditorFixture([&]
                {
                    client.poll();
                    return GetWindowRgn(nativeParent, region) == SIMPLEREGION && GetRgnBox(region, &clip) == SIMPLEREGION
                        && clip.left == 0 && clip.top == 0 && clip.right > 0 && clip.right < 120
                        && clip.bottom > 0 && clip.bottom < 100;
                }));
            if (region) DeleteObject(region);
            SetWindowPos(host.slot, nullptr, 0, 0, 810, 530, SWP_NOZORDER | SWP_NOACTIVATE);
            check(label + ": clipped native canvas expands again with cabinet", awaitEditorFixture([&]
            { client.poll(); return child && GetClientRect(child, &bounds) && bounds.right == 810 && bounds.bottom == 530; }));
        }
        bool varied = false; const auto image = laneDirectory.getChildFile("actual-hidden-worker-child.png");
        auto* captureImage = new juce::DynamicObject(); captureImage->setProperty("fixture", label);
        captureImage->setProperty("path", image.getFullPathName());
        if (installedPlugin != juce::File()) captureImage->setProperty("nativeDescendants", nativeDescendants);
        captureImage->setProperty("written", opened && captureHiddenEditor(child, image, varied));
        captureImage->setProperty("pixelVariation", varied); captures.add(juce::var(captureImage));
        uint64_t sequence = 0;
        float lastOutput = 0;
        auto processed = [&]
        {
            transport::Packet input{}, output{}; input.sequence = ++sequence; input.count = transport::frames;
            for (auto& channel : input.audio) channel.fill(.2f);
            uint64_t dropped = 0;
            const bool success = ready && transport::push(worker.channel()->input, input)
                && awaitEditorFixture([&] { return transport::renderAt(worker.channel()->output, input.sequence, output, dropped); })
                && output.count == input.count && !output.flags && std::isfinite(output.audio[0][255]);
            if (success) lastOutput = output.audio[0][255];
            return success;
        };
        check(label + ": offline worker DSP processes with real editor present", opened && processed());
        if (plugin == juce::File())
        {
            bool settled = true;
            for (int block = 0; block < 8; ++block) settled &= processed();
            const float unityOutput = lastOutput;
            const bool trims = command(control::Op::sourceGainDb, -6, 0, control::masterLane)
                && command(control::Op::nodeGainDb, -3);
            check(label + ": same-worker source and machine gains are acknowledged", trims
                && client.snapshot().sourceGainDb == -6 && client.snapshot().lanes[0].slots[0].gainDb == -3);
            for (int block = 0; block < 8; ++block) settled &= processed();
            check(label + ": real offline PCM reflects both trims after ramps settle", settled && trims && std::abs(unityOutput) > .01f
                && std::abs(lastOutput - unityOutput * juce::Decibels::decibelsToGain(-9.f)) < .0001f);
            const bool meters = awaitEditorFixture([&]
            {
                client.poll();
                return std::abs(client.snapshot().sourcePeak - .2f * juce::Decibels::decibelsToGain(-6.f)) < .0001f
                    && std::abs(client.snapshot().lanes[0].slots[0].peak - .2f * juce::Decibels::decibelsToGain(-9.f)) < .0001f;
            });
            check(label + ": cabinet meters report actual post-trim worker PCM", meters);
        }
        const bool saving = opened && client.requestSave()
            && awaitEditorFixture([&]
            {
                client.poll();
                if (!client.savePending()) return true;
                // Production save deliberately needs a process block whose
                // ticket was observed after the request; an idle test worker
                // cannot attest that barrier without real offline PCM.
                return processed() && (client.poll(), !client.savePending());
            });
        const auto capture = client.saveResult();
        check(label + ": live save acknowledges actual same-worker receipt with panel open", saving
            && capture.phase == WorkerControlClient::SavePhase::succeeded && client.snapshot().editor.hwnd == surface.hwnd
            && readLiveSessionReceipt(liveSessionFile(laneDirectory, capture.sequence), capture.sequence, capture.workerPid, capture.workerCreated));
        if (plugin == juce::File())
        {
            const auto receipt = juce::JSON::parse(liveSessionFile(laneDirectory, capture.sequence).loadFileAsString());
            check(label + ": same-worker save retains real cabinet trim controls", saving
                && float(receipt["sourceControls"]["gainDb"]) == -6
                && float(receipt["lanes"][0]["slots"][0]["nodeGainDb"]) == -3);
        }
        if (plugin == juce::File())
        {
            check(label + ": selecting next real processor replaces only its panel", command(control::Op::editor, 1, 1)
                && !IsWindow(child) && client.snapshot().editor.slot == 1 && !(client.snapshot().lanes[0].slots[0].flags & 4)
                && (client.snapshot().lanes[0].slots[1].flags & 4));
            check(label + ": selected panel close is acknowledged", command(control::Op::editor, 0, 1) && !client.snapshot().editor.hwnd);
        }
        else check(label + ": selected panel close is acknowledged", command(control::Op::editor, 0) && !client.snapshot().editor.hwnd && !IsWindow(child));
        ShowWindow(host.slot, SW_HIDE);
        const bool staged = command(control::Op::editor, 1) && client.snapshot().editor.hwnd;
        const auto unopened = reinterpret_cast<HWND>(uintptr_t(client.snapshot().editor.hwnd));
        check(label + ": returning before reveal discards the staged panel", staged
            && !(GetWindowLongPtrW(unopened, GWL_STYLE) & WS_VISIBLE) && command(control::Op::editor, 0)
            && !client.snapshot().editor.hwnd && !IsWindow(unopened) && !hasVisibleTopLevel(childPid));
        const auto inspectionKey = NativeAuthoringHost::inspectionKey(host.nonce);
        const auto tryInspect = [&](bool targetChild)
        {
            if (!command(control::Op::editor, 1)) return HWND{};
            const auto peer = reinterpret_cast<HWND>(uintptr_t(client.snapshot().editor.hwnd));
            ShowWindow(host.slot, SW_SHOWNOACTIVATE);
            const bool readyToLeave = peer && awaitEditorFixture([&]
            { return (GetWindowLongPtrW(peer, GWL_STYLE) & WS_VISIBLE) && IsWindowEnabled(peer); });
            ShowWindow(host.slot, SW_HIDE);
            if (!readyToLeave || !SetPropW(host.slot, inspectionKey.toWideCharPointer(), targetChild ? peer : host.parent)
                || !command(control::Op::editor, 0) || client.snapshot().editor.hwnd) return HWND{};
            return peer;
        };
        const bool nativeVst = installedPlugin.hasFileExtension(".vst3") && !nativeDescendants.isEmpty();
        const auto inspecting = tryInspect(true);
        if (nativeVst)
        {
            check(label + ": measuring hides and locks the vendor view while processing continues", inspecting
                && IsWindow(inspecting) && GetParent(inspecting) == host.slot && !(GetWindowLongPtrW(inspecting, GWL_STYLE) & WS_VISIBLE)
                && !IsWindowEnabled(inspecting) && !hasVisibleTopLevel(childPid) && processed());
            RemovePropW(host.slot, inspectionKey.toWideCharPointer());
            check(label + ": abandoning measurement releases its editor with no further command",
                inspecting && awaitEditorFixture([&] { client.poll(); return !IsWindow(inspecting) && client.current(); })
                && !client.snapshot().editor.hwnd && processed());
            const auto stale = tryInspect(false);
            check(label + ": a different target cannot keep the current view", stale && !IsWindow(stale));
        }
        else check(label + ": unsupported editor still closes on a measurement detour", inspecting && !IsWindow(inspecting));
        RemovePropW(host.slot, inspectionKey.toWideCharPointer());
        check(label + ": closed panel can reopen in original slot", command(control::Op::editor, 1) && client.snapshot().editor.hwnd);
        const auto reopened = reinterpret_cast<HWND>(static_cast<uintptr_t>(client.snapshot().editor.hwnd));
        host.loseBinding();
        check(label + ": lost parent nonce tears down panel without stopping worker", awaitEditorFixture([&]
        { client.poll(); return client.current() && !client.snapshot().editor.hwnd && client.snapshot().editor.error; })
            && !IsWindow(reopened) && processed());
        check(label + ": invalid embedding returns an error without popup fallback", !command(control::Op::editor, 1)
            && !client.snapshot().editor.hwnd && !hasVisibleTopLevel(worker.snapshot().processId));
        const bool stopped = worker.stop(); client.close();
        check(label + ": exact worker cleanup completes before hidden parent destruction", stopped && worker.snapshot().cleanupComplete
            && !worker.snapshot().forced && worker.snapshot().exitCodeValid && worker.snapshot().exitCode == 0
            && GetWindow(host.slot, GW_CHILD) == nullptr && !IsWindowVisible(host.parent));
    };
    if (installedPlugin != juce::File())
        runWorker("installed-effect", installedPlugin);
    else
    {
    runWorker("builtin", {});
#if defined(AURA_CLAP_GUI_FIXTURE_PATH)
    runWorker("native-clap", juce::File(AURA_CLAP_GUI_FIXTURE_PATH));
#endif
    {
        PluginLibrary library;
        auto graph = std::make_unique<ProcessGraph>();
        graph->lanes[0]->slots.push_back(library.builtin("intuitive-voicing"));
        juce::Component owner; owner.setSize(1040, 720);
        owner.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        NativeAuthoringHost host;
        WorkerControlBridge bridge(*graph); WorkerControlClient client;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"RackFaderJump");
        const auto pid = GetCurrentProcessId();
        const bool ready = host.create(owner) && graph->prepare(48000, transport::frames).isEmpty()
            && bridge.initialise(name, pid) && client.attachVerified(name, pid, pid, GetCurrentProcess());
        host.place(owner, owner.getLocalBounds());
        bridge.poll(); client.poll();
        const auto before = juce::JSON::toString(graph->session());
        const auto editor = [&](bool open)
        {
            const bool sent = client.send({0,control::Op::editor,0,0,open ? 1. : 0.});
            bridge.poll(); client.poll(); return sent;
        };
        const bool opened = ready && client.bindEditorHost(host.editorDescription()) && editor(true);
        const auto airVisible = [&]
        {
            auto* panel = graph->lanes[0]->slots[0]->processor->getActiveEditor();
            auto* air = panel ? panel->findChildWithID("voicing-fader:air") : nullptr;
            return air && air->isVisible();
        };
        const auto surface = client.snapshot().editor;
        auto stale = surface; stale.nonce[0] ^= 1;
        const auto key = NativeAuthoringHost::faderKey("intuitive-voicing", "air");
        const bool requested = opened && !airVisible() && !host.requestFader(stale, pid, key)
            && host.requestFader(surface, pid, key);
        host.show(); bridge.poll(); client.poll();
        check("live rack search opens Air on the bound child without changing sound or exposing a window",
            requested && airVisible() && !owner.isVisible() && before == juce::JSON::toString(graph->session()));
        const auto focused = [&](const juce::String& phrase, const juce::String& expected, bool reopen)
        {
            const auto result = matchListeningControls("intuitive-voicing", juce::StringArray{phrase});
            if (result.options.size() != 1 || result.target != "weight") return false;
            const auto& opt = result.options.front();
            const auto hintKey = NativeAuthoringHost::faderKey("intuitive-voicing", opt.id, opt.request);
            if (reopen)
            {
                host.hide();
                if (!editor(false) || !editor(true)) return false;
            }
            if (!host.requestFader(client.snapshot().editor, pid, hintKey)) return false;
            if (reopen) host.show();
            bridge.poll(); client.poll();
            auto* panel = graph->lanes[0]->slots[0]->processor->getActiveEditor();
            auto* strip = panel ? panel->findChildWithID("voicing-fader:weight") : nullptr;
            auto* slider = strip ? strip->findChildWithID("weight") : nullptr;
            return strip && strip->isVisible() && slider && slider->getDescription().startsWith(expected)
                && !airVisible() && !owner.isVisible() && before == juce::JSON::toString(graph->session());
        };
        const auto down = juce::String::fromUTF8("试着下拉"), up = juce::String::fromUTF8("试着上推");
        const auto moreBass = juce::String::fromUTF8("低音太少");
        const bool sameChild = focused("TOO   MUCH bass!", down, false) && focused(moreBass, up, false)
            && client.snapshot().editor.hwnd == surface.hwnd && host.requestFader(surface, pid, key);
        bridge.poll(); client.poll();
        check("an already open editor can find Weight in either direction and return to Air without a reopen or edit",
            sameChild && airVisible() && client.snapshot().editor.hwnd == surface.hwnd
            && before == juce::JSON::toString(graph->session()));
        check("the bound live peer receives opposite listening hints for Weight without changing audio",
            focused("TOO   MUCH bass!", down, true) && focused(moreBass, up, true));
        host.hide();
        const bool reopened = editor(false) && editor(true);
        host.show(); bridge.poll(); client.poll();
        check("ordinary reopen does not inherit a previous fader request",
            reopened && !airVisible() && before == juce::JSON::toString(graph->session()));
        editor(false);
    }
    {
        PluginLibrary library; ProcessGraph graph; graph.lanes[0]->slots.push_back(library.builtin("Trim"));
        HiddenEditorHost host; WorkerControlBridge bridge(graph); WorkerControlClient client;
        const auto name = transport::WorkerProcess::uniqueLocalName(L"AuraHiddenSaveFreeze");
        const bool connected = graph.prepare(48000, transport::frames).isEmpty() && bridge.initialise(name, GetCurrentProcessId())
            && client.attachVerified(name, GetCurrentProcessId(), GetCurrentProcessId(), GetCurrentProcess());
        bridge.poll(); client.poll();
        const bool bound = connected && client.bindEditorHost(host.description);
        const bool sent = bound && client.send({0, control::Op::editor, 0, 0, 1}); bridge.poll(); client.poll();
        const auto child = reinterpret_cast<HWND>(static_cast<uintptr_t>(client.snapshot().editor.hwnd));
        bool frozen = false, finish = false;
        bridge.setSaveHandler([&](uint64_t) { frozen = child && !IsWindowEnabled(child); return ERROR_IO_PENDING; },
            [&](uint64_t) { return finish ? ERROR_SUCCESS : ERROR_IO_PENDING; });
        const bool save = sent && client.requestSave(); bridge.poll(); client.poll();
        check("pending save freezes actual native child before handler and blocks commands", save && frozen && client.savePending()
            && !client.send({0, control::Op::gainDb, 0, 0, -6}));
        finish = true; bridge.poll(); client.poll();
        check("frozen acknowledgement restores native child before subsequent command", client.saveResult().phase == WorkerControlClient::SavePhase::succeeded
            && child && IsWindowEnabled(child) && client.send({0, control::Op::editor, 0, 0, 0}));
        bridge.poll(); client.poll();
    }
    }
    if(installedPlugin==juce::File()) for (const auto rate : {48000,384000})
    {
        PluginLibrary library;auto graph=std::make_unique<ProcessGraph>();graph->protection=false;
        auto slot=library.builtin("graphic-eq");
        auto* effect=slot?dynamic_cast<GraphicEqProcessor*>(slot->processor.get()):nullptr;
        std::string error;const GraphicEqCurve flat{{{1000,0}},0};
        const bool configured=effect && effect->setCurve(flat,error);
        if(slot)graph->lanes[0]->slots.push_back(std::move(slot));
        HiddenEditorHost host;WorkerControlBridge bridge(*graph);WorkerControlClient client;
        const auto name=L"Local\\AURA-LiveCurve-"+std::wstring(juce::Uuid().toString().toWideCharPointer());
        const bool connected=configured && graph->prepare(rate,256).isEmpty() && bridge.initialise(name,GetCurrentProcessId())
            && client.attachVerified(name,GetCurrentProcessId(),GetCurrentProcessId(),GetCurrentProcess());
        bridge.poll();client.poll();
        const bool sent=connected && client.bindEditorHost(host.description) && client.send({0,control::Op::editor,0,0,1});
        bridge.poll();client.poll();
        auto* panel=effect?dynamic_cast<GraphicEqEditor*>(effect->getActiveEditor()):nullptr;
        const auto* apply = panel ? panel->findChildWithID("curveApply") : nullptr;
        const auto* phase = panel ? panel->findChildWithID("curvePhase") : nullptr;
        // The worker fits this panel to the actual host. Live mode is defined
        // by its controls and subsequent DSP adoption, independent of size.
        check("actual hidden worker bridge enables the live curve editor on its own processor",sent
            && apply && !apply->isVisible() && phase && phase->isVisible() && !phase->isEnabled()
            && host.holdsHiddenChild(client.snapshot().editor) && !hasVisibleTopLevel(GetCurrentProcessId()));
        const auto findGain=[](auto&& self,juce::Component& parent)->juce::Slider*
        {
            for(auto* child:parent.getChildren())
            {
                if(child->getComponentID()=="curveGain")return dynamic_cast<juce::Slider*>(child);
                if(auto* result=self(self,*child))return result;
            }
            return nullptr;
        };
        auto* gain=panel?findGain(findGain,*panel):nullptr;
        if(gain)gain->setValue(-6,juce::sendNotificationSync);
        check("hidden worker native knob queues the actual curve without graph preparation",gain && effect->liveCurveEditPending()
            && effect->curve()==flat && effect->getLatencySamples()==256);
        const bool closed=client.send({0,control::Op::editor,0,0,0});bridge.poll();client.poll();
        check("closing the hidden editor preserves its pending DSP request",closed && effect && !effect->getActiveEditor());
        const bool reopened=client.send({0,control::Op::editor,0,0,1});bridge.poll();client.poll();
        panel=effect?dynamic_cast<GraphicEqEditor*>(effect->getActiveEditor()):nullptr;
        gain=panel?findGain(findGain,*panel):nullptr;
        check("actual worker can reopen the hidden curve panel while its predecessor request is pending",reopened && panel
            && gain && effect->liveCurveEditPending() && panel->draftCurve()==flat
            && host.holdsHiddenChild(client.snapshot().editor) && !hasVisibleTopLevel(GetCurrentProcessId()));
        juce::AudioBuffer<float> input(2,256),output(2,256);
        for(int c=0;c<2;++c)for(int n=0;n<256;++n)input.setSample(c,n,.1f);
        const auto process=[&]{graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);};
        const bool adopted=effect && awaitEditorFixture([&]
        {process();bridge.poll();client.poll();return !effect->liveCurveEditPending();},10000);
        check("worker poll completes curve adoption after the original editor has been destroyed",adopted
            && effect->curve().points[0].gainDb==-6 && effect->audibleCurveGeneration()==1);
        const bool controlsFollowed=adopted && awaitEditorFixture([&]
        {return panel && gain && panel->draftCurve()==effect->curve() && gain->getValue()==-6;});
        check("reopened production worker curve controls follow the adopted predecessor request",controlsFollowed
            && host.holdsHiddenChild(client.snapshot().editor) && !hasVisibleTopLevel(GetCurrentProcessId()));
        if(adopted)for(int n=0;n<70;++n)process();
        check("hidden worker adopted curve reaches the real processing graph PCM",adopted
            && std::abs(output.getSample(0,255)-.1*std::pow(10.,-6./20.))<1e-6 && effect->getLatencySamples()==256);
        graph->stop();
    }
    if(installedPlugin==juce::File())
    {
        PluginLibrary library;auto graph=std::make_unique<ProcessGraph>();graph->protection=false;
        auto slot=library.builtin("precision-alignment");
        auto* effect=slot?dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get()):nullptr;
        if(slot)graph->lanes[0]->slots.push_back(std::move(slot));
        HiddenEditorHost host;WorkerControlBridge bridge(*graph);WorkerControlClient client;
        const auto name=transport::WorkerProcess::uniqueLocalName(L"AuraPrecisionAlignment");
        const bool ready=effect && graph->prepare(48000,256).isEmpty() && bridge.initialise(name,GetCurrentProcessId())
            && client.attachVerified(name,GetCurrentProcessId(),GetCurrentProcessId(),GetCurrentProcess());
        bridge.poll();client.poll();
        const bool sent=ready && client.bindEditorHost(host.description) && client.send({0,control::Op::editor,0,0,1});
        bridge.poll();client.poll();auto* panel=effect?effect->getActiveEditor():nullptr;
        const auto findDelay=[](auto&& self,juce::Component& parent)->juce::Slider*
        {
            for(auto* child:parent.getChildren())
            {
                if(child->getComponentID()=="leftDelayMs")return dynamic_cast<juce::Slider*>(child);
                if(auto* result=self(self,*child))return result;
            }
            return nullptr;
        };
        auto* knob=panel?findDelay(findDelay,*panel):nullptr;
        if(knob)knob->setValue(.010,juce::sendNotificationSync);
        check("actual hidden worker precision panel submits sub-sample control without reprepare",sent && knob
            && effect->isPrecisionAlignment() && effect->settings().leftDelayMs==.010f && effect->getLatencySamples()==64
            && host.holdsHiddenChild(client.snapshot().editor) && !hasVisibleTopLevel(GetCurrentProcessId()));
        juce::AudioBuffer<float> input(2,256),output(2,256);double worst=0;
        for(int block=0;block<24 && ready;++block)
        {
            for(int n=0;n<256;++n)for(int c=0;c<2;++c)
                input.setSample(c,n,float(.1*std::sin(2*juce::MathConstants<double>::pi*997*(block*256+n)/48000.)));
            graph->process(input.getArrayOfReadPointers(),2,output.getArrayOfWritePointers(),2,256);
            if(block==23)for(int c=0;c<2;++c)for(int n=0;n<256;++n)
            {
                const auto relative=c==0?.48:0.;
                const auto wanted=.1*std::sin(2*juce::MathConstants<double>::pi*997*(block*256+n-64-relative)/48000.);
                worst=std::max(worst,std::abs(double(output.getSample(c,n))-wanted));
            }
        }
        check("worker knob reaches actual fractional stereo graph PCM with only common64 compensation",ready && knob && worst<3e-6
            && graph->pdcLatency==64);
        if(ready){client.send({0,control::Op::editor,0,0,0});bridge.poll();client.poll();}
        graph->stop();
    }
    auto* result = new juce::DynamicObject(); result->setProperty("cases", cases); result->setProperty("failed", failed);
    result->setProperty("hiddenChildCaptures", captures);
    if (installedPlugin != juce::File()) result->setProperty("selectedEffects", selectedEffects);
    result->setProperty("captureLimit", "WM_PRINT of the verified hidden worker HWND and native descendants only; JUCE-only pixels may be absent. These images do not qualify visible main-window interaction or material appearance.");
    result->setProperty("physicalAudioStarted", false); result->setProperty("mainWindowCreated", false);
    result->setProperty("scope", installedPlugin == juce::File()
        ? "Production worker child embedding with controlled built-in and optional native CLAP fixture; hidden raw Win32 parent, offline DSP only. Actual vendor editors, visible interaction, mixed-monitor DPI and acoustic behavior remain unqualified."
        : "Production worker child embedding with the explicitly selected installed effect; hidden raw Win32 parent, offline DSP and live save. No visible gestures, audible effect, mixed-monitor DPI or physical audio qualification.");
    return juce::var(result);
}
}
