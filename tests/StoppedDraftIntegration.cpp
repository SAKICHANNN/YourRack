#include "ui/SystemControlView.h"
#include "ui/NativeAuthoringHost.h"
#include "OwnedButtonUiaProbe.h"
#include <atomic>
#include <algorithm>
#include <thread>

namespace aura
{
juce::var runStoppedDraftIntegration(SystemControlView& view, const juce::File& evidence, bool savePreset, bool resumeSingleEffect)
{
    auto* report = new juce::DynamicObject(); juce::var result(report);
    report->setProperty("passed", false);
    report->setProperty("scope", resumeSingleEffect ? "Stopped Programme effect, return and resume, then apply from System and render through the same explicit WASAPI wiring. Digital sample peak only."
        : savePreset ? "Actual exclusive route while saving a native authoring draft as a preset."
        : "Actual virtual-bus/exclusive route, native authoring edit/Save, manual Stop and saved-session restart. No defaults, acoustic, true-peak, latency or presentation-FPS claim.");
    juce::Array<juce::var> cases; bool okay = true;
    const auto check = [&](const char* name, bool passed) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        cases.add(juce::var(row)); okay &= passed; return passed;
    };
    const auto tick = [&] {
        view.timerCallback(); MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) { PostQuitMessage(int(message.wParam)); break; }
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        Sleep(2);
    };
    const auto wait = [&](const std::function<bool()>& done, DWORD milliseconds = 8000) {
        const auto until = GetTickCount64() + milliseconds;
        while (!done() && GetTickCount64() < until) tick();
        return done();
    };
    const auto uia = [&](const char* key, const std::function<juce::var()>& action) {
        std::atomic<bool> complete{false}; juce::var response;
        std::thread thread([&] {
            try { response = action(); }
            catch (...) { auto* error = new juce::DynamicObject(); error->setProperty("error", "UIA exception"); response = juce::var(error); }
            complete.store(true, std::memory_order_release);
        });
        const auto began = GetTickCount64(); bool exceeded = false;
        while (!complete.load(std::memory_order_acquire)) {
            if (!exceeded && GetTickCount64() - began > 12000) { exceeded = true; view.requestClose(); }
            tick();
        }
        thread.join(); report->setProperty(key, response);
        return !exceeded && bool(response["passed"]);
    };
    const auto trim = [&](const juce::File& file) {
        const auto document = juce::JSON::parse(file); juce::MemoryBlock bytes; float value = 0;
        const auto slot = document["lanes"][0]["slots"][0];
        const bool valid = slot["builtin"] == juce::var("Trim") && bytes.fromBase64Encoding(slot["state"].toString()) && bytes.getSize() == sizeof(value);
        if (valid) std::memcpy(&value, bytes.getData(), sizeof(value));
        return std::pair<bool, float>{valid, value};
    };
    liveEditorUiaDetail::ProcessHandle oldWorker{view.controls.retainAttachedWorker()}, child, restartedWorker;
    const auto oldRoute = view.routeDirectory, oldDirectory = view.currentWorkerDirectory();
    const auto original = view.session;
    const auto routePid = view.observed.processId;
    const auto routeCreated = view.observed.ownerCreated;
    const auto workerPid = view.controls.attachedPid();
    const auto workerCreated = view.controls.attachedCreated();
    const auto workerGeneration = view.observed.routeStatus["workerGeneration"].toString();
    const auto graphSequence = view.pendingGraphSequence;
    report->setProperty("oldRouteDirectory", oldRoute.getFullPathName());
    report->setProperty("oldWorkerPid", juce::int64(view.controls.attachedPid()));
    report->setProperty("oldWorkerCreated", juce::String(juce::int64(view.controls.attachedCreated())));
    const auto existingInput = view.processingOnlyRestartWiring ? view.processingOnlyRestartWiring->binding.target : juce::String();
    const bool preparedPower = resumeSingleEffect && existingInput.isNotEmpty();
    report->setProperty("preparedPowerScenario", preparedPower);
    const auto playReference = [&](const char* key, double trimDb) {
        view.inputActionsSelection()(3);
        const bool complete = view.inputTest.active() && wait([&] { return !view.inputTest.active(); }, 8000)
            && view.inputTestObserved.finished && !view.inputTestObserved.cancelled
            && view.inputTestObserved.exitCodeValid && !view.inputTestObserved.exitCode
            && wait([&] { return bool(view.observed.routeStatus["renderPeakObserved"]); }, 2000);
        const double expected = .001 * std::pow(10., (-30. + trimDb) / 20.);
        const double actual = double(view.observed.routeStatus["renderSamplePeak"]);
        const bool settled = complete && wait([&] { return !view.inputTestReadbackDeadline; }, 2000);
        report->setProperty(key, view.observed.routeStatus.clone());
        if (!complete || !bool(view.observed.routeStatus["renderPeakValid"])) return false;
        // The real Windows input can carry unrelated sound. This scenario's
        // launcher measures the 997 Hz tone independently in submitted PCM.
        if (preparedPower) return juce::int64(view.observed.routeStatus["captureTestToneFrames"]) >= 48000;
        report->setProperty(juce::String(key) + "TestCaption", view.inputTestResultCaption);
        return settled && view.inputTestOutputConfirmed && actual > .94 * expected && actual < 1.06 * expected;
    };
    const auto runSingleEffect = [&] {
        if (!check("original reference reaches the exclusive output at the saved unity Trim", playReference("beforeEditRender", 0.0))) return;
        view.onPowerPressed();
        if (!check("Power stops and releases the original route before editing",
            wait([&] { return view.route.cleanlyReleased() && !view.ownsRoute() && view.defaultLease.canClose()
                && view.programmeReadout.actionCaption() == juce::String::fromUTF8("调节效果"); }, 15000)
            && WaitForSingleObject(oldWorker.value, 0) == WAIT_OBJECT_0 && trim(view.session) == std::pair{true, 0.f})) return;
        if (preparedPower && !check("normal Stop retains the confirmed Windows input and hardware wiring",
            view.preparedSystemWiringCurrent() && view.preparedSystemWiring->existingInputOnly
            && view.preparedSystemWiring->binding.target == existingInput)) return;
        const auto savedBefore = view.session;
        const auto savedBytes = savedBefore.loadFileAsString();
        view.programmeReadout.triggerClick();
        if (!check("stopped Programme opens the native machine panel", wait([&] {
            return view.surfaceAccepted && !view.workspacePending && view.authoringVisible && view.ownsAuthoring() && !view.ownsRoute();
        }, 15000))) return;
        uint64_t surface = 0; nativeUnsigned(view.authored.routeStatus["surface"]["hwnd"], surface);
        const HWND hwnd = reinterpret_cast<HWND>(uintptr_t(surface)), parent = GetParent(hwnd);
        const auto childPid = view.authored.processId;
        const auto childCreated = view.authored.ownerCreated;
        child.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, childPid);
        const auto sameDraft = [&] {
            return child.value && GetParent(hwnd) == parent && nativeProcessCreation(child.value) == childCreated
                && WaitForSingleObject(child.value, 0) == WAIT_TIMEOUT && view.authored.processId == childPid
                && view.session == savedBefore && savedBefore.loadFileAsString() == savedBytes && !view.ownsRoute();
        };
        const auto returnToSystem = [&](const char* key) {
            return uia(key, [&] { return probeOwnedButton(hwnd, childPid, childCreated, parent, juce::String::fromUTF8("返回系统")); })
                && wait([&] { return !view.authoringVisible && !IsWindowVisible(parent) && !view.workspacePending
                    && view.workspace == SystemControlView::Workspace::system; }) && sameDraft();
        };
        if (!check("native Trim changes by minus six dB and System hides the same unapplied draft", sameDraft()
            && uia("setTrim", [&] { return probeBuiltinEditorValue(hwnd, childPid, -6.0); })
            && returnToSystem("firstReturn"))) return;
        view.programmeReadout.triggerClick();
        if (!check("Continue editing shows the same Trim panel and its new value", wait([&] {
            return view.authoringVisible && !view.workspacePending && IsWindowVisible(parent);
        }) && sameDraft() && uia("resumedTrim", [&] { return probeBuiltinEditorValue(hwnd, childPid, -6.0, BuiltinProbeControl::trimGain, true); })
            && returnToSystem("secondReturn"))) return;
        const auto draftFile = view.authoringDirectory.getChildFile("authored-session.aura");
        const bool applyReady = wait([&] { return view.firstStartAction.isShowing() && view.firstStartAction.isEnabled()
            && view.firstStartAction.getButtonText().startsWith(juce::String::fromUTF8("应用机柜设置")); });
        report->setProperty("applyReady", applyReady);
        report->setProperty("devicesPendingAtApply", view.deviceQueriesPending());
        report->setProperty("inputFormatPendingAtApply", bool(view.requestedInputFormatScan));
        report->setProperty("outputRatePendingAtApply", bool(view.requestedOutputRateScan));
        report->setProperty("endpointListPendingAtApply", view.endpointDeviceListChangesPending);
        report->setProperty("applyCaption", view.firstStartAction.getButtonText());
        report->setProperty("powerEnabledAtApply", view.start.isEnabled());
        if (applyReady) view.firstStartAction.triggerClick();
        if (!check("applying from System saves minus six dB and keeps playback stopped",
            applyReady && wait([&] { return !view.ownsAuthoring() && view.session == draftFile; }, 15000)
            && !view.ownsRoute() && WaitForSingleObject(child.value, 0) == WAIT_OBJECT_0
            && trim(draftFile) == std::pair{true, -6.f} && savedBefore.loadFileAsString() == savedBytes)) return;
        if (!check("device confirmation completes before the explicit no-takeover restart", wait([&] {
            return !view.deviceQueriesPending() && view.validation().isEmpty() && view.start.isEnabled();
        }, 15000) && view.defaultLease.canClose())) return;
        if (preparedPower)
        {
            if (!check("a verified rack save leaves the existing-input preparation current",
                view.preparedSystemWiringCurrent() && view.preparedSystemWiring->existingInputOnly
                && view.preparedSystemWiring->binding.target == existingInput)) return;
            view.start.triggerClick();
        }
        else view.startStop();
        if (!check("a new worker opens the same exclusive wiring with the applied session", wait([&] {
            return view.audioRunning() && view.controls.current() && view.inputTestBinding().isNotEmpty();
        }, 15000) && view.session == draftFile && view.routeDirectory != oldRoute && view.defaultLease.canClose())) return;
        if (preparedPower && !check("normal Power uses the confirmed Windows input without a lease or a wiring detour",
            view.processingOnlyRestartWiring && view.processingOnlyInputPlayback
            && view.processingOnlyInputPlayback->target == existingInput && !view.takeoverRequested
            && view.defaultLease.status().isVoid() && view.inspection == SystemControlView::Inspection::none)) return;
        restartedWorker.value = view.controls.retainAttachedWorker();
        check("the new driver-bound sample peak reflects the applied minus-six-dB Trim",
            restartedWorker.value && playReference("afterEditRender", -6.0));
    };
    do {
        if (!check("real initial worker is active at unity Trim and conservative master", oldWorker.value && view.audioRunning()
            && trim(original).first && trim(original).second == 0.f && view.controls.snapshot().lanes[control::masterLane].gainDb == -30.f)) break;
        if (resumeSingleEffect) { runSingleEffect(); break; }
        if (savePreset)
        {
            auto* ready = new juce::DynamicObject();
            ready->setProperty("desktopPid", juce::int64(GetCurrentProcessId()));
            ready->setProperty("route", view.observed.routeStatus.clone());
            ready->setProperty("lease", view.defaultLease.status().clone());
            if (!check("explicit exclusive route publishes independent recorder admission",
                view.defaultLease.canClose() && evidence.getChildFile("save-preset-ready.json")
                    .replaceWithText(juce::JSON::toString(juce::var(ready))))) break;
        }
        view.workspaceNodes.onClick();
        if (!check("Nodes opens the current running cabinet view", wait([&] {
            return view.mixerOpen && view.mixer && view.liveMixerReady() && !view.workspacePending;
        }))) break;
        const auto trimId = juce::JSON::parse(original)["lanes"][0]["slots"][0]["instanceId"].toString();
        const juce::Point<int> movedTrim{137,209};
        if (!savePreset)
        {
            auto localLayout = view.mixer->captureViewState();
            for (auto& item : localLayout.positions) if (item.first == trimId) item.second = movedTrim;
            std::reverse(localLayout.stripOrder.begin(), localLayout.stripOrder.end());
            view.mixer->restoreViewState(localLayout);
            report->setProperty("geometryEditScope","Production GUI view-state API; not native mouse-drag verification.");
        }
        const auto containsMovedTrim = [&](const juce::File& file) {
            const auto node = juce::JSON::parse(file)["cabinetPresentation"]["nodes"][juce::Identifier(trimId)];
            return int(node["x"]) == movedTrim.x && int(node["y"]) == movedTrim.y;
        };
        const auto findEdit = [&](auto&& self, juce::Component& component) -> juce::Button* {
            if (component.getComponentID() == "cabinet-edit-routing") return dynamic_cast<juce::Button*>(&component);
            for (auto* child : component.getChildren()) if (auto* found = self(self, *child)) return found;
            return nullptr;
        };
        if (auto* button = findEdit(findEdit, view)) {
            auto* state = new juce::DynamicObject(); state->setProperty("visible", button->isShowing());
            state->setProperty("enabled", button->isEnabled()); state->setProperty("name", button->getButtonText());
            state->setProperty("bounds", button->getScreenBounds().toString());
            report->setProperty("editRoutingComponent", juce::var(state));
        }
        const auto root = static_cast<HWND>(view.getPeer()->getNativeHandle());
        if (!check("actual Edit Rack button requests the separate draft", uia("editRouting", [&] {
            return probeOwnedButton(root, GetCurrentProcessId(), nativeProcessCreation(GetCurrentProcess()),
                GetParent(root), juce::String::fromUTF8("编辑机架"));
        }))) break;
        if (!check("live graph editor opens after explicit edit request", wait([&] {
            return view.ownsAuthoring() && view.surfaceAccepted && view.authored.phase == RouteProcess::Phase::active
                && view.graphFlow == SystemControlView::GraphFlow::editing && view.authoringForRunning;
        }, 15000))) break;
        const auto privateInput=view.authoringDirectory.getChildFile("cabinet-input.aura");
        if (!savePreset && !check("live cabinet arrangement reaches the actual private editing input",
            containsMovedTrim(privateInput))) break;
        const DWORD childPid = view.authored.processId; const uint64_t childCreated = view.authored.ownerCreated;
        uint64_t surface = 0; nativeUnsigned(view.authored.routeStatus["surface"]["hwnd"], surface);
        const HWND hwnd = reinterpret_cast<HWND>(uintptr_t(surface)), parent = GetParent(hwnd);
        child.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, childPid);
        const auto exactChild = [&] { DWORD actual = 0; return child.value && IsWindow(hwnd) && GetParent(hwnd) == parent
            && GetWindowThreadProcessId(hwnd, &actual) && actual == childPid
            && nativeProcessCreation(child.value) == childCreated && WaitForSingleObject(child.value, 0) == WAIT_TIMEOUT; };
        report->setProperty("childPid", juce::int64(childPid)); report->setProperty("childCreated", juce::String(juce::int64(childCreated)));
        if (!check("accepted editing child has its exact retained native identity", exactChild())) break;
        if (!check("native machine Open action is invoked without host bypass", uia("openMachine", [&] {
            return probeOwnedButton(hwnd, childPid, childCreated, parent, juce::String::fromUTF8("打开机器"));
        }))) break;
        const auto openAt = GetTickCount64(); while (GetTickCount64() - openAt < 350) tick();
        if (!check("actual child Trim is changed from zero to minus six dB", uia("trimEdit", [&] {
            return probeBuiltinEditorValue(hwnd, childPid, -6.0);
        }) && exactChild() && view.audioRunning())) break;
        const auto draftFile = view.authoringDirectory.getChildFile("authored-session.aura");
        if (savePreset)
        {
            const auto invoke = [&](const char* key, const char* name, CONTROLTYPEID type = UIA_ButtonControlTypeId) {
                return uia(key, [&] { return probeOwnedButton(hwnd, childPid, childCreated, parent, juce::String::fromUTF8(name), type); });
            };
            const auto qpc = [] { LARGE_INTEGER value{}; QueryPerformanceCounter(&value); return juce::int64(value.QuadPart); };
            LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
            report->setProperty("qpcFrequency", juce::int64(frequency.QuadPart));
            const auto samePlayback = [&] {
                return view.audioRunning() && view.routeDirectory == oldRoute && view.session == original
                    && view.observed.processId == routePid && view.observed.ownerCreated == routeCreated
                    && view.controls.attachedPid() == workerPid && view.controls.attachedCreated() == workerCreated
                    && workerGeneration.isNotEmpty() && view.observed.routeStatus["workerGeneration"].toString() == workerGeneration
                    && view.pendingGraphSequence == graphSequence && WaitForSingleObject(oldWorker.value, 0) == WAIT_TIMEOUT;
            };
            if (!check("continuous external source is live in the original worker",
                wait([&] { return juce::int64(view.observed.routeStatus["captureSignalFrames"]) > 96000; }) && samePlayback())) break;
            report->setProperty("saveQpc", qpc());
            if (!check("actual Save as Preset button works with the Trim editor still open",
                invoke("savePreset", "存为预设"))) break;
            if (!check("child exits cleanly and parent acknowledges preset without handing off the graph", wait([&] {
                return !view.ownsAuthoring() && view.authoringOutcomeHandled;
            }, 10000) && view.authored.exitCodeValid && !view.authored.exitCode && !view.authored.forced
                && view.authored.routeStatus["reason"] == juce::var("preset-saved") && samePlayback()
                && view.graphFlow == SystemControlView::GraphFlow::idle && WaitForSingleObject(child.value, 0) == WAIT_OBJECT_0)) break;
            report->setProperty("savedQpc", qpc());
            const auto saved = trim(draftFile);
            report->setProperty("savedFile", draftFile.getFullPathName());
            report->setProperty("savedTrimDb", saved.second);
            if (!check("minus six dB draft is in Recents and the original session remains selected",
                saved.first && saved.second == -6.f && view.recentSessions.contains(draftFile.getFullPathName()) && samePlayback())) break;
            const auto until = GetTickCount64() + 1800;
            if (!check("original worker keeps playing after the save", wait([&] {
                return !samePlayback() || GetTickCount64() >= until;
            }, 2200) && samePlayback())) break;
            report->setProperty("endQpc", qpc());
            report->setProperty("statusBeforeStop", view.observed.routeStatus.clone());
            view.workspaceSystem.onClick();
            if (!check("preset selection is available in System Output", wait([&] {
                return view.sessionButton.isShowing() && view.sessionButton.isEnabled();
            }))) break;
            view.sessionButton.triggerClick();
            const auto menu = [] {
                auto* active = juce::Component::getCurrentlyModalComponent();
                return active && active->getName() == "menu" ? active : nullptr;
            };
            bool picked = false;
            if (wait([&] { return menu() != nullptr; }))
                for (auto* row : menu()->getChildren())
                    if (auto* handler = row->getAccessibilityHandler(); handler
                        && handler->getTitle() == view.recentSessionLabel(draftFile))
                    {
                        picked = handler->getActions().invoke(juce::AccessibilityActionType::press);
                        break;
                    }
            if (!check("saved preset can be chosen from the real preset menu", picked)) break;
            if (!check("choosing the saved preset replaces only the worker and applies its Trim", wait([&] {
                const auto& status = view.observed.routeStatus;
                return view.graphFlow == SystemControlView::GraphFlow::idle && view.pendingGraphSequence != graphSequence
                    && view.session != original && view.controls.current() && view.controls.attachedPid() != workerPid
                    && status["graphPhase"] == juce::var("completed") && bool(status["graphCommitted"])
                    && bool(status["graphCleanupComplete"]) && !bool(status["graphRetiredForced"]);
            }, 12000) && view.audioRunning() && view.routeDirectory == oldRoute
                && view.observed.processId == routePid && view.observed.ownerCreated == routeCreated
                && WaitForSingleObject(oldWorker.value, 0) == WAIT_OBJECT_0
                && trim(view.session) == saved && trim(draftFile) == saved
                && view.controls.snapshot().lanes[control::masterLane].gainDb == -30.f)) break;
            restartedWorker.value = view.controls.retainAttachedWorker();
            if (!check("replacement worker stays attached during independent readback", restartedWorker.value != nullptr)) break;
            report->setProperty("presetAppliedQpc", qpc());
            const auto appliedUntil = GetTickCount64() + 1600;
            if (!check("the chosen preset keeps playing on the same output", wait([&] {
                return !view.audioRunning() || GetTickCount64() >= appliedUntil;
            }, 2000) && view.audioRunning() && WaitForSingleObject(restartedWorker.value, 0) == WAIT_TIMEOUT)) break;
            report->setProperty("presetAppliedEndQpc", qpc());
            break;
        }
        view.onPowerPressed();
        if (!check("manual Power retains the exact dirty cabinet while stopping real audio", exactChild()
            && view.retainedStoppedDraftCurrent() && !view.authoringForRunning && view.graphFlow == SystemControlView::GraphFlow::idle)) break;
        if (!check("original exclusive route and worker exit naturally before saving draft", wait([&] {
            return !view.ownsRoute() && view.observed.cleanupComplete && !view.inputTest.active()
                && view.defaultLease.canClose() && WaitForSingleObject(oldWorker.value, 0) == WAIT_OBJECT_0;
        }, 15000) && view.observed.exitCodeValid && !view.observed.exitCode && !view.observed.forced && exactChild())) break;
        report->setProperty("firstRouteOutcome", view.observed.routeStatus.clone());
        const auto checkpoint = oldDirectory.getChildFile("worker-session.aura"); const auto oldTrim = trim(checkpoint);
        if (!check("stopped old worker checkpoint still contains original zero dB Trim", oldTrim.first && oldTrim.second == 0.f)) break;
        if(!check("private layout carry never rewrites the old audio worker checkpoint",!containsMovedTrim(checkpoint))) break;
        if (!check("actual retained child Apply Changes action is invoked", uia("saveAndReturn", [&] {
            return probeOwnedButton(hwnd, childPid, childCreated, parent, juce::String::fromUTF8("应用修改"));
        }))) break;
        if (!check("actual saved child exits cleanly and its draft becomes the next session", wait([&] {
            return !view.ownsAuthoring() && view.authoringOutcomeHandled && view.session == draftFile;
        }, 15000) && view.authored.exitCodeValid && !view.authored.exitCode && !view.authored.forced
            && bool(view.authored.routeStatus["sessionSnapshotSaved"]) && WaitForSingleObject(child.value, 0) == WAIT_OBJECT_0
            && view.supersededStoppedRoute == oldRoute && !view.snapshotAccepted)) break;
        const bool adoptedLate = view.acceptStoppedSession();
        if(!check("native Save preserves the inherited cabinet arrangement",containsMovedTrim(draftFile))) break;
        const auto savedTrim = trim(draftFile);
        report->setProperty("savedFile", draftFile.getFullPathName()); report->setProperty("savedTrimDb", savedTrim.second);
        if (!check("saved native draft retains minus six dB and resists late old checkpoint", savedTrim.first && savedTrim.second == -6.f
            && !adoptedLate && view.session == draftFile)) break;
        view.startStop();
        if (!check("next manually routed startup uses saved draft with a new real worker", wait([&] {
            return view.audioRunning() && view.controls.current() && view.inputTestBinding().isNotEmpty();
        }, 15000) && view.routeDirectory != oldRoute && view.session == draftFile)) break;
        topology::Snapshot preparedLayout; juce::String layoutError;
        const bool layoutRead=topology::readPreparedTopology(topology::preparedTopologyFile(view.currentWorkerDirectory()),
            view.controls.attachedPid(),view.controls.attachedCreated(),preparedLayout,layoutError);
        const auto carried=preparedLayout.presentation["nodes"][juce::Identifier(trimId)];
        if(!check("restarted real worker receipts the inherited saved presentation",layoutRead
            && int(carried["x"])==movedTrim.x && int(carried["y"])==movedTrim.y)) break;
        restartedWorker.value = view.controls.retainAttachedWorker();
        if (!check("restarted worker exact handle is retained", restartedWorker.value != nullptr)) break;
        report->setProperty("newRouteDirectory", view.routeDirectory.getFullPathName());
        report->setProperty("newWorkerPid", juce::int64(view.controls.attachedPid()));
        report->setProperty("newWorkerCreated", juce::String(juce::int64(view.controls.attachedCreated())));
        view.workspaceSystem.onClick(); tick(); view.inputActionsSelection()(3);
        const bool sourceStarted = view.inputTest.active();
        if (!check("finite low-level reference source starts on the virtual bus", sourceStarted)) break;
        if (!check("reference source completes normally through restarted saved chain", wait([&] { return !view.inputTest.active(); }, 7000)
            && view.inputTestObserved.finished && !view.inputTestObserved.cancelled
            && view.inputTestObserved.exitCodeValid && !view.inputTestObserved.exitCode)) break;
        const double expected = .001 * std::pow(10., -36. / 20.);
        wait([&] { return bool(view.observed.routeStatus["renderPeakObserved"]); }, 2000);
        const double peak = double(view.observed.routeStatus["renderSamplePeak"]);
        report->setProperty("renderSamplePeak", peak); report->setProperty("expectedPeak", expected);
        if (!check("actual rendered sample peak reflects saved Trim plus unchanged master", bool(view.observed.routeStatus["renderPeakValid"])
            && std::isfinite(peak) && peak > expected * .94 && peak < expected * 1.06
            && juce::int64(view.observed.routeStatus["captureSignalFrames"]) > 0)) break;
    } while (false);
    view.requestClose();
    const bool cleaned = wait([&] { return view.canClose(); }, 20000);
    const auto exited = [](HANDLE process) { return !process || WaitForSingleObject(process, 0) == WAIT_OBJECT_0; };
    const bool handlesExited = exited(oldWorker.value) && exited(child.value) && exited(restartedWorker.value);
    report->setProperty("retainedOwnedHandlesExited", handlesExited);
    check("all owned audio and authoring processes naturally clean up", handlesExited && cleaned && !view.ownsRoute() && !view.ownsAuthoring()
        && !view.observed.forced && !view.authored.forced);
    report->setProperty("finalRouteOutcome", view.observed.routeStatus.clone());
    report->setProperty("canClose", view.canClose()); report->setProperty("cases", cases);
    report->setProperty("passed", okay && cleaned);
    return result;
}
}
