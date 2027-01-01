#pragma once
#include "PanelTooltip.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include "HifiLookAndFeel.h"
#include "DualPositionFace.h"
#include "SignalCabinet.h"
#include "RoutingMap.h"
#include "transport/WorkerControl.h"

namespace aura
{
class CabinetViewport final : public juce::Viewport
{
public:
    std::function<void()> onMove;
    void visibleAreaChanged(const juce::Rectangle<int>&) override { if (onMove) onMove(); }
};
class WorkerMixer final : public juce::Component
{
public:
    explicit WorkerMixer(std::function<bool(control::Command)> send);
    ~WorkerMixer() override;
    void setTopology(const topology::Snapshot&);
    void setQuickOutputAppend(bool available) { cabinet.setQuickOutputAppend(available); }
    static bool isStereoPassThrough(const topology::Snapshot&) noexcept;
    // Message-thread view state only; never saved with the audio session.
    struct ViewState
    {
        juce::Point<int> branches, master;
        std::array<juce::Point<int>, control::maxLanes + 1> inserts{};
        bool mixer = false, overview = false;
        juce::String selection;
        std::vector<std::pair<juce::String, juce::Point<int>>> positions;
        std::vector<juce::String> stripOrder;
        // Complete Node camera; integer branches remains the Mixer position
        // and a fallback for older callers that construct ViewState directly.
        SignalCabinet::ContextCameraState nodeCamera;
        bool nodeCameraCaptured = false;
    };
    // Overlay only GUI metadata in a private editing document; false leaves it untouched.
    static bool inheritPresentation(juce::var&, const ViewState&, const topology::Snapshot&);
    ViewState captureViewState() const;
    void restoreViewState(const ViewState&);
    // Presentation on the existing cabinet only; no control command or save.
    void setMixerView(bool mixer);
    bool isMixerView() const noexcept;
    void setStoppedSelection(const juce::String& title, const juce::String& inventory);
    void setWorkspaceNavigationExternal(bool external)
    { navigationExternal = external; cabinet.setWorkspaceNavigationExternal(external); resized(); repaint(); }
    void setComparisonInHost(bool enabled);
    void setListeningStack(bool value, bool tools = false)
    {
        tools &= value;
        if (listeningStackRequested == value && stackTools == tools) return;
        listeningStackRequested = value;
        stackTools = tools;
        resized(); repaint();
    }
    void setOutputReadout(const juce::String& device, const juce::String& format, const juce::String& detail);
    std::function<void()> onOutputSettings;
    enum class DraftAction { edit, serialEffect, parallelEffect, searchEffect, listenFirstEffect, browseLibrary };
    std::function<void(DraftAction, const juce::String& starterOrSearch)> onEditRouting;
    enum class InsertUndo { add, reorder, remove, parallel, parallelMove };
    void setInsertUndo(const juce::String& effect, bool enabled, InsertUndo kind, const juce::String& pendingLabel = {});
    std::function<void()> onInsertUndo;
    std::function<void(bool)> onFirstEffectMode;
    void selectFirstEffectDraft(bool draft) { preferFirstDraft = draft; refreshFirstEffectMode(); }
    std::function<void()> onViewLayoutChanged;
    int minimumContentHeight() const noexcept
    {
        if (!cabinet.isMixerView()) return 540;
        const int baseline = navigationExternal ? 468 : SignalCabinet::minimumMixerHeight;
        return juce::jmax(baseline, cabinet.minimumMixerContentHeight()) + (navigationExternal ? 72 : 195);
    }
    void update(const control::Snapshot&, bool available, size_t pending, const juce::String& error, bool editStopped = false);
    // Message-thread meter delivery only. Caller retains the exact current
    // worker/creation identity check: Snapshot itself carries no worker ID.
    // Requires a normal update after setTopology; never consumes control state.
    void updateSignalMeters(const control::Snapshot&, bool available);
    void paint(juce::Graphics&) override;
    void paintOverChildren(juce::Graphics&) override;
    void resized() override;
    juce::String screenshot(const juce::File&);
    static juce::var offlineMachineChecks(const juce::File&);
    static juce::var usabilityChecks(const juce::File&);
    static juce::var cameraNavigationChecks(const juce::File&);
    static juce::var embeddedToolChecks(const juce::File&);
    // Compatibility for older offscreen callers; topology and controls now share one cabinet.
    void showRoutingMap(bool) {}
    static juce::String routingStatus(const control::Snapshot&, uint32_t lane, bool available);
private:
    struct ChromePlate
    {
        juce::Image image;
        juce::Rectangle<int> bounds;
        float scale = 0.f;
        hifi::Skin skin = hifi::Skin::analog;
        int backend = 0;
    };
    std::array<ChromePlate, 4> chrome;
    void paintEmbeddedFrame(juce::Graphics&, bool reuse = true);
    bool topologyMatches() const;
    void refreshCabinet();
    void presentSignalMeters(const control::Snapshot&, bool matches);
    void endpointCommand(const juce::String&, control::Op, double);
    std::function<bool(control::Command)> submit;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    SignalCabinet cabinet;
    juce::Label status;
    struct DelayReadout final : juce::TextButton
    {
        void paintButton(juce::Graphics&, bool, bool) override;
    } delayDetails;
    struct OutputReadout final : juce::TextButton
    {
        juce::String device, format;
        void paintButton(juce::Graphics&, bool, bool) override;
    } outputReadout;
    void layoutReadouts();
    bool stoppedEditHeader() const noexcept { return navigationExternal && lastEditStopped && !connected && !comparisonInHost; }
    bool showSavedSelection() const noexcept { return stoppedEditHeader() && wiring.endpoints.empty(); }
    void paintStoppedSelection(juce::Graphics&);
    juce::String stoppedTitle, stoppedInventory;
    juce::String fullStatus;
    juce::ToggleButton protection{juce::String::fromUTF8("输出保护")};
    juce::TextButton reference{juce::String::fromUTF8("处理声音 / PROCESSED")};
    juce::TextButton editRouting{juce::String::fromUTF8("编辑接线")};
    // Keep two independently enabled, accessible contacts. Only the
    // non-interactive bed travels between them.
    struct FirstModeBed final : juce::Component
    {
        FirstModeBed() { setInterceptsMouseClicks(false, false); }
        void select(bool edit, bool ready)
        {
            if (draft == edit && isEnabled() == ready) return;
            draft = edit;
            setEnabled(ready);
            repaint();
        }
        void paint(juce::Graphics& g) override
        {
            const auto pose = hifi::controlPose(*this, false, false, draft ? 1.f : 0.f);
            hifi::dualPositionFace(g, getLocalBounds().toFloat(), draft, isEnabled(), pose);
        }
        bool draft = false;
    } firstModeBed;
    struct FirstModeKey final : juce::TextButton
    {
        using juce::TextButton::TextButton;
        std::function<void(bool)> selectSide;
        bool keyPressed(const juce::KeyPress& key) override
        {
            const auto left = key == juce::KeyPress::leftKey || key == juce::KeyPress::homeKey;
            const auto right = key == juce::KeyPress::rightKey || key == juce::KeyPress::endKey;
            if (!(left || right) || key.getModifiers().isAnyModifierKeyDown() || !selectSide || !isEnabled())
                return juce::TextButton::keyPressed(key);
            selectSide(right);
            return true;
        }
        void paintButton(juce::Graphics& g, bool over, bool down) override
        {
            const bool focus = hasKeyboardFocus(false) && isEnabled();
            const auto pose = hifi::controlPose(*this, over || focus, down);
            const auto colour = !isEnabled() ? hifi::muted.withAlpha(.65f) : getToggleState() ? hifi::ink
                              : hifi::muted.interpolatedWith(hifi::ink, .85f * pose.light);
            const auto face = getLocalBounds().translated(0, juce::roundToInt(pose.press) - 1);
            hifi::glowText(g, getButtonText(), face, juce::Font(juce::FontOptions(14.f)),
                           colour, juce::Justification::centred);
            if (!focus) return;
            g.setColour(hifi::accent);
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(.75f), 6.f, 1.5f);
        }
    } listenFirst{juce::String::fromUTF8("添加并试听")}, editFirst{juce::String::fromUTF8("先编辑再应用")};
    void placeFirstMode(juce::Rectangle<int>);
    bool preferFirstDraft = false;
    void refreshFirstEffectMode();
    juce::TextButton undoInsert{juce::String::fromUTF8("撤销添加")};
    juce::TextButton matchMeasure{juce::String::fromUTF8("测量")}, matchApply{juce::String::fromUTF8("应用匹配")}, matchReset{juce::String::fromUTF8("清除匹配")};
    juce::TextButton matchTools{juce::String::fromUTF8("响度匹配  ▾")};
    bool matchControlsOpen = false, navigationExternal = false, comparisonInHost = false;
    bool listeningStackRequested = false, singleHeader = false, stackTools = false;
    juce::String shortStatus;
    juce::String matchStatus;
    control::Snapshot observed{};
    topology::Snapshot wiring;
    uint32_t outputLaneMask = 0;
    bool connected = false, refreshing = false;
    uint64_t signalMeterRevision = 0;
    bool signalTopologyReady = false;
    bool presentationReady = false, lastEditStopped = false;
    size_t lastPending = 0;
    juce::String lastPresentationError;
    uint64_t cabinetRefreshes = 0; // Local diagnostic: actual projection/layout work.

};
class WorkerMixerWindow final : public juce::DocumentWindow
{
public:
    explicit WorkerMixerWindow(std::function<bool(control::Command)> send)
        : DocumentWindow(juce::String::fromUTF8("YourRack · 独立 DSP 混音"), juce::Colour(0xff101315), closeButton)
    {
        setUsingNativeTitleBar(true); setContentOwned(new WorkerMixer(std::move(send)), true);
        setResizable(true, false); setResizeLimits(1040, 720, 2200, 1400); centreWithSize(1320, 900);
    }
    WorkerMixer& view() const { return *static_cast<WorkerMixer*>(getContentComponent()); }
    void closeButtonPressed() override { setVisible(false); }
};
}
