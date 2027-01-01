#include "SessionAuthoring.h"
#include "StarterEffects.h"
#include "ListeningControlSearch.h"
#include "NativeAuthoringHost.h"
#include "NativeCabinetPaintProfile.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <utility>

namespace aura
{
class SessionAuthoring::Window final : public juce::DocumentWindow
{
public:
    Window(SessionAuthoring& owner, RackView& view) : DocumentWindow(juce::String::fromUTF8("YourRack · 预设编辑器"), juce::Colour(0xff101315), closeButton), author(owner)
    {
        setUsingNativeTitleBar(true); setContentNonOwned(&view, true);
        setResizable(true, false); setResizeLimits(1040, 720, 2560, 1600);
        centreWithSize(1440, 940); setVisible(true);
    }
    void closeButtonPressed() override { if (author.rack) author.rack->requestAuthoringExit(); }
private:
    SessionAuthoring& author;
};
SessionAuthoring::SessionAuthoring() = default;
SessionAuthoring::~SessionAuthoring()
{
    if (nativePaintProfile) nativePaintProfile->finish("session-destroyed");
    nativePaintProfile.reset(); window.reset(); rack.reset();
}
bool SessionAuthoring::fail(const juce::String& reason)
{
    code = 3; done = true;
    status.publish("faulted", code, reason, false);
    return false;
}
bool SessionAuthoring::start(const juce::File& config, const juce::File& freshStatus, const juce::File& executable)
{
    if (started) return false;
    started = true;
    if (status.open(freshStatus).isNotEmpty()) { code = 3; done = true; return false; }
    if (!config.existsAsFile() || config.getSize() <= 0 || config.getSize() >= 65536 || config == freshStatus || config == executable)
        return fail("Invalid authoring configuration file.");
    const auto root = juce::JSON::parse(config);
    if (!root.isObject() || !root["schema"].isInt() || int(root["schema"]) != 1
        || !root["session"].isString() || !root["snapshot"].isString()) return fail("Invalid authoring configuration.");
    const auto initialChannel = root["initialMixerChannel"];
    if (root.hasProperty("initialMixerChannel") && (!initialChannel.isString()
        || initialChannel.toString().isEmpty() || initialChannel.toString().length() > 128
        || !root.hasProperty("embeddedHost") || root["liveDraft"] != juce::var(true)))
        return fail("Invalid initial mixer channel.");
    const auto initialSearch = root["initialInsertSearch"];
    // A filter can only prefill an explicitly requested library. Queries
    // outside that flow must still name a known listening direction.
    const bool savedLibrary = root["firstListeningChoice"] == juce::var("library");
    const bool openingLibrary = savedLibrary || root["initialFullLibrary"] == juce::var(true);
    if (root.hasProperty("initialInsertSearch") && (!initialSearch.isString()
        || (openingLibrary ? !validEffectFilter(initialSearch.toString()) : !listeningRequest(initialSearch.toString()))
        || !root.hasProperty("embeddedHost") || (!savedLibrary && root["liveDraft"] != juce::var(true))
        || root.hasProperty("initialStarterEffect") || root.hasProperty("initialParallelEffect")
        || root.hasProperty("initialParallelMove") || root.hasProperty("initialReplacementEffect")
        || root.hasProperty("initialSavedBuiltin") || root.hasProperty("initialOfflineRepair")))
        return fail("Invalid initial effect search.");
    const auto fullLibrary = root["initialFullLibrary"];
    if (root.hasProperty("initialFullLibrary") && (!fullLibrary.isBool() || !bool(fullLibrary)
        || initialChannel != juce::var("OUTPUT")
        || root.hasProperty("initialStarterEffect") || root.hasProperty("initialParallelEffect")
        || root.hasProperty("initialParallelMove") || root.hasProperty("initialReplacementEffect")))
        return fail("Invalid initial library request.");
    const auto initialStarter = root["initialStarterEffect"];
    if (root.hasProperty("initialStarterEffect") && (!initialStarter.isString()
        || root.hasProperty("initialMixerChannel") || !root.hasProperty("embeddedHost") || root["liveDraft"] != juce::var(true)
        || !listeningInsert(initialStarter.toString())))
        return fail("Invalid initial starter effect.");
    const bool initialParallelEffect = root["initialParallelEffect"] == juce::var(true);
    if (root.hasProperty("initialParallelEffect") && (!root["initialParallelEffect"].isBool() || !initialParallelEffect
        || root.hasProperty("initialStarterEffect") || !root.hasProperty("embeddedHost") || root["liveDraft"] != juce::var(true)))
        return fail("Invalid initial parallel effect request.");
    const auto parallelMove = root["initialParallelMove"];
    if (root.hasProperty("initialParallelMove") && (!parallelMove.isString() || parallelMove.toString().isEmpty()
        || parallelMove.toString().length() > 128 || parallelMove.toString().containsChar(0)
        || root.hasProperty("initialStarterEffect") || root.hasProperty("initialParallelEffect")
        || !root.hasProperty("embeddedHost") || root["liveDraft"] != juce::var(true)))
        return fail("Invalid initial parallel move request.");
    const auto replacement = root["initialReplacementEffect"];
    if (root.hasProperty("initialReplacementEffect") && (!replacement.isString() || replacement.toString().isEmpty()
        || replacement.toString().length() > 128 || replacement.toString().containsChar(0)
        || root.hasProperty("initialStarterEffect") || root.hasProperty("initialParallelEffect") || root.hasProperty("initialParallelMove")
        || !root.hasProperty("embeddedHost") || root["liveDraft"] != juce::var(true)))
        return fail("Invalid initial replacement request.");
    const auto path = root["snapshot"].toString(), source = root["session"].toString();
    const auto offlineRepair = root["initialOfflineRepair"];
    if (root.hasProperty("initialOfflineRepair") && (!offlineRepair.isBool() || !bool(offlineRepair) || source.isEmpty()
        || !root.hasProperty("embeddedHost") || root["liveDraft"] == juce::var(true) || root.hasProperty("initialSavedBuiltin")))
        return fail("Invalid offline repair request.");
    const auto initialSavedBuiltin = root["initialSavedBuiltin"];
    if (root.hasProperty("initialSavedBuiltin") && (!initialSavedBuiltin.isString() || source.isEmpty()
        || !root.hasProperty("embeddedHost") || root["liveDraft"] == juce::var(true)
        || !PluginLibrary::findBuiltin(initialSavedBuiltin.toString())))
        return fail("Invalid saved effect request.");
    const auto savedInstance = root["initialSavedInstance"].toString();
    if (root.hasProperty("initialSavedInstance") && (!root["initialSavedInstance"].isString() || savedInstance.isEmpty()
        || savedInstance.length() > 96 || savedInstance.containsChar(0) || source.isEmpty() || !root.hasProperty("embeddedHost")
        || root.hasProperty("initialSavedBuiltin") || root.hasProperty("liveDraft") || root.hasProperty("initialOfflineRepair")))
        return fail("Invalid saved insert target.");
    const auto locateOnly = root["locateSavedOnly"];
    if (root.hasProperty("locateSavedOnly") && (!locateOnly.isBool() || !bool(locateOnly) || savedInstance.isEmpty()
        || root.hasProperty("initialVoicing"))) return fail("Invalid saved insert location.");
    ListeningControlMatch::Option voicing;
    if (root.hasProperty("initialVoicing"))
    {
        const auto token = root["initialVoicing"];
        if (!token.isString() || !root.hasProperty("embeddedHost") || source.isEmpty()
            || root.hasProperty("liveDraft") || root.hasProperty("initialOfflineRepair")
            || (root.hasProperty("initialSavedBuiltin") && initialSavedBuiltin.toString() != "intuitive-voicing")
            || root.hasProperty("initialMixerChannel"))
            return fail("Invalid draft voicing request.");
        voicing = draftListeningTarget(token.toString());
        if (voicing.id.isEmpty()) return fail("Unknown draft voicing destination.");
    }
    const bool focused = root["focusedPanel"] == juce::var(true);
    if (root.hasProperty("focusedPanel") && (!root["focusedPanel"].isBool() || !focused
        || !root.hasProperty("embeddedHost"))) return fail("Invalid effect panel presentation.");
    const auto listeningChoice = root["firstListeningChoice"].toString();
    // The new voicing may be addressed only after a validated predecessor.
    // The rack verifies the loaded stereo path before inserting it.
    const bool appendFader = listeningChoice == "intuitive-voicing" && root.hasProperty("afterListeningInsert")
        && voicing.id.isNotEmpty();
    if (root.hasProperty("firstListeningChoice") && (!root["firstListeningChoice"].isString()
        || !focused || source.isEmpty() || root.hasProperty("liveDraft") || (root.hasProperty("initialVoicing") && !appendFader)
        || root.hasProperty("initialOfflineRepair") || root.hasProperty("initialSavedInstance")
        || root.hasProperty("initialSavedBuiltin") || (listeningChoice != "library" && !listeningInsert(listeningChoice))))
        return fail("Invalid first listening choice.");
    const auto predecessor = root["afterListeningInsert"].toString();
    if (root.hasProperty("afterListeningInsert") && (!root["afterListeningInsert"].isString()
        || listeningChoice.isEmpty() || predecessor.isEmpty() || predecessor.length() > 96
        || predecessor.containsChar(0) || root.hasProperty("initialMixerChannel")))
        return fail("Invalid listening insertion point.");
    auto absolute = [](const juce::String& value)
    { return !value.isEmpty() && value.length() < 32768 && !value.containsChar(0) && juce::File::isAbsolutePath(value); };
    if (!absolute(path) || (!source.isEmpty() && !absolute(source))) return fail("Authoring paths must be absolute.");
    const juce::File output(path), input(source.isEmpty() ? juce::File() : juce::File(source));
    if (output == config || output == freshStatus || output == executable || (!source.isEmpty() && output == input)
        || (!source.isEmpty() && (input == config || input == freshStatus || input == executable))) return fail("Authoring paths collide.");
    auto error = snapshot.reserve(output);
    if (error.isNotEmpty()) return fail(error);
    // No nested app timer yet: parent startup deadline contains plugin loading.
    rack = std::make_unique<RackView>(true);
    if (!source.isEmpty() && (error = rack->openAuthoringSession(input)).isNotEmpty()) return fail(error);
    rack->onAuthoringFinish = [this](bool save, const juce::String& starter)
    {
        if (done || request != Request::none) return;
        request = save ? (rack->saveAsPresetRequested ? Request::savePreset : Request::save) : Request::cancel;
        if (request == Request::save && rack->liveAuthoringDraft && !parkedApplyPending)
        {
            appliedStarter = starter;
            appliedRevision = rack->graphRevision;
        }
    };
    if (root.hasProperty("embeddedHost"))
    {
        // Mount the surface with its final presentation. Attachment also
        // sets the rack layout and the primary save action for the first frame.
        rack->focusedPanel = focused;
        rack->liveAuthoringDraft = root["liveDraft"].isBool() && bool(root["liveDraft"]);
        if (!attachSurface(root["embeddedHost"])) return fail("Embedded cabinet host identity or DPI mismatch.");
        rack->firstListeningChoice = listeningChoice;
        if (savedLibrary) rack->initialInsertSearch = initialSearch.toString();
        rack->afterListeningInsert = predecessor;
        rack->initialSavedBuiltin = initialSavedBuiltin.toString();
        rack->initialSavedInstance = savedInstance;
        rack->initialLocateOnly = bool(locateOnly);
        rack->initialVoicingControl = voicing.id;
        rack->initialVoicingPhrase = voicing.request;
        rack->initialOfflineRepair = offlineRepair == juce::var(true);
        if (listeningChoice == "library" || rack->initialSavedBuiltin.isNotEmpty()
            || (savedInstance.isNotEmpty() && !rack->initialLocateOnly))
        {
            juce::String captureError;
            if (!rack->captureUndoState(savedEffectBaseline, captureError)) savedEffectBaseline.clear();
            rack->onReturnToSystem = [this]
            {
                if (!postWorkspaceRequest(1)) return false;
                checkUnchangedWhenParked = savedEffectBaseline.isNotEmpty();
                return true;
            };
        }
        if (rack->liveAuthoringDraft)
        {
            rack->initialMixerChannel = initialChannel.toString();
            rack->initialInsertSearch = initialSearch.toString();
            rack->initialFullLibrary = fullLibrary == juce::var(true);
            rack->initialStarterEffect = initialStarter.toString();
            rack->initialParallelEffect = initialParallelEffect;
            rack->initialParallelMove = parallelMove.toString();
            rack->initialReplacementEffect = replacement.toString();
            const bool starter = rack->initialStarterEffect.isNotEmpty();
            rack->save.setButtonText(juce::String::fromUTF8(starter ? "应用并试听" : "应用修改"));
            rack->notice = starter ? juce::String::fromUTF8("应用前仍播放原机架。")
                : rack->draftActionHint() + juce::String::fromUTF8("「存为预设」留待以后使用。");
            rack->save.setTooltip(juce::String::fromUTF8(starter ? "接通新效果。应用后可边听边调。快捷键 Ctrl+S。"
                : "更新当前机架。播放中切换时可能短暂静音或跳过片段。快捷键 Ctrl+S。"));
            rack->resized();
        }
    }
    else
    {
        if (source.isEmpty()) rack->showAuthoringNodes(false);
        window = std::make_unique<Window>(*this, *rack);
    }
    if (!status.publish("editing")) return fail("Authoring status publication failed.");
    nativePaintProfile = NativeCabinetPaintProfile::fromEnvironment(*rack);
    published = GetTickCount64(); return true;
}
bool SessionAuthoring::attachSurface(const juce::var& description)
{
    uint64_t value = 0;
    if (!description.isObject() || !nativeUnsigned(description["hwnd"], value) || value > UINTPTR_MAX
        || !nativeUnsigned(description["ownerCreated"], hostCreated)
        || (!description["ownerPid"].isInt() && !description["ownerPid"].isInt64())
        || static_cast<juce::int64>(description["ownerPid"]) <= 0
        || static_cast<juce::int64>(description["ownerPid"]) > MAXDWORD
        || !description["nonce"].isString() || description["nonce"].toString().length() != 32) return false;
    host = reinterpret_cast<HWND>(static_cast<uintptr_t>(value));
    hostPid = static_cast<DWORD>(static_cast<juce::int64>(description["ownerPid"])); hostNonce = description["nonce"].toString();
    if (!IsWindow(host) || !AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(host), GetThreadDpiAwarenessContext())) return false;
    DWORD pid = 0; GetWindowThreadProcessId(host, &pid);
    HANDLE owner = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, hostPid);
    const bool valid = owner && pid == hostPid && WaitForSingleObject(owner, 0) == WAIT_TIMEOUT
        && nativeProcessCreation(owner) == hostCreated;
    if (owner) CloseHandle(owner);
    if (!valid) return false;
    rack->setWantsKeyboardFocus(true); rack->addKeyListener(this);
    rack->setVisible(false); rack->addToDesktop(0, host);
    auto* peer = rack->getPeer();
    const auto child = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
    if (!child || GetParent(child) != host || !(GetWindowLongPtrW(child, GWL_STYLE) & WS_CHILD)
        || !AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(child), GetWindowDpiAwarenessContext(host))
        || !resizeSurface()) return false;
    auto* surface = new juce::DynamicObject();
    surface->setProperty("hwnd", juce::String(uint64_t(reinterpret_cast<uintptr_t>(child))));
    surface->setProperty("nonce", hostNonce); status.setSurface(juce::var(surface));
    rack->setWorkspaceNavigationExternal(true);
    rack->setVisible(true); return true; // Hidden until the parent accepts and reveals its slot.
}
bool SessionAuthoring::resizeSurface()
{
    if (!host || !rack || !rack->getPeer()) return false;
    DWORD pid = 0; GetWindowThreadProcessId(host, &pid);
    return IsWindow(host) && pid == hostPid
        && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(host), GetThreadDpiAwarenessContext())
        && fitEmbeddedPeer(*rack, host);
}
bool SessionAuthoring::keyPressed(const juce::KeyPress& key, juce::Component*)
{
    if (host && key.getKeyCode() == juce::KeyPress::F6Key)
        return SetPropW(host, ("AuraCabinetReturn-" + hostNonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(1))) != FALSE;
    const auto page = key.getKeyCode() - '0';
    if (!host || !rack || done || finishing || request != Request::none || rack->authoringBusy()
        || key.getModifiers().getRawFlags() != juce::ModifierKeys::commandModifier || page < 1 || page > 3) return false;
    auto* peer = rack->getPeer();
    const auto surface = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
    // A vendor may leave a shortcut unconsumed. Its JUCE content and native
    // child windows still own their keyboard contract, including Generic UI.
    if (auto* foreign = rack->foreignEditorContent())
    {
        auto* focus = juce::Component::getCurrentlyFocusedComponent();
        const auto nativeFocus = GetFocus();
        if ((focus && (focus == foreign || foreign->isParentOf(focus)))
            || (surface && nativeFocus && nativeFocus != surface && IsChild(surface, nativeFocus))) return false;
    }
    return postWorkspaceRequest(page);
}
bool SessionAuthoring::postWorkspaceRequest(int page) const
{
    if (done || finishing || request != Request::none || !boundHostCurrent()
        || !IsWindowVisible(host) || rack->authoringBusy()) return false;
    // View intent only: the parent's existing navigation transaction parks
    // the draft or switches its view, without a save/cancel side effect.
    return SetPropW(host, ("AuraCabinetNavigate-" + hostNonce).toWideCharPointer(),
        reinterpret_cast<HANDLE>(uintptr_t(page))) != FALSE;
}
void SessionAuthoring::requestCancel()
{
    // Before finalization begins close cancels pending save. Once saving has
    // committed, close waits for that export/teardown; it does not revoke it.
    if (!done && !finishing)
    {
        parkedApplyPending = checkUnchangedWhenParked = false;
        request = Request::cancel;
    }
}
bool SessionAuthoring::boundHostCurrent() const
{
    if (!host || !rack) return false;
    DWORD pid = 0;
    auto* peer = rack->getPeer();
    const auto surface = peer ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
    HANDLE owner = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, hostPid);
    const bool current = owner && IsWindow(host) && GetWindowThreadProcessId(host, &pid) && pid == hostPid
        && WaitForSingleObject(owner, 0) == WAIT_TIMEOUT && nativeProcessCreation(owner) == hostCreated
        && GetPropW(host, ("AuraCabinetHost-" + hostNonce).toWideCharPointer())
        && surface && IsWindow(surface) && GetParent(surface) == host
        && (GetWindowLongPtrW(surface, GWL_STYLE) & WS_CHILD)
        && AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(surface), GetWindowDpiAwarenessContext(host));
    if (owner) CloseHandle(owner);
    return current;
}
bool SessionAuthoring::parkedSaveNeedsVisibleEditor() const
{
    if (rack->hasUnappliedCurveDraft()) return true;
    const auto* excluded = rack->foreignEditorContent();
    // Slider text is committed by ordinary Save and can make a curve dirty.
    // Pending Label editors cover those opt-in controls and native name edits;
    // a permanent search TextEditor is not an unsubmitted Label edit.
    const auto pending = [&](auto&& self, const juce::Component& component) -> bool
    {
        if (&component == excluded) return false;
        if (const auto* label = dynamic_cast<const juce::Label*>(&component); label && label->isBeingEdited()) return true;
        for (auto* child : component.getChildren()) if (self(self, *child)) return true;
        return false;
    };
    return pending(pending, *rack);
}
void SessionAuthoring::replyParkedApply(bool needsVisibleSave)
{
    if (!parkedApplyPending) return;
    parkedApplyPending = false;
    if (done || finishing || request == Request::cancel) return;
    // A consumed rejection must not strand System Apply if this peer was
    // temporarily unbound. This response grants no Save authority: only write
    // to the original nonce-marked owner slot, and the parent rechecks the full
    // process/creation/surface binding before revealing anything.
    DWORD owner = 0;
    if (!host || !IsWindow(host) || !GetWindowThreadProcessId(host, &owner) || owner != hostPid
        || GetPropW(host, ("AuraCabinetHost-" + hostNonce).toWideCharPointer()) != reinterpret_cast<HANDLE>(uintptr_t(1))
        || (needsVisibleSave && !boundHostCurrent())) return;
    const auto result = needsVisibleSave ? NativeAuthoringHost::ParkedApplyResult::needsVisibleSave
                                       : NativeAuthoringHost::ParkedApplyResult::needsEditor;
    SetPropW(host, ("AuraCabinetParkedApplyResult-" + hostNonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(result)));
}
bool SessionAuthoring::service()
{
    if (servicing) return false;
    struct Guard { bool& value; explicit Guard(bool& v) : value(v) { value = true; } ~Guard() { value = false; } } guard(servicing);
    if (done) return true;
    if (status.stopRequested()) requestCancel();
    // Drain even when Stop/cancel/finishing wins. A rejected click must never
    // remain queued and save a later edit after its original guard clears.
    const auto saveProperty = "AuraCabinetUserSave-" + hostNonce;
    const auto userSave = host ? reinterpret_cast<uintptr_t>(RemovePropW(host, saveProperty.toWideCharPointer())) : uintptr_t(0);
    const auto parkedProperty = "AuraCabinetParkedApply-" + hostNonce;
    const auto parked = host ? reinterpret_cast<uintptr_t>(RemovePropW(host, parkedProperty.toWideCharPointer())) : uintptr_t(0);
    if (parked == 1 && request != Request::none && !finishing && request != Request::cancel)
    { parkedApplyPending = true; replyParkedApply(); }
    bool receivedView = false;
    if (host && request == Request::none && !finishing)
    {
        const auto property = "AuraCabinetView-" + hostNonce;
        const auto exitProperty = "AuraCabinetUserExit-" + hostNonce;
        // Home can park an untouched saved effect just like its old Back
        // command. Never finish for visibility alone (settings, a hidden
        // window, pending numeric text or a local curve must survive).
        if (RemovePropW(host, ("AuraCabinetHome-" + hostNonce).toWideCharPointer())
            && !IsWindowVisible(host) && rack->focusedPanel && !rack->liveAuthoringDraft
            && rack->onReturnToSystem && !rack->machineEditorId.isEmpty()
            && !rack->foreignEditorContent() && savedEffectBaseline.isNotEmpty() && boundHostCurrent())
            checkUnchangedWhenParked = true;
        if (userSave || parked || GetPropW(host, property.toWideCharPointer()) || GetPropW(host, exitProperty.toWideCharPointer()))
        {
            checkUnchangedWhenParked = false;
            // Accept user intent only from the original live host and this
            // child's still-bound peer, including process creation and DPI.
            const bool current = boundHostCurrent();
            if (current)
            {
                const bool exiting = RemovePropW(host, exitProperty.toWideCharPointer()) != nullptr;
                if (exiting) rack->requestAuthoringExit();
                const auto desired = reinterpret_cast<uintptr_t>(RemovePropW(host, property.toWideCharPointer()));
                const auto mode = desired & 3u, token = desired >> 2;
                if (token && mode != 0)
                {
                    rack->requestNodesOrMixer(mode != 1, uint64_t(token), mode == 3 && IsWindowVisible(host));
                    receivedView = !exiting && !userSave && !parked;
                }
                if (parked == 1)
                {
                    parkedApplyPending = true;
                    if (userSave || exiting || desired || IsWindowVisible(host) || rack->workspaceRequestPending)
                    {
                        rack->notice = juce::String::fromUTF8("尚未保存；请完成当前页面操作后，再保存并返回。机柜已保留。");
                        rack->repaint(); replyParkedApply();
                    }
                    else if (rack->authoringBusy())
                    { rack->saveSession(); replyParkedApply(); } // Original busy notice, without committing text or opening consent.
                    else if (parkedSaveNeedsVisibleEditor()) replyParkedApply(true);
                    else
                    {
                        rack->saveSession();
                        if (request != Request::save && request != Request::savePreset) replyParkedApply();
                    }
                }
                else if (!parked && userSave == 1 && !exiting && !desired && IsWindowVisible(host) && !rack->workspaceRequestPending)
                    rack->saveSession(); // Ordinary number/name/curve/plugin validation, never a terminal shortcut.
                else if (!parked && userSave == 1 && !exiting)
                {
                    rack->notice = juce::String::fromUTF8("尚未保存；请完成当前页面操作后，再保存并返回。机柜已保留。");
                    rack->repaint();
                }
            }
            else if (parked == 1)
            { parkedApplyPending = true; replyParkedApply(); }
        }
    }
    if (host && rack->authoringSurfaceCanResize())
    {
        if (!resizeSurface()) requestCancel();
        else if (!rack->authoringBusy() && RemovePropW(host, ("AuraCabinetEnter-" + hostNonce).toWideCharPointer())
            && GetForegroundWindow() == GetAncestor(host, GA_ROOT)) rack->grabKeyboardFocus();
    }
    // Apply a ready page change after sizing the slot, in time for this
    // reply. The rack's own timer retries edits blocked by a modal or import.
    if (receivedView && request == Request::none && !finishing && rack->workspaceRequestPending
        && !rack->authoringBusy() && IsWindowVisible(host) && boundHostCurrent())
        rack->serviceWorkspaceRequest();
    if (host && request == Request::none && !finishing
        && GetPropW(host, ("AuraCabinetHost-" + hostNonce).toWideCharPointer()))
    {
        SetPropW(host, ("AuraCabinetActualView-" + hostNonce).toWideCharPointer(),
            reinterpret_cast<HANDLE>(uintptr_t(rack->authoringMixerView() ? 2 : 1)));
        if (const auto result = rack->workspaceRequestResult())
            SetPropW(host, ("AuraCabinetViewResult-" + hostNonce).toWideCharPointer(), reinterpret_cast<HANDLE>(uintptr_t(result)));
    }
    // Check the parked editor after focus leaves it, including text and curves
    // that are still local to the editor. A fresh view or Save takes precedence.
    if (checkUnchangedWhenParked && request == Request::none && boundHostCurrent()
        && !IsWindowVisible(host) && !rack->workspaceRequestPending && !rack->authoringBusy())
    {
        checkUnchangedWhenParked = false;
        if (!parkedSaveNeedsVisibleEditor())
        {
            RackView::Activity activity(*rack);
            juce::String current, error;
            if (rack->captureUndoState(current, error) && current == savedEffectBaseline
                && request == Request::none && !IsWindowVisible(host)) request = Request::returnUnchanged;
        }
    }
    if (request != Request::none)
    {
        const bool presetOnly = request == Request::savePreset;
        const bool saving = presetOnly || request == Request::save;
        if (request == Request::cancel) rack->dismissPassivePickerForCancel();
        // A plugin's editor/create/state callback may pump nested messages.
        // Never destroy or serialize its owner until that outer call returned.
        if (rack->authoringBusy())
        {
            rack->notice = saving ? "Waiting for plugin activity before saving..." : "Waiting for plugin activity before cancelling...";
        }
        else
        {
            // Consume the gesture even on failure. A later Save or a parked
            // draft must never inherit a previous request to open an editor.
            const auto starter = std::exchange(appliedStarter, juce::String{});
            if (saving && rack->hasUnappliedCurveDraft())
            {
                request = Request::none;
                rack->notice = juce::String::fromUTF8("未保存：曲线草稿尚未应用，请应用或明确放弃。");
                replyParkedApply();
                return false;
            }
            finishing = true;
            if (!status.publish("saving", 0, saving ? "saving-session" : "cancelling-session")) return fail("Authoring status publication failed."), true;
            juce::String error;
            if (saving)
            {
                const auto state = rack->captureAuthoringSnapshot(error);
                if (error.isEmpty()) error = snapshot.writeForRetry(state);
                if (error.isNotEmpty())
                {
                    // The original draft and reserved file still belong to
                    // this service. A failed save is not an editing exit.
                    request = Request::none; finishing = false;
                    rack->notice = juce::String::fromUTF8("保存未完成，机柜和修改已保留，可继续编辑或再次保存。 ") + error;
                    rack->repaint();
                    if (!status.publish("editing", 0, "session-save-failed")) return fail("Authoring status publication failed."), true;
                    replyParkedApply();
                    published = GetTickCount64(); return false;
                }
                const bool follow = !presetOnly && !parkedApplyPending && starter.isNotEmpty()
                    && rack->liveAuthoringDraft && appliedRevision == rack->graphRevision;
                rack->commitAuthoringSnapshot();
                if (follow) status.setAppliedStarter(starter);
            }
            else rack->finishAuthoring(error, false);
            parkedApplyPending = false;
            // Destroy processors/editors before terminal status; any hostile
            // teardown remains bounded by the parent's exact owned job.
            if (nativePaintProfile) nativePaintProfile->finish("authoring-finalizing");
            nativePaintProfile.reset();
            window.reset(); rack.reset();
            if (error.isNotEmpty()) return fail(error), true;
            const auto reason = presetOnly ? "preset-saved" : saving ? "session-saved"
                : request == Request::returnUnchanged ? "session-unchanged" : "session-cancelled";
            if (!status.publish("stopped", 0, reason, saving))
                return fail("Authoring terminal publication failed."), true;
            done = true; return true;
        }
    }
    if (GetTickCount64() - published >= 250)
    {
        if (!status.publish("editing")) return fail("Authoring heartbeat failed."), true;
        published = GetTickCount64();
    }
    return false;
}
}
