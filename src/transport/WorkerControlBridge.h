#pragma once
#include "ui/SignalMeterStyle.h"
#include "ui/Lv2ParameterEditor.h"
#include "ui/NativeEditorViewport.h"
#include "ui/NativeHwndViewportClip.h"
#include "ui/NativeAuthoringHost.h"
#include "ui/GraphicEqEditor.h"
#include "ui/IntuitiveEditor.h"
#include "ui/ListeningControlSearch.h"
#include "ui/TransparentToneEditor.h"
#include "ui/ParameterText.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include "audio/ProcessGraph.h"
#include "WorkerControl.h"
#include <chrono>
#include <cmath>
#include <future>

namespace aura
{
// Only the worker message thread owns editors and this independent channel.
// Engine graph structure is immutable while its DSP thread is processing.
class WorkerControlBridge
{
public:
    explicit WorkerControlBridge(ProcessGraph& graph) : engine(graph) {}
    ~WorkerControlBridge()
    { engine.setChannelAudition(-1); closeEmbeddedEditors(); editors = {}; channel.close(); writeEditorTiming(); }
    void setEditorTimingFile(const juce::File& file) { editorTimingFile = file; }
    void setSaveHandler(std::function<DWORD(uint64_t)> begin, std::function<DWORD(uint64_t)> poll)
    { beginSave = std::move(begin); pollSave = std::move(poll); }
    // Configured before processing starts; invoked only on the message thread.
    void setProcessingTimeProvider(std::function<control::ProcessingTimeView()> provider)
    { processingTimeProvider = std::move(provider); }
    bool initialise(const std::wstring& name, DWORD routerPid) { return channel.create(name, routerPid); }
    // A new worker pays for DirectX device discovery at its first HWND.
    // Overlap that discovery with the DSP handoff. All components, editor
    // bindings and windows remain on the worker message thread. The future
    // owns the task until it finishes, including during early shutdown.
    void prepareFirstEditorGraphics() noexcept
    {
        if (graphics.valid() || editorPeerAttempted) return;
        try
        {
            graphics = std::async(std::launch::async, []
            {
                return juce::Image(juce::Image::ARGB, 1, 1, true, juce::NativeImageType{});
            });
            releaseGraphicsAt = GetTickCount64() + 2500;
        }
        catch (...) {} // Normal, on-demand peer creation remains available.
    }
    // Same single consumer as poll(). The wake message itself has no
    // authority. Even a spurious wake may only expedite an existing open.
    bool editorOpenWaiting() const
    {
        if (polling || pending || saving || !channel.data || !control::acquire(channel.data->clientPid)) return false;
        auto& ring = channel.data->commands;
        const auto r = control::acquire(ring.read), count = control::acquire(ring.write) - r;
        if (!count || count > control::capacity) return false;
        const auto& front = ring.packets[r & (control::capacity - 1)];
        return front.op == control::Op::editor && front.value != 0;
    }
    void poll()
    {
        if (polling) return;
        // Plugin GUI creation may run a nested native/modal message loop and
        // dispatch our JUCE timer again. Keep command application and its ack
        // indivisible on this message thread; nested calls leave rings intact.
        polling = true;
        struct PollGuard { bool& active; ~PollGuard() { active = false; } } guard{polling};
        if (graphics.valid() && GetTickCount64() >= releaseGraphicsAt && graphicsReady()) (void)takeGraphics();
        const auto serviceCurves = [](Lane& lane)
        {
            for (auto& slot : lane.slots)
                if (auto* curve = dynamic_cast<GraphicEqProcessor*>(slot->processor.get())) curve->serviceLiveEdits();
        };
        for (auto& lane : engine.lanes) serviceCurves(*lane);
        serviceCurves(engine.master);
        if (!saving && inspectionEditor && (!channel.data
            || !inspectionEditor->stillInspecting(channel.data->editorHost, control::acquire(channel.data->clientPid))))
            closeEmbeddedEditors();
        if (!channel.data || !control::acquire(channel.data->clientPid)) return;
        if (!saving && embeddedEditor && !embeddedEditor->service())
        { closeEmbeddedEditors(); editorError = ERROR_INVALID_WINDOW_HANDLE; }
        if (pending)
        {
            if (!control::push(channel.data->replies, response)) return;
            pending = false;
        }
        if (saving)
        {
            const DWORD error = pollSave ? pollSave(saving) : ERROR_NOT_SUPPORTED;
            if (error == ERROR_IO_PENDING) { telemetry(); return; }
            finishSave(error);
            if (pending) return;
        }
        bool appliedCommands = false;
        for (int i = 0; i < 4; ++i)
        {
            control::Command command{};
            if (!control::pop(channel.data->commands, command)) break;
            appliedCommands = true;
            auto state = capture();
            DWORD error = control::validateCommand(command, state, previousSequence);
            // A consumed command with a valid sequence advances even when its
            // payload is rejected. Duplicate/future sequence cannot mutate DSP.
            if (previousSequence != UINT64_MAX && command.sequence == previousSequence + 1)
                previousSequence = command.sequence;
            if (!error && command.op == control::Op::save)
            {
                // Adopt native text before freezing HWNDs or publishing the
                // audio ticket. The poll guard covers synchronous callbacks.
                saving = command.sequence;
                if (commitEditorNumbers())
                {
                    freezeEditors(true);
                    error = beginSave ? beginSave(saving) : ERROR_NOT_SUPPORTED;
                }
                else error = ERROR_RETRY;
                if (error == ERROR_IO_PENDING) { telemetry(); return; }
                finishSave(error);
                if (pending) return;
                continue;
            }
            if (!error) error = apply(command);
            response = {}; response.sequence = command.sequence; response.error = error; response.state = capture();
            if (!control::push(channel.data->replies, response)) { pending = true; return; }
        }
        if (applyMeasuredLoudness)
        {
            const auto phase = engine.rmsMatchState();
            if (phase != ProcessGraph::RmsMatchState::requested && phase != ProcessGraph::RmsMatchState::measuring)
            {
                applyMeasuredLoudness = false;
                // Use the ordinary apply path for age, headroom and control-generation checks.
                if (phase == ProcessGraph::RmsMatchState::completed) engine.applyRmsMatch();
            }
        }
        telemetry();
        if (!appliedCommands) prepareIdleEditorPeer();
    }
private:
    std::future<juce::Image> graphics;
    ULONGLONG releaseGraphicsAt = 0;
    bool graphicsReady() const
    {
        return !graphics.valid() || graphics.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    }
    juce::Image takeGraphics() noexcept
    {
        if (graphics.valid())
            try { return graphics.get(); }
            catch (...) {} // Fall back to normal peer creation.
        return {};
    }
    bool applyMeasuredLoudness = false;
    struct EditorTiming
    {
        juce::int64 began = 0, oldClosed = 0, created = 0, peerCreated = 0, laidOut = 0, mounted = 0;
        juce::int64 showBegan = 0, showReturned = 0, firstPaint = 0, firstVisiblePaint = 0;
        juce::int64 bridgeAdded = 0, visibilityListenersDone = 0, firstSurfacePaintBegan = 0;
        uint32_t lane = 0, slot = 0;
        bool accepted = false, reused = false, preparedPeer = false;
    };
    static juce::int64 editorTick() noexcept
    {
        LARGE_INTEGER counter{};
        return QueryPerformanceCounter(&counter) ? counter.QuadPart : 0;
    }
    void writeEditorTiming() noexcept
    {
        if (!editorTimingCount) return;
        try
        {
            juce::Array<juce::var> entries;
            for (size_t i = 0; i < editorTimingCount; ++i)
            {
                const auto& timing = editorTimings[i];
                auto* row = new juce::DynamicObject;
                row->setProperty("lane", int(timing.lane)); row->setProperty("slot", int(timing.slot));
                row->setProperty("beganQpc", timing.began); row->setProperty("oldClosedQpc", timing.oldClosed);
                row->setProperty("createdQpc", timing.created); row->setProperty("mountedQpc", timing.mounted);
                row->setProperty("peerCreatedQpc", timing.peerCreated); row->setProperty("laidOutQpc", timing.laidOut);
                row->setProperty("showBeganQpc", timing.showBegan);
                row->setProperty("showReturnedQpc", timing.showReturned);
                row->setProperty("bridgeAddedQpc", timing.bridgeAdded);
                row->setProperty("visibilityListenersDoneQpc", timing.visibilityListenersDone);
                row->setProperty("firstSurfacePaintBeganQpc", timing.firstSurfacePaintBegan);
                row->setProperty("firstPaintQpc", timing.firstPaint);
                row->setProperty("firstVisiblePaintQpc", timing.firstVisiblePaint);
                row->setProperty("accepted", timing.accepted); row->setProperty("reused", timing.reused);
                row->setProperty("preparedPeer", timing.preparedPeer);
                entries.add(juce::var(row));
            }
            (void)editorTimingFile.replaceWithText(juce::JSON::toString(juce::var(entries)));
        }
        catch (...) {} // Optional diagnostics cannot interfere with worker teardown.
    }
    friend struct LiveSessionTests;
    MeteredSlider::SignalSource editorOutputMeter(Slot& slot, const Lane& lane)
    {
        return [this, peak = &slot.nodeDisplayPeak, raw = &slot.nodePeak, muted = &lane.mute]() -> MeteredSlider::SignalReading
        {
            if (!processingTimeProvider || !control::signalPeaksCurrent(processingTimeProvider())) return -1.f;
            return {peak->load(), muted->load() ? 0.f : raw->load()};
        };
    }
    void telemetry()
    {
        const auto now = juce::Time::getMillisecondCounterHiRes();
        if (now >= nextTelemetryAt)
        {
            // Telemetry may be skipped; four command ACK slots stay available.
            const auto used = control::acquire(channel.data->replies.write) - control::acquire(channel.data->replies.read);
            if (used >= control::capacity - 4) return;
            control::Reply telemetry{}; telemetry.state = capture();
            if (control::push(channel.data->replies, telemetry))
                nextTelemetryAt = juce::jmax(nextTelemetryAt + 1000.0 / 60.0, now);
        }
    }
    void finishSave(DWORD error)
    {
        const auto sequence = saving;
        freezeEditors(false); saving = 0;
        response = {}; response.sequence = sequence; response.error = error; response.state = capture();
        // No telemetry or subsequent commands may overtake this frozen ack.
        if (!control::push(channel.data->replies, response)) pending = true;
    }
    class EditorWindow final : public juce::DocumentWindow
    {
    public:
        explicit EditorWindow(juce::AudioProcessor& processor, const juce::String& format, const juce::String& name, MeteredSlider::SignalSource outputMeter = {})
            : DocumentWindow(name.isNotEmpty() ? name : processor.getName(), juce::Colour(0xff1c2023), closeButton), owner(processor)
        {
            setUsingNativeTitleBar(true);
            if (format == "LV2")
            {
                setName(getName() + juce::String::fromUTF8(" · LV2 通用参数"));
                setContentOwned(new Lv2ParameterEditor(processor), true); setResizable(true, false);
                centreWithSize(getWidth(), getHeight()); setVisible(true); return;
            }
            auto* editor = openRequestedEditor(processor, format);
            if (!editor) editor = new juce::GenericAudioProcessorEditor(processor);
            if (auto* curve = dynamic_cast<GraphicEqEditor*>(editor)) curve->setLiveCurveEditing(true);
            if (outputMeter) hifi::bindSignalMeters(*editor, outputMeter);
            const bool scrollable = NativeEditorViewport::install(*this, editor);
            setResizable(scrollable || editor->isResizable(), false);
            centreWithSize(getWidth(), getHeight());
            if (scrollable) NativeEditorViewport::placeWindow(*this);
            setVisible(true);
        }
        ~EditorWindow() override
        {
            if (auto* editor = dynamic_cast<juce::AudioProcessorEditor*>(getContentComponent())) owner.editorBeingDeleted(editor);
            clearContentComponent();
        }
        void closeButtonPressed() override { setVisible(false); }
        void freeze(bool active)
        {
            if (active == frozen) return;
            frozen = active;
            if (active)
            {
                wasEnabled = isEnabled();
                nativeWindow = getPeer() ? static_cast<HWND>(getPeer()->getNativeHandle()) : nullptr;
                nativeWasEnabled = nativeWindow && IsWindowEnabled(nativeWindow);
                setEnabled(false);
                if (nativeWindow) EnableWindow(nativeWindow, FALSE);
            }
            else
            {
                setEnabled(wasEnabled);
                if (nativeWindow && IsWindow(nativeWindow)) EnableWindow(nativeWindow, nativeWasEnabled);
                nativeWindow = nullptr;
            }
        }
    private:
        HWND nativeWindow = nullptr;
        juce::AudioProcessor& owner;
        bool frozen = false, wasEnabled = true, nativeWasEnabled = true;
    };
    class EditorSurface final : public juce::Component, private juce::KeyListener,
                                private juce::FocusChangeListener
    {
        // Only installed around a timed show. This JUCE version notifies the
        // editor after adding its HWND bridge, before IPlugView::attached.
        // The surface listener follows the existing movement watchers and
        // precedes the outer peer's ShowWindow. Absent milestones stay zero.
        struct ShowProbe final : juce::ComponentListener
        {
            ShowProbe(EditorTiming& record, juce::Component& hostSurface, juce::Component* editor)
                : timing(record), surface(&hostSurface), content(editor) {}
            void attach()
            {
                surface->addComponentListener(this);
                if (content) content->addComponentListener(this);
            }
            ~ShowProbe() override
            {
                if (content) content->removeComponentListener(this);
                if (surface) surface->removeComponentListener(this);
            }
            void componentChildrenChanged(juce::Component& parent) override
            {
                if (timing.bridgeAdded || content.getComponent() != &parent) return;
                for (auto* child : parent.getChildren())
                    if (auto* bridge = dynamic_cast<juce::HWNDComponent*>(child); bridge && bridge->getHWND())
                    { timing.bridgeAdded = editorTick(); break; }
            }
            void componentVisibilityChanged(juce::Component& changed) override
            {
                if (!timing.visibilityListenersDone && surface.getComponent() == &changed && changed.isVisible())
                    timing.visibilityListenersDone = editorTick();
            }
            EditorTiming& timing;
            juce::Component::SafePointer<juce::Component> surface, content;
        };
    public:
        EditorSurface()
        {
            // This surface paints every pixel. Establish opacity before its
            // child peer is created: JUCE's transparent child placement adds
            // the host's screen origin twice on Windows.
            setOpaque(true);
            juce::Desktop::getInstance().addFocusChangeListener(this);
        }
        ~EditorSurface() override
        {
            juce::Desktop::getInstance().removeFocusChangeListener(this);
            if (publishedHeight > 0)
                if (auto child = window()) RemovePropW(child, NativeAuthoringHost::panelHeightKey);
            nativeClip.detach();
            if (auto* editor = dynamic_cast<juce::AudioProcessorEditor*>(content.get()))
                editor->getAudioProcessor()->editorBeingDeleted(editor);
            // Destroy the attached vendor view before removing its native peer.
            content.reset(); viewport.setViewedComponent(nullptr, false); removeFromDesktop();
            if (owner) CloseHandle(owner);
        }
        bool preparePeer(const control::EditorHost& binding, DWORD clientPid)
        {
            return bindHost(binding, clientPid) && !IsWindowVisible(host) && createPeer();
        }
        bool canUsePreparedPeer(const control::EditorHost& binding, DWORD clientPid) const
        {
            const auto child = window();
            return child && matchesHost(binding, clientPid) && IsWindow(child) && GetParent(child) == host;
        }
        bool start(juce::AudioProcessor& processor, const juce::String& format, const control::EditorHost& binding, DWORD clientPid,
                   MeteredSlider::SignalSource outputMeter, EditorTiming* timing)
        {
            const bool prepared = getPeer() != nullptr;
            if (prepared ? !matchesHost(binding, clientPid) || !resizeToHost() : !bindHost(binding, clientPid)) return false;
            if (timing) timing->preparedPeer = prepared;
            if (format == "LV2") content = std::make_unique<Lv2ParameterEditor>(processor);
            else
            {
                auto* editor = openRequestedEditor(processor, format);
                canPark = format == "VST3" && editor && !dynamic_cast<juce::GenericAudioProcessorEditor*>(editor);
                if (!editor) editor = new juce::GenericAudioProcessorEditor(processor);
                if (auto* curve = dynamic_cast<GraphicEqEditor*>(editor)) curve->setLiveCurveEditing(true);
                if (dynamic_cast<IntuitiveEditor*>(editor) || dynamic_cast<TransparentToneEditor*>(editor))
                    faderProperty = "AuraRackFader-" + nonce;
                content.reset(editor);
            }
            if (timing) timing->created = editorTick();
            if (outputMeter) hifi::bindSignalMeters(*content, outputMeter);
            addAndMakeVisible(viewport); viewport.setViewedComponent(content.get(), false);
            viewport.useBlankMetal(*this);
            viewport.setTitle(juce::String::fromUTF8("机器面板"));
            viewport.setDescription(juce::String::fromUTF8("面板放不下时，在两侧空白处拖动或滚动。也可以拖动边缘的银色滑轨。插件未接管 Page Up / Page Down 时可按键翻页。"));
            nativeClip.attach(*content);
            setWantsKeyboardFocus(true); addKeyListener(this); content->addKeyListener(this);
            if (!prepared && !createPeer()) return false;
            if (timing) timing->peerCreated = editorTick();
            if (!parentValid() || !resizeToHost()) return false;
            if (timing) timing->laidOut = editorTick();
            pendingPaintTiming = timing;
            return true;
        }
    private:
        bool bindHost(const control::EditorHost& binding, DWORD clientPid)
        {
            if (!binding.hwnd || binding.hwnd > UINTPTR_MAX || binding.reserved || !binding.ownerCreated
                || binding.ownerPid != clientPid || !control::validEditorNonce(binding.nonce)) return false;
            description = binding; host = reinterpret_cast<HWND>(static_cast<uintptr_t>(binding.hwnd));
            nonce = juce::String::fromUTF8(binding.nonce.data(), int(binding.nonce.size()));
            owner = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, binding.ownerPid);
            return parentValid();
        }
        bool createPeer()
        {
            // The worker owns the same live processor/editor. Its only desktop
            // peer is created directly as a hidden child of the verified slot.
            setVisible(false); addToDesktop(0, host);
            const auto child = window();
            return parentValid() && child && GetParent(child) == host && (GetWindowLongPtrW(child, GWL_STYLE) & WS_CHILD)
                && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(child), GetWindowDpiAwarenessContext(host));
        }
    public:
        bool park(const control::EditorHost& binding, DWORD clientPid)
        {
            if (!canPark || !matchesHost(binding, clientPid) || !IsWindow(window())) return false;
            freeze(true);
            setVisible(false);
            return IsWindow(window()) && !(GetWindowLongPtrW(window(), GWL_STYLE) & WS_VISIBLE)
                && !IsWindowEnabled(window());
        }
        bool inspectionRequested(const control::EditorHost& binding, DWORD clientPid) const
        {
            return canPark && canUsePreparedPeer(binding, clientPid)
                && !(GetWindowLongPtrW(host, GWL_STYLE) & WS_VISIBLE)
                && GetPropW(host, NativeAuthoringHost::inspectionKey(nonce).toWideCharPointer()) == window();
        }
        bool stillInspecting(const control::EditorHost& binding, DWORD clientPid) const
        {
            return frozen && inspectionRequested(binding, clientPid)
                && !(GetWindowLongPtrW(window(), GWL_STYLE) & WS_VISIBLE) && !IsWindowEnabled(window());
        }
        bool resume(const control::EditorHost& binding, DWORD clientPid, EditorTiming* timing)
        {
            if (!matchesHost(binding, clientPid) || !resizeToHost()) return false;
            freeze(false);
            pendingPaintTiming = timing;
            return true;
        }
        void revealFader(uintptr_t key, bool takeFocus)
        {
            const auto find = [key](const juce::String& family, const auto& controls)
            {
                // Match the single-use hint only against this editor's
                // descriptors and known phrases. No text or settings cross
                // the window boundary. Ambiguous hints have no effect.
                ListeningControlMatch::Option result;
                const auto accept = [&](const juce::String& id, const juce::String& phrase)
                {
                    if (NativeAuthoringHost::faderKey(family, id, phrase) != key) return true;
                    if (result.id.isNotEmpty()) return false;
                    result = {id, {}, phrase};
                    return true;
                };
                for (const auto& control : controls)
                {
                    if (!accept(control.id, {})) return ListeningControlMatch::Option{};
                    for (const auto& request : listeningRequests)
                    {
                        if (std::string_view(control.id) != request.control) continue;
                        for (const auto& word : juce::StringArray::fromTokens(juce::String::fromUTF8(request.phrases.data()), "|", {}))
                            if (word.isNotEmpty() && !accept(control.id, word)) return ListeningControlMatch::Option{};
                    }
                }
                return result;
            };
            juce::Component* strip = nullptr;
            if (auto* voice = dynamic_cast<IntuitiveEditor*>(content.get()))
            {
                const auto hint = find("intuitive-voicing", IntuitiveKernel::descriptors());
                if (hint.id.isNotEmpty()) strip = voice->revealControl(hint.id, hint.request, takeFocus);
            }
            else if (auto* tone = dynamic_cast<TransparentToneEditor*>(content.get()))
            {
                const auto hint = find("intuitive-tone", TransparentToneKernel::descriptors());
                if (hint.id.isNotEmpty()) strip = tone->revealControl(hint.id, hint.request, takeFocus);
            }
            if (strip) NativeEditorViewport::revealControl(viewport, *content, strip);
        }
        bool service()
        {
            if (!parentValid() || !resizeToHost()) return false;
            // Publish the mounted HWND first. The controller verifies and
            // positions it before exposing the slot. Showing the child too
            // early runs JUCE's first Direct2D paint inside the open command.
            const bool opening = !isVisible() && (GetWindowLongPtrW(host, GWL_STYLE) & WS_VISIBLE);
            const auto fader = faderProperty.isNotEmpty() && (opening || isVisible())
                ? reinterpret_cast<uintptr_t>(RemovePropW(window(), faderProperty.toWideCharPointer())) : uintptr_t{};
            if (opening)
            {
                const bool foreground = fader && GetForegroundWindow() == GetAncestor(host, GA_ROOT);
                // While hidden the editor can select its bank without taking
                // focus from another application. Consume the hint only once.
                if (fader && !foreground) revealFader(fader, false);
                // A synchronous paint may clear the pending member during show.
                if (auto* timing = pendingPaintTiming)
                {
                    ShowProbe probe(*timing, *this, canPark && !timing->reused ? content.get() : nullptr);
                    probe.attach();
                    timing->showBegan = editorTick();
                    setVisible(true);
                    if (!probe.surface) return false;
                    timing->showReturned = editorTick();
                }
                else setVisible(true);
                if (foreground) revealFader(fader, GetForegroundWindow() == GetAncestor(host, GA_ROOT));
            }
            else if (fader && !frozen && isEnabled() && IsWindowEnabled(window())
                     && (GetWindowLongPtrW(host, GWL_STYLE) & WS_VISIBLE))
            {
                // The user searched again in the mounted child. A stale or
                // background request must never claim keyboard focus.
                revealFader(fader, GetForegroundWindow() == GetAncestor(host, GA_ROOT));
            }
            if (RemovePropW(host, ("AuraCabinetEnter-" + nonce).toWideCharPointer())
                && GetForegroundWindow() == GetAncestor(host, GA_ROOT)) content->grabKeyboardFocus();
            return true;
        }
        HWND window() const noexcept { return getPeer() ? static_cast<HWND>(getPeer()->getNativeHandle()) : nullptr; }
        const std::array<char, 32>& hostNonce() const noexcept { return description.nonce; }
        bool commitNumbers() { return !content || commitNativeControlText(*content); }
        void freeze(bool active)
        {
            if (active == frozen) return;
            frozen = active;
            if (active)
            {
                wasEnabled = isEnabled(); nativeWasEnabled = window() && IsWindowEnabled(window());
                setEnabled(false); if (window()) EnableWindow(window(), FALSE);
            }
            else
            {
                setEnabled(wasEnabled); if (window() && IsWindow(window())) EnableWindow(window(), nativeWasEnabled);
            }
        }
        void resized() override { layoutBay(); }
        void paint(juce::Graphics& g) override
        {
            if (pendingPaintTiming && !pendingPaintTiming->firstSurfacePaintBegan && g.clipRegionIntersects(viewport.getBounds()))
                pendingPaintTiming->firstSurfacePaintBegan = editorTick();
            g.fillAll(hifi::base);
            const auto bay = viewport.getBounds();
            if (bay == getLocalBounds()) return;
            hifi::chassis(g, getLocalBounds());
            // Solid mounting ears, not an invented display or live component.
            for (const auto side : {juce::Rectangle<int>(0, 0, bay.getX(), getHeight()),
                                    juce::Rectangle<int>(bay.getRight(), 0, getWidth() - bay.getRight(), getHeight())})
            {
                if (side.getWidth() < 12) continue;
                const auto plate = side.reduced(5, 8);
                g.setColour(juce::Colour(0xff303130)); g.fillRect(plate);
                hifi::detail::textureFill(g, hifi::detail::brushTile(), plate.toFloat(), .7f);
                g.setColour(juce::Colours::white.withAlpha(.14f));
                g.drawLine(float(plate.getX()), float(plate.getY()), float(plate.getRight()), float(plate.getY()));
                g.setColour(juce::Colours::black.withAlpha(.5f));
                g.drawLine(float(plate.getRight()), float(plate.getY()), float(plate.getRight()), float(plate.getBottom()));
                if (plate.getWidth() < 24 || plate.getHeight() < 48) continue;
                viewport.paintGrip(g, plate);
                const float x = float(side.getCentreX());
                for (const float y : {float(plate.getY() + 18), float(plate.getBottom() - 18)})
                {
                    g.setColour(juce::Colours::black.withAlpha(.7f)); g.fillEllipse(x - 6, y - 6, 12, 12);
                    juce::ColourGradient cap(juce::Colour(0xffa6aaa8), x - 4, y - 4,
                                             juce::Colour(0xff444746), x + 4, y + 4, false);
                    g.setGradientFill(cap); g.fillEllipse(x - 4, y - 4, 8, 8);
                    g.setColour(juce::Colour(0xff242625)); g.drawLine(x - 2, y + 2, x + 2, y - 2, 1.2f);
                }
            }
            g.setColour(juce::Colours::black.withAlpha(.7f)); g.drawRect(bay.expanded(2), 2);
            g.setColour(juce::Colours::white.withAlpha(.12f)); g.drawRect(bay.expanded(3), 1);
        }
        void paintOverChildren(juce::Graphics& g) override
        {
            if (pendingPaintTiming && g.clipRegionIntersects(viewport.getBounds()))
            {
                const auto stamp = editorTick();
                if (!pendingPaintTiming->firstPaint) pendingPaintTiming->firstPaint = stamp;
                if (IsWindowVisible(window()))
                {
                    pendingPaintTiming->firstVisiblePaint = stamp;
                    pendingPaintTiming = nullptr;
                }
            }
        }
    private:
        bool matchesHost(const control::EditorHost& binding, DWORD clientPid) const
        {
            return !binding.reserved && binding.ownerPid == clientPid && binding.hwnd == description.hwnd
                && binding.ownerPid == description.ownerPid && binding.ownerCreated == description.ownerCreated
                && binding.nonce == description.nonce && parentValid();
        }
        void layoutBay()
        {
            if (!content) { viewport.setBounds(getLocalBounds()); return; }
            const int bar = viewport.getScrollBarThickness();
            juce::Point<int> minimum;
            const bool responsive = NativeEditorViewport::fitOwnedEditor(*content, {getWidth(), getHeight()}, bar, &minimum);
            // A responsive panel may fill a much larger bay. Its minimum
            // must not grow with the bay or a wide layout can never shrink.
            if (!responsive) minimum = {content->getWidth(), content->getHeight()};
            const auto wanted = int(juce::jlimit<int64_t>(1, 16384,
                int64_t(minimum.y) + (minimum.x > getWidth() ? bar : 0)));
            if (wanted != publishedHeight)
                if (auto child = window(); child && SetPropW(child, NativeAuthoringHost::panelHeightKey,
                    reinterpret_cast<HANDLE>(uintptr_t(wanted))))
                    publishedHeight = wanted;
            if (responsive)
            {
                if (viewport.getBounds() != getLocalBounds()) { viewport.setBounds(getLocalBounds()); repaint(); }
                return;
            }
            const juce::Point<int> natural(juce::jmax(1, content->getWidth()), juce::jmax(1, content->getHeight()));
            // Centre after allocating the rails. Decorative mounting ears
            // must never cost a second axis of scrolling.
            const int availableW = juce::jmax(1, getWidth());
            const int availableH = juce::jmax(1, getHeight());
            bool horizontal = false, vertical = false;
            for (int pass = 0; pass < 3; ++pass)
            {
                horizontal = natural.x > availableW - (vertical ? bar : 0);
                vertical = natural.y > availableH - (horizontal ? bar : 0);
            }
            const int width = juce::jmin(availableW, natural.x + (vertical ? bar : 0));
            const int height = juce::jmin(availableH, natural.y + (horizontal ? bar : 0));
            const juce::Rectangle<int> bay((getWidth() - width) / 2, (getHeight() - height) / 2, width, height);
            if (viewport.getBounds() != bay) { viewport.setBounds(bay); repaint(); }
        }
        void globalFocusChanged(juce::Component* focused) override
        {
            if (!frozen && content && !juce::ModifierKeys::getCurrentModifiers().isAnyMouseButtonDown())
                NativeEditorViewport::revealControl(viewport, *content, focused);
        }
        bool parentValid() const
        {
            DWORD pid = 0;
            return owner && WaitForSingleObject(owner, 0) == WAIT_TIMEOUT
                && nativeProcessCreation(owner) == description.ownerCreated && IsWindow(host)
                && GetWindowThreadProcessId(host, &pid) && pid == description.ownerPid
                && GetPropW(host, ("AuraCabinetHost-" + nonce).toWideCharPointer())
                && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(host), GetThreadDpiAwarenessContext());
        }
        bool resizeToHost()
        {
            if (!fitEmbeddedPeer(*this, host)) return false;
            // service() already runs on the message thread. Refit a plugin
            // that changed its own size without adding a teardown listener.
            layoutBay();
            return true;
        }
        bool keyPressed(const juce::KeyPress& key) override
        {
            // JUCE visits listeners before the focused component. Handle paging
            // only as a parent fallback so the plugin keeps its own shortcuts.
            return !frozen && isEnabled() && !isCurrentlyBlockedByAnotherModalComponent()
                && NativeEditorViewport::pageVertically(viewport, key);
        }
        bool keyPressed(const juce::KeyPress& key, juce::Component*) override
        {
            return key.getKeyCode() == juce::KeyPress::F6Key && parentValid()
                && SetPropW(host, ("AuraCabinetReturn-" + nonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1)));
        }
        std::unique_ptr<juce::Component> content;
        PanelViewport viewport;
        NativeHwndViewportClip nativeClip;
        control::EditorHost description{};
        HANDLE owner = nullptr;
        HWND host = nullptr;
        juce::String nonce, faderProperty;
        int publishedHeight = 0;
        EditorTiming* pendingPaintTiming = nullptr;
        bool frozen = false, wasEnabled = true, nativeWasEnabled = true, canPark = false;
    };
    void prepareIdleEditorPeer()
    {
        if (editorPeerAttempted || control::acquire(channel.data->editorHostReady) != 1 || !graphicsReady()) return;
        editorPeerAttempted = true;
        // Keep this invisible and unpublished. Loading the chosen processor UI
        // and accepting it into the cabinet still happen only for an open command.
        try
        {
            [[maybe_unused]] const auto device = takeGraphics();
            auto surface = std::make_unique<EditorSurface>();
            if (surface->preparePeer(channel.data->editorHost, control::acquire(channel.data->clientPid)))
                idleEditor = std::move(surface);
        }
        catch (...) {} // Optional preparation leaves the normal on-demand open available.
    }
    void closeEmbeddedEditors()
    {
        embeddedEditor.reset();
        inspectionEditor.reset();
        parkedEditor.reset();
        idleEditor.reset();
    }
    void freezeEditors(bool active)
    {
        for (auto& lane : editors) for (auto& window : lane) if (window) window->freeze(active);
        if (embeddedEditor) embeddedEditor->freeze(active);
    }
    bool commitEditorNumbers()
    {
        for (uint32_t lane = 0; lane <= control::masterLane; ++lane)
        {
            if (lane >= engine.lanes.size() && lane != control::masterLane) continue;
            const auto& slots = (lane == control::masterLane ? engine.master : *engine.lanes[lane]).slots;
            for (size_t slot = 0; slot < std::min(slots.size(), editors[lane].size()); ++slot)
            {
                const auto& effect = *slots[slot];
                if (effect.builtin.isEmpty() && effect.description.pluginFormatName != "LV2") continue;
                if (embeddedEditor && editorLane == lane && editorSlot == slot && !embeddedEditor->commitNumbers()) return false;
                if (auto& editor = editors[lane][slot]; editor && !commitNativeControlText(*editor)) return false;
            }
        }
        return true;
    }
    DWORD apply(const control::Command& command)
    {
        auto& lane = command.lane == control::masterLane ? engine.master : *engine.lanes[command.lane];
        const auto value = static_cast<float>(command.value);
        if (command.op == control::Op::gainDb || command.op == control::Op::pan || command.op == control::Op::mute
            || command.op == control::Op::solo || command.op == control::Op::bypass || command.op == control::Op::protection)
            engine.noteControlChange();
        switch (command.op)
        {
            case control::Op::rmsMeasure:
            case control::Op::loudnessMeasure:
            {
                const bool loudness = command.op == control::Op::loudnessMeasure;
                if (!(loudness ? engine.requestLoudnessMatch() : engine.requestRmsMatch())) return ERROR_NOT_READY;
                applyMeasuredLoudness = loudness && command.value == 1.;
                return ERROR_SUCCESS;
            }
            case control::Op::rmsApply:
                if (!engine.applyRmsMatch()) return ERROR_INVALID_STATE;
                applyMeasuredLoudness = false;
                return ERROR_SUCCESS;
            case control::Op::rmsReset:
                applyMeasuredLoudness = false;
                engine.resetRmsMatch();
                break;
            case control::Op::sourceGainDb: return engine.setSourceGainDb(value) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
            case control::Op::nodeGainDb: return engine.setNodeGainDb(command.lane == control::masterLane ? -1 : int(command.lane), command.slot, value) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
            case control::Op::hostMix: return engine.setHostMix(command.lane == control::masterLane ? -1 : int(command.lane), command.slot, value) ? ERROR_SUCCESS : ERROR_INVALID_PARAMETER;
            case control::Op::gainDb: lane.gainDb.store(value); break;
            case control::Op::pan: lane.pan.store(value); break;
            case control::Op::mute: lane.mute.store(value != 0); break;
            case control::Op::solo:
                if (value) engine.setChannelAudition(-1);
                lane.solo.store(value != 0); break;
            case control::Op::channelAudition:
                return engine.setChannelAudition(value ? int(command.lane) : -1) ? ERROR_SUCCESS : ERROR_INVALID_STATE;
            case control::Op::bypass: lane.slots[command.slot]->bypass.store(value != 0); break;
            case control::Op::referenceInput:
                if (value && (engine.channelAuditionLane() >= 0 || engine.differenceAuditionActive())) return ERROR_INVALID_STATE;
                if (!value) engine.setDifferenceAudition(false);
                engine.referenceInput.store(value != 0); break;
            case control::Op::differenceAudition:
                return engine.setDifferenceAudition(value != 0) ? ERROR_SUCCESS : ERROR_INVALID_STATE;
            case control::Op::protection: engine.protection.store(value != 0); break;
            case control::Op::editor:
            {
                // A published host requests the cabinet path. A rejected host
                // never falls back to a displayed top-level DocumentWindow.
                if (channel.data->editorHost.hwnd)
                {
                    // Hiding an embedded peer does not guarantee focusLost.
                    // Commit native numeric text before a close or a switch
                    // destroys the panel, including the close preceding Save.
                    const bool closingCurrent = embeddedEditor && editorLane == command.lane && editorSlot == command.slot;
                    if (embeddedEditor && (value || closingCurrent) && !commitEditorNumbers()) return ERROR_RETRY;
                    const auto& binding = channel.data->editorHost;
                    const auto clientPid = control::acquire(channel.data->clientPid);
                    if (!value)
                    {
                        if (closingCurrent && embeddedEditor->inspectionRequested(binding, clientPid)
                            && embeddedEditor->park(binding, clientPid) && embeddedEditor->stillInspecting(binding, clientPid))
                            inspectionEditor = std::move(embeddedEditor);
                        else if (closingCurrent || (inspectionEditor && editorLane == command.lane && editorSlot == command.slot))
                            closeEmbeddedEditors();
                        editorError = ERROR_SUCCESS; break;
                    }
                    auto& effect = *lane.slots[command.slot];
                    auto* processor = effect.processor.get();
                    if (!processor) return ERROR_NOT_SUPPORTED;
                    auto* timing = editorTimingFile != juce::File() && editorTimingCount < editorTimings.size()
                        ? &editorTimings[editorTimingCount++] : nullptr;
                    if (timing)
                    { timing->lane = command.lane; timing->slot = command.slot; timing->began = editorTick(); }
                    // Only an explicit open can wait here. Hold the native
                    // image across peer creation and read the latest host
                    // identity after waiting, before binding any window.
                    [[maybe_unused]] const auto device = takeGraphics();
                    const auto& format = effect.description.pluginFormatName;
                    editorPeerAttempted = true;
                    std::unique_ptr<EditorSurface> surface;
                    // A measurement detour doesn't change the previous-machine pair.
                    // Never use a retained view for another slot, host or process.
                    if (inspectionEditor)
                    {
                        if (editorLane == command.lane && editorSlot == command.slot
                            && inspectionEditor->stillInspecting(binding, clientPid))
                            surface = std::move(inspectionEditor);
                        else closeEmbeddedEditors();
                    }
                    else if (parkedLane == command.lane && parkedSlot == command.slot)
                        surface = std::move(parkedEditor);
                    else parkedEditor.reset();
                    if ((editorLane != command.lane || editorSlot != command.slot)
                        && format == "VST3" && embeddedEditor && embeddedEditor->park(binding, clientPid))
                    {
                        parkedEditor = std::move(embeddedEditor);
                        parkedLane = editorLane; parkedSlot = editorSlot;
                    }
                    else embeddedEditor.reset();
                    editors = {}; editorLane = command.lane; editorSlot = command.slot;
                    if (timing) timing->oldClosed = editorTick();
                    const bool reused = surface && surface->resume(binding, clientPid, timing);
                    bool mounted = reused;
                    if (reused)
                    {
                        if (timing) { timing->reused = true; timing->created = timing->oldClosed; }
                    }
                    else
                    {
                        surface.reset(); // Release a rejected peer before asking the same processor for another editor.
                        if (idleEditor && idleEditor->canUsePreparedPeer(binding, clientPid)) surface = std::move(idleEditor);
                        else { idleEditor.reset(); surface = std::make_unique<EditorSurface>(); }
                        mounted = surface->start(*processor, format, binding, clientPid, editorOutputMeter(effect, lane), timing);
                    }
                    if (timing) { timing->mounted = editorTick(); timing->accepted = mounted; }
                    if (!mounted)
                    { closeEmbeddedEditors(); editorError = ERROR_INVALID_WINDOW_HANDLE; return editorError; }
                    embeddedEditor = std::move(surface); editorError = ERROR_SUCCESS; break;
                }
                auto& window = editors[command.lane][command.slot];
                if (!value) { window.reset(); break; }
                auto* processor = lane.slots[command.slot]->processor.get();
                if (!processor) return ERROR_NOT_SUPPORTED;
                if (!window) window = std::make_unique<EditorWindow>(*processor, lane.slots[command.slot]->description.pluginFormatName, lane.slots[command.slot]->customName(),
                    editorOutputMeter(*lane.slots[command.slot], lane));
                else { window->setVisible(true); window->toFront(true); }
                break;
            }
            default: return ERROR_INVALID_PARAMETER;
        }
        return ERROR_SUCCESS;
    }
    control::Snapshot capture()
    {
        control::Snapshot state{}; state.revision = ++revision;
        if (processingTimeProvider) state.processingTime = processingTimeProvider();
        state.editor.error = editorError;
        if (embeddedEditor)
        {
            state.editor.hwnd = uint64_t(reinterpret_cast<uintptr_t>(embeddedEditor->window()));
            state.editor.nonce = embeddedEditor->hostNonce(); state.editor.lane = editorLane; state.editor.slot = editorSlot;
        }
        state.laneCount = static_cast<uint32_t>(engine.lanes.size()); state.latency = static_cast<uint32_t>(engine.pdcLatency);
        state.inputPeak = engine.inputPeak.load(); state.outputPeak = engine.outputPeak.load();
        state.meters.available = 1;
        state.meters.input = engine.inputDisplayPeak.load(); state.meters.output = engine.outputDisplayPeak.load();
        state.meters.source = engine.sourceDisplayPeak.load();
        state.sourceGainDb = engine.sourceGainDb.load(); state.sourcePeak = engine.sourcePeak.load();
        state.flags = (engine.protection.load() ? 1u : 0u) | (engine.clipped.load() ? 2u : 0u) | (engine.referenceInput.load() ? 4u : 0u)
            | (engine.differenceAuditionActive() ? control::differenceAuditionFlag : 0u)
            | (engine.rmsMatchMetric() == ProcessGraph::MatchMetric::shortTermLoudness ? control::shortTermMatchFlag : 0u);
        state.rms.phase = static_cast<uint32_t>(engine.rmsMatchState());
        state.rms.wetTrimDb = engine.rmsMatchWetTrimDb(); state.rms.referenceTrimDb = engine.rmsMatchReferenceTrimDb();
        ProcessGraph::RmsMatch measured{};
        if (engine.readRmsMatch(measured))
        {
            state.rms.issue = static_cast<uint32_t>(measured.issue);
            state.rms.referenceRms = measured.referenceRms; state.rms.wetRms = measured.wetRms;
            state.rms.differenceDb = measured.differenceDb; state.rms.measuredFrames = measured.measuredFrames;
        }
        auto laneView = [&](Lane& lane, uint32_t index)
        {
            auto& view = state.lanes[index]; lane.name.copyToUTF8(view.name, sizeof(view.name));
            view.gainDb = lane.gainDb.load(); view.pan = lane.pan.load(); view.peak = lane.peak.load();
            state.meters.lanes[index] = lane.displayPeak.load();
            view.flags = (lane.mute.load() ? 1u : 0u) | (lane.solo.load() ? 2u : 0u)
                | (engine.channelAuditionLane() == int(index) ? control::channelAuditionFlag : 0u);
            view.latency = static_cast<uint32_t>(lane.latency); view.slotCount = static_cast<uint32_t>(lane.slots.size());
            for (size_t i = 0; i < lane.slots.size(); ++i)
            {
                auto& slot = *lane.slots[i]; auto& insert = view.slots[i];
                (slot.processor ? slot.processor->getName() : slot.description.name).copyToUTF8(insert.name, sizeof(insert.name));
                insert.latency = static_cast<uint32_t>(slot.latency);
                insert.gainDb = slot.nodeGainDb.load(); insert.peak = slot.nodePeak.load(); insert.hostMix = slot.hostMix.load();
                state.meters.slots[index][i] = slot.nodeDisplayPeak.load();
                insert.flags = (slot.bypass.load() ? 1u : 0u) | (slot.processor ? 2u : 0u)
                    | ((editors[index][i] && editors[index][i]->isVisible())
                        || (embeddedEditor && editorLane == index && editorSlot == i) ? 4u : 0u);
            }
        };
        for (uint32_t i = 0; i < state.laneCount; ++i) laneView(*engine.lanes[i], i);
        laneView(engine.master, control::masterLane); return state;
    }
    ProcessGraph& engine;
    control::Mapping channel;
    std::array<std::array<std::unique_ptr<EditorWindow>, control::maxSlots>, control::maxLanes + 1> editors;
    // embeddedEditor and inspectionEditor are mutually exclusive.
    std::unique_ptr<EditorSurface> embeddedEditor, inspectionEditor, parkedEditor, idleEditor;
    uint32_t parkedLane = 0, parkedSlot = 0;
    juce::File editorTimingFile;
    std::array<EditorTiming, 16> editorTimings{};
    size_t editorTimingCount = 0;
    uint32_t editorLane = 0, editorSlot = 0;
    DWORD editorError = ERROR_SUCCESS;
    control::Reply response{};
    uint64_t previousSequence = 0, revision = 0;
    double nextTelemetryAt = 0;
    uint64_t saving = 0;
    std::function<DWORD(uint64_t)> beginSave, pollSave;
    std::function<control::ProcessingTimeView()> processingTimeProvider;
    bool pending = false, polling = false, editorPeerAttempted = false;
};
}
