#pragma once
#include "RackView.h"
#include "transport/AuthoringStatus.h"
#include "transport/SessionSnapshot.h"

namespace aura
{
class NativeCabinetPaintProfile;
// Entirely message-thread owned in a child process. Does not open audio devices.
class SessionAuthoring final : private juce::KeyListener
{
public:
    SessionAuthoring();
    ~SessionAuthoring();
    bool start(const juce::File& config, const juce::File& freshStatus, const juce::File& executable);
    bool service();
    void requestCancel();
    bool terminal() const noexcept { return done; }
    int exitCode() const noexcept { return code; }
private:
    class Window;
    bool fail(const juce::String&);
    bool attachSurface(const juce::var&);
    bool resizeSurface();
    bool keyPressed(const juce::KeyPress&, juce::Component*) override;
    bool boundHostCurrent() const;
    bool postWorkspaceRequest(int page) const;
    bool parkedSaveNeedsVisibleEditor() const;
    void replyParkedApply(bool needsVisibleSave = false);
    AuthoringStatus status;
    SessionSnapshot snapshot;
    std::unique_ptr<Window> window;
    std::unique_ptr<RackView> rack;
    std::unique_ptr<NativeCabinetPaintProfile> nativePaintProfile;
    enum class Request { none, save, savePreset, cancel, returnUnchanged };
    Request request = Request::none;
    juce::String appliedStarter;
    uint64_t appliedRevision = 0;
    bool servicing = false, done = false, started = false, finishing = false;
    bool parkedApplyPending = false;
    bool checkUnchangedWhenParked = false;
    juce::String savedEffectBaseline;
    int code = 0;
    uint64_t published = 0;
    HWND host = nullptr;
    DWORD hostPid = 0;
    uint64_t hostCreated = 0;
    juce::String hostNonce;
    friend struct SessionAuthoringTestAccess;
    friend struct AuthoringEmbedTestAccess;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SessionAuthoring)
};
juce::var runSessionAuthoringTests(const juce::File& executable, const juce::File& evidence);
juce::var runStoppedDraftApplyTests(const juce::File& executable, const juce::File& evidence);
}
