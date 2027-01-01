#pragma once
#include "PanelTooltip.h"
#include "AudioRecovery.h"
#include "audio/GraphicEqDesign.h"
#include "ControlLevelMeter.h"
#include "EditorFaceCache.h"
#include "ListeningFrontPanel.h"
#include "ListeningPanelSwitch.h"
#include "DeviceSetupDisplay.h"
#include "SettingsPlate.h"
#include "SettingsHardware.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <functional>
#include <array>
#include <optional>
#include <string_view>
#include "transport/RouteProcess.h"
#include "transport/DefaultOutputLease.h"
#include "transport/InputTestSignal.h"
#include "transport/EndpointCatalog.h"
#include "transport/InstalledIngress.h"
#include "transport/EndpointNotifications.h"
#include "transport/WorkerControlClient.h"
#include "transport/AsioOutput.h"
#include "WorkerMixer.h"
#include "SignalInspector.h"
#include "SourceSetup.h"
#include "SystemWiringPanel.h"
#include "HifiLookAndFeel.h"
#include "EffectOrderKeys.h"
#include "NativeAuthoringHost.h"
#include "MachineDrawer.h"
#include "PopupComboBox.h"
#include "DesktopTray.h"
#include "GlobalMuteHotkey.h"
#include "ProgrammeReadout.h"
#include "MonitorPeakDisplay.h"

namespace aura
{
class EqTextFilePreview;
class EqTextPastePanel;
// Computed once per prepared graph. A visible strip can contain inserts
// drawn from several storage lanes, and a lane can supply several strips.
struct ProgrammeStrip
{
    juce::String name;
    int channelNumber = 0;
    bool master = false, orderedOutput = false;
    std::vector<ProgrammeReadout::Target> slots;
};
// Decorate only the popup copy. The collapsed value, IDs, normal JUCE callback
// and accessibility/keyboard popup path retain the original choices.
class DecoratedMenuSelector final : public juce::ComboBox
{
public:
    std::function<juce::PopupMenu()> makeMenu;
    void showPopup() override
    {
        if (!isEnabled()) return;
        if (makeMenu)
        {
            ScopedMenu decorated(*getRootMenu(), makeMenu());
            juce::ComboBox::showPopup();
        }
        else juce::ComboBox::showPopup();
    }
private:
    friend class SystemControlView;
    struct ScopedMenu
    {
        juce::PopupMenu& target;
        juce::PopupMenu original;
        ScopedMenu(juce::PopupMenu& menu, juce::PopupMenu decorated) : target(menu), original(menu)
        { target = std::move(decorated); }
        ~ScopedMenu() { target = std::move(original); }
        ScopedMenu(const ScopedMenu&) = delete;
        ScopedMenu& operator=(const ScopedMenu&) = delete;
    };
};
// Re-selecting a saved OUTPUT is still an explicit user choice. Background
// setSelectedId and preference recall retain JUCE's normal silent semantics.
class OutputDeviceSelector final : public juce::ComboBox
{
public:
    std::function<void()> beforePopup;
    juce::PopupMenu selectionMenu()
    {
        auto menu = *getRootMenu();
        const auto selected = getSelectedId();
        for (juce::PopupMenu::MenuItemIterator it(menu, true); it.next();)
        {
            auto& item = it.getItem();
            if (selected <= 0 || item.itemID != selected || !item.isEnabled) continue;
            auto prior = item.action;
            item.action = [safe = juce::Component::SafePointer<OutputDeviceSelector>(this), selected, prior]
            {
                if (prior) prior();
                if (safe != nullptr && safe->isEnabled() && safe->getSelectedId() == selected && safe->onChange)
                    safe->onChange();
            };
        }
        return menu;
    }
    void showPopup() override
    {
        if (!isEnabled()) return;
        const juce::Component::SafePointer<OutputDeviceSelector> safe(this);
        if (beforePopup) beforePopup();
        if (!safe || !isEnabled()) return;
        auto original = *getRootMenu();
        *getRootMenu() = selectionMenu();
        juce::ComboBox::showPopup(); // JUCE copies the menu before returning.
        *getRootMenu() = std::move(original);
    }
};
// The status screen is also the direct, keyboard-accessible route to its full
// reading. Keep the existing Label-style text/colour API for the publications.
class ListeningFeedback final : public juce::TextButton
{
public:
    ListeningFeedback()
    {
        setWantsKeyboardFocus(true);
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        setBufferedToImage(true);
    }
    void setText(const juce::String& text, juce::NotificationType) { setButtonText(text); }
    juce::String getText() const { return getButtonText(); }
    void setFont(juce::Font value)
    {
        if (font != value) { font = std::move(value); repaint(); }
    }
    juce::Font getFont() const { return font; }
    void colourChanged() override { repaint(); }
    void setActionCue(juce::String value, bool highlighted)
    {
        if (actionCue == value && highlightCue == highlighted) return;
        actionCue = std::move(value);
        highlightCue = highlighted;
        repaint();
    }
    bool keyPressed(const juce::KeyPress& key) override
    {
        if (isEnabled() && (key.isKeyCode(juce::KeyPress::spaceKey) || key.isKeyCode(juce::KeyPress::returnKey)))
        { triggerClick(); return true; }
        return juce::TextButton::keyPressed(key);
    }
    void paintButton(juce::Graphics& g, bool over, bool down) override;
private:
    juce::String actionCue;
    bool highlightCue = false;
    juce::Font font{juce::FontOptions(14.f)};
};
// The listening desk changes the width of these two screens continuously.
// Keep the whole label interactive but reuse static ink inside its border.
class ListeningReadout : public juce::Label
{
public:
    void paint(juce::Graphics& g) override
    {
        if (isBeingEdited()) { juce::Label::paint(g); return; }
        auto area = getBorderSize().subtractedFrom(getLocalBounds());
        const auto text = getText();
        const auto align = getJustificationType();
        const float size = getFont().getHeight();
        // Stationary captions in the monitor window (stopped or connecting)
        // can stay centred on the same raster, without a changing dot phase.
        if (align.testFlags(juce::Justification::horizontallyCentred) && area.getWidth() > 216
            && text.length() * size <= 180.f)
            area = area.withSizeKeepingCentre(216, area.getHeight());
        g.fillAll(findColour(juce::Label::backgroundColourId));
        hifi::screenText(g, text, area, size, findColour(juce::Label::textColourId)
            .withMultipliedAlpha(isEnabled() ? 1.f : .62f), align, 2);
        g.setColour(findColour(juce::Label::outlineColourId));
        g.drawRect(getLocalBounds());
    }
};
class AuditionStatusReadout final : public ListeningReadout
{
public:
    void paint(juce::Graphics& g) override
    {
        static const auto separator = juce::String::fromUTF8(" · 处理负载 ");
        const auto text = getText();
        const int split = text.indexOf(separator);
        const auto area = getBorderSize().subtractedFrom(getLocalBounds());
        if (split < 0 || area.getWidth() < 180) { ListeningReadout::paint(g); return; }

        // Keep the state/prefix at a fixed position. The changing percentage
        // reuses glyphs instead of rasterizing a whole CJK caption per reading.
        const int endOfPrefix = split + separator.length();
        const float size = getFont().getHeight();
        const int cell = juce::roundToInt(size * .70f);
        auto box = area.withSizeKeepingCentre(std::min(216, area.getWidth()), area.getHeight());
        auto digits = box.removeFromRight(cell * 7);
        const auto ink = findColour(juce::Label::textColourId).withMultipliedAlpha(isEnabled() ? 1.f : .62f);
        g.fillAll(findColour(juce::Label::backgroundColourId));
        hifi::screenText(g, text.substring(0, endOfPrefix - 1), box.withTrimmedRight(3), size, ink, juce::Justification::centredRight);
        for (const auto character : text.substring(endOfPrefix))
            hifi::screenText(g, juce::String::charToString(character), digits.removeFromLeft(cell), size, ink, juce::Justification::centred);
        g.setColour(findColour(juce::Label::outlineColourId));
        g.drawRect(getLocalBounds());
    }
};
class SystemControlView final : public juce::Component, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    explicit SystemControlView(bool rememberSettings = true, bool developerControls = false);
    SystemControlView(bool rememberSettings, bool developerControls, const juce::File& playbackData);
    ~SystemControlView() override;
    // The desktop opts into the simplified listening face. Embedded control
    // panels and standalone measurement tools retain their own navigation.
    enum class ListeningFace { instrument, compact, expanded };
    void setListeningFace(ListeningFace);
    // Only the desktop wrapper opts in. Directly hosted views keep the
    // bounds and transform chosen by their own parent.
    static constexpr int compactDeskWidth = 844, compactDeskHeight = 620;
    static constexpr int fullDeskWidth = 1040, fullDeskHeight = 720;
    void fitDesktopArea(int width, int height);
    void paint(juce::Graphics&) override;
    void resized() override;
    bool keyPressed(const juce::KeyPress&) override;
    bool isInterestedInFileDrag(const juce::StringArray&) override;
    void filesDropped(const juce::StringArray&, int x, int y) override;
    bool closeToTrayEnabled() const noexcept { return stayInTray.getToggleState(); }
    juce::String backgroundStatus() const;
    DesktopTray::MuteAction backgroundMuteAction();
    DesktopTray::Interruption backgroundInterruption() const;
    static juce::var backgroundInterruptionChecks();
    DesktopTray::SystemOutputAction backgroundSystemOutputAction();
    DesktopTray::SystemOutputAction loginConnectionAction();
    bool loginConnectionConfigured() const;
    void loginConnectionUnavailable(const juce::String& detail = {});
    bool queueLoginConnection();
    void cancelLoginConnection();
    // Message-thread power notifications. Never waits for audio/guardian exit.
    void systemPowerChanged(bool suspended);
    juce::var powerLifecycleChecks(const juce::File&, const std::function<void(bool)>& notify);
    std::function<bool()> loginConnectionPermission;
    bool requestClose();
    bool canClose() const;
    bool hasEditingDraft() const { return ownsAuthoring(); }
    bool uiTeardownFallbackSafe() const;
    juce::String screenshot(const juce::File&);
    void showSoundSettings(bool open);
    bool showWiringFromInputSetup();
    juce::var uiTests(const juce::File& evidenceDirectory);
    static juce::var dailyBufferChecks(const juce::File& evidence = {});
    static juce::var developerControlsChecks();
    static juce::var globalMuteChecks(const juce::File& evidence);
    static juce::var inputTestControlsChecks(const juce::File& evidence);
    static juce::var outputSwitchChecks(const juce::File& evidence);
    static juce::var offlineMachineChecks(const juce::var& scene, const juce::File& evidence);
    static juce::var outputSwitchIntegration(const juce::File& settings, const juce::File& evidence);
    static juce::var appearanceChecks(const juce::File& evidence);
    static juce::var inputTestIntegrationChecks(const juce::File& settings, const juce::File& evidence);
    static juce::var asioControlsChecks(const juce::File& evidence = {});
    static juce::var asioInputControlsChecks(const juce::File& evidence);
    static juce::var defaultOutputIntegrationChecks(const juce::File& configuration, const juce::File& evidence);
    static juce::var defaultOutputRecoveryChecks(const juce::File& evidence, bool apply = true);
    static juce::var referenceMatchControlsChecks(const juce::File& evidence = {});
    static juce::var embeddedMixerChecks(const juce::File&);
    static juce::var navigationChecks(const juce::File& evidence = {});
    static juce::var inputUsabilityChecks(const juce::File& evidence);
    static juce::var inputCaptionStabilityChecks(const juce::File& evidence);
    static juce::var settingsUsabilityChecks(const juce::File& evidence);
    static juce::var programmeUsabilityChecks(const juce::File& evidence);
    static juce::var programmeReadoutChecks(const juce::File& evidence);
    static juce::var feedbackUsabilityChecks(const juce::File& evidence);
    static juce::var firstStartGuidanceChecks(const juce::File& evidence);
    // Explicit diagnostic capture only; never changes UI cadence or audio state.
    juce::Result beginUiResponsivenessProfile(const juce::File& reportFile,
        int captureMs = 12000, int delayMs = 30000);
private:
    class UiResponsivenessProfile;
    std::unique_ptr<UiResponsivenessProfile> uiResponsivenessProfile;
    SystemControlView(bool rememberSettings, bool developerControls, bool discoverDevices, const juce::File& playbackData = {},
                      EndpointNotifications::Subscription = EndpointNotifications::Subscription::system);
    friend juce::var runWorkerControlIntegrationTests(const juce::File&, const juce::File&);
    friend juce::var runSignalMeterCadenceTests(const juce::File&,const juce::File&,const juce::File&);
    friend juce::var runWorkspaceNativeWorkflow(const juce::File&);
    friend juce::var runStoppedDraftIntegration(SystemControlView&, const juce::File&, bool, bool);
    friend juce::var runStoppedDraftApplyTests(const juce::File&, const juce::File&);
    friend juce::var runLiveEqImportIntegration(SystemControlView&, const juce::File&);
    friend juce::var runListeningSetupDropChecks(const juce::File&, const juce::File&);
    friend juce::var runInstalledIngressUiChecks(const juce::File&);
    template <typename Check>
    static void sourceSetupFixtureChecks(const juce::File&, Check&&);
    void timerCallback() override;
    void refreshDevices(bool background = false, bool preserveNotice = false);
    struct DeviceCatalogScan;
    void pollDeviceCatalog(uint64_t now);
    void adoptDeviceCatalog(DeviceCatalogScan&, bool background);
    std::shared_ptr<DeviceCatalogScan> deviceCatalogScan;
    struct WiringIngressRefresh
    {
        uint64_t bindingRevision;
        juce::File session;
        bool whenInputUnavailable = false;
    };
    std::optional<WiringIngressRefresh> wiringIngressRefresh;
    void refreshLiveOutputChoices();
    enum class InstalledIngressOrigin { wiring, mainInput, settingsInput };
    static constexpr int manualInputChoice = 20001;
    static constexpr int installedIngressHelpChoice = 20002;
    static constexpr int firstManualIngressDevice = 21000;
    bool mainInputPopupReady() const;
    bool installedIngressOriginReady(InstalledIngressOrigin) const;
    bool showMainInputPopup();
    bool applyWiringInput(const juce::String&, EndpointFlow, const juce::String& playback = {});
    void invalidateInstalledIngressMenuIfNeeded();
    void retireInstalledIngressPopup();
    void openInstalledIngressHelp(InstalledIngressOrigin);
    juce::String currentInstalledWindowsIngress() const;
    struct IngressShortcut
    {
        juce::String playback, receiver;
        bool usesWindowsDefault = false;
        bool operator==(const IngressShortcut&) const = default;
    };
    IngressShortcut currentIngressShortcut() const;
    IngressShortcut verifiedIngressShortcut(const juce::String& playbackId, bool windowsDefault) const;
    size_t preferredCableIndex(const std::vector<InstalledIngress>&, const juce::String& outputId) const;
    IngressShortcut recommendedWiringInput() const;
    void previewWiringInput(const IngressShortcut&, const juce::String& original, const juce::String& proposedOutput);
    juce::String currentWindowsListeningOutput() const;
    WiringOutputSuggestion wiringOutputSuggestion() const;
    WiringOutputSuggestion wiringOutputSuggestionForIngress(const juce::String& sourceId, const juce::String& playback) const;
    bool listeningHardwareForIngress(const AudioEndpoint&, const juce::String& sourceId, const juce::String& playback) const;
    juce::String firstWiringShortcutOutput(const IngressShortcut&) const;
    SystemWiringPanel::FirstRoute firstWiringPresentation() const;
    bool canListenToSuggestedWiring() const;
    void startInstalledIngressScan(InstalledIngressOrigin, bool chooseOffered = false,
        const juce::String& excludeReceiver = {}, SystemWiringPanel::FirstRoute intent = SystemWiringPanel::FirstRoute::detailed);
    void startPassiveIngressScan();
    bool recordInstalledIngresses(InstalledIngresses&);
    bool canOpenInstalledIngressHelp() const;
    bool offersInstalledIngressChoices() const;
    void pollInstalledIngressScan();
    struct InstalledIngressScan;
    std::shared_ptr<InstalledIngressScan> installedIngressScan;
    std::shared_ptr<InstalledIngressScan> passiveIngressScan;
    std::optional<std::vector<InstalledIngress>> latestInstalledIngresses;
    juce::StringArray confirmedIngressPlaybackIds;
    juce::StringArray confirmedSilentSinkIds;
    std::vector<std::pair<juce::String, juce::String>> confirmedIngressPairs;
    IngressShortcut soleInstalledIngress, offeredIngress;
    juce::String offeredIngressOutput;
    enum class IngressHelp { none, addDriver, checkDriver };
    IngressHelp installedIngressHelp = IngressHelp::none;
    void showInstalledIngressMenu(const std::vector<InstalledIngress>&, InstalledIngressOrigin, bool offerHelp);
    juce::PopupMenu installedIngressMenu(const std::vector<InstalledIngress>&, bool offerHelp = false,
        const std::vector<AudioEndpoint>& manualDevices = {}) const;
    std::function<void(int)> installedIngressSelection(const std::vector<InstalledIngress>&,
        InstalledIngressOrigin = InstalledIngressOrigin::wiring, bool offerHelp = false,
        std::vector<AudioEndpoint> manualDevices = {});
    std::function<InstalledIngresses()> installedIngressQuery{queryInstalledIngresses};
    uint64_t installedIngressMenuEpoch = 0;
    std::optional<InstalledIngressOrigin> installedIngressMenuOrigin;
    bool ingressPropertyRefresh = false;
    juce::Component::SafePointer<juce::Component> installedIngressPopup;
    bool asioSelected() const noexcept { return mode.getSelectedId() == 4; }
    bool asioInputSelected() const noexcept { return asioSelected() && asioInputMode; }
    bool setAsioInputMode(bool enabled);
    void refreshAsioDrivers();
    void probeAsioDriver();
    void refreshAsioOutput();
    juce::String asioValidation() const;
    juce::var currentAsioSystemEntry() const;
    void chooseAsioSystemEntry();
    std::function<void(int)> asioSystemEntrySelection(juce::StringArray);
    bool asioSystemMode = false;
    bool asioInputMode = false;
    int asioInputPreviousPrefill = 2048;
    juce::String asioVirtualRender, asioFallbackRender;
    juce::var asioSystemEntry;
    void onPowerPressed(bool fromWiringListen = false);
    struct FirstStartGuidance
    {
        enum class Action { none, rack, connection, settings, draft, offlineOutput } action = Action::none;
        juce::String caption;
        bool returningOutput = false;
    };
    FirstStartGuidance firstStartGuidance(bool forPower = false) const;
    bool noListeningDevicesChosen() const;
    bool usesQuietRackDefault() const;
    bool firstPowerOpensWiring() const;
    void showFirstWiringChoices();
    FirstStartGuidance savedDraftSetupGuidance() const;
    void followFirstStartGuidance();
    bool selectDirectListeningPreset(uint32_t baseRate, std::optional<double> initialGain = {}, bool initialMute = false);
    bool applyParkedDraft();
    bool parkedApplyCurrent() const;
    bool consumeParkedApplyResult();
    void cancelParkedApply();
    struct ParkedApply
    {
        juce::File directory;
        DWORD pid = 0;
        uint64_t created = 0, surfaceHwnd = 0;
        juce::String nonce;
    };
    std::optional<ParkedApply> parkedApply;
    void layoutFirstStartGuidance();
    void chooseSystemOutput(bool showChoices = false);
    void startProcessingOnly();
    bool inputPairingReady() const;
    void chooseInputPlayback();
    std::function<void(int)> inputPlaybackSelection(juce::StringArray);
    bool systemOutputReady() const;
    void commitStoppedOutputSelection(bool allowDefaultPeriod);
    void rememberStoppedOutputSelection();
    struct HeldEndpointChoice
    {
        juce::String id, name, binding;
        EndpointFlow flow = EndpointFlow::render;
        bool available = false;
        bool isOutput = false;
    };
    std::optional<HeldEndpointChoice> heldEndpointChoice() const;
    bool heldEndpointSelectionReady() const;
    void selectHeldEndpoint();
    std::optional<HeldEndpointChoice> displayedHeldEndpoint;
    bool selectedHeldOutputChange() const;
    struct StoppedOutputSelection
    {
        juce::File journal;
        juce::String capture, target, physical, sourceMode;
    };
    std::optional<StoppedOutputSelection> stoppedOutputSelection;
    bool heldOutputResumeReady(bool changingOutput = false) const;
    void resumeHeldOutput(bool changingOutput = false);
    bool previousSystemOutputMatches() const;
    bool ordinaryDefaultUses(const juce::String& target) const;
    juce::PopupMenu systemOutputMenu(juce::StringArray&) const;
    void pollSystemOutput();
    void reactToGuardianHandback(bool guardianWasRunning, bool guardianClosed,
        const juce::var& acceptedLease, bool staged);
    void restoreRefusedPreparedWiring();
    void discoverDefaultRecovery();
    void adoptEndpointCatalog(std::vector<AudioEndpoint>, int32_t renderError, bool backgroundOutput = false,
        int32_t captureError = 0);
    EndpointFlow sourceFlow() const noexcept;
    void pollEndpointChanges(uint64_t now);
    void recordEndpointChanges(uint32_t reasons, uint64_t now, bool completingInputMenu = false);
    void refreshInput(bool background = false);
    struct InputFormatScan;
    void pollInputFormatScan();
    std::shared_ptr<InputFormatScan> requestedInputFormatScan, activeInputFormatScan;
    bool deviceQueriesPending() const;
    void inputSelectionChanged(const juce::String& playback = {});
    enum class OutputRateReason { ordinary, reconnect };
    void refreshOutput(bool discoverRates = true, bool allowDefaultPeriod = true, bool background = false,
        OutputRateReason reason = OutputRateReason::ordinary);
    struct OutputRateScan;
    void pollOutputRateScan();
    void adoptOutputRates(OutputRateScan&);
    void adoptOutputPeriods(int requested, bool allowDefaultPeriod);
    std::shared_ptr<OutputRateScan> requestedOutputRateScan, activeOutputRateScan;
    bool heldSystemOutputSwitchReady() const;
    bool outputSwitchReady() const;
    bool canCancelOutputPreparation() const;
    bool cancelOutputPreparation();
    bool liveOutputFormatReady() const;
    bool liveOutputEncodingReady(bool inSettings = false) const;
    int liveSharedModeTarget() const;
    int settingsSharedModeTarget() const;
    int retainedOutputModeBuffer() const;
    bool liveOutputProfileMatches(const OutputOptions&) const;
    int liveInputRateMatchPeriod() const;
    enum class LiveOutputMenu { all, input, recovery, periods, rates, sharedMode, prefill, reserve };
    struct LiveRateChoice
    {
        int hz, frames, reserveQuanta;
        bool restore;
    };
    std::vector<LiveRateChoice> liveRateChoices() const;
    std::vector<int> livePeriodChoices() const;
    juce::PopupMenu liveOutputFormatMenu(LiveOutputMenu scope = LiveOutputMenu::all, juce::Button* rackAnchor = nullptr);
    bool rackBufferMenuReady() const;
    bool liveMeasurementPrefillAvailable() const;
    bool settingsPrefillAvailable(bool fromRack = false) const;
    bool settingsReserveAvailable(bool fromRack = false) const;
    int liveRecoveryPrefill() const;
    bool canOfferLivePrefillFromFeedback() const;
    bool liveOutputEncodingMatches(const OutputOptions&) const;
    bool livePrefillFits(int frames) const;
    bool liveReserveFits(int quanta) const;
    bool liveOutputFormatRestoreFits(int rate, int period, int quanta) const;
    int previousOutputPeriod(bool includeShorter = false) const;
    int previousOutputPeriodAfterDeadline() const;
    int outputPeriodAfterDeadline() const;
    int nextOutputPeriodForDeadline() const;
    bool liveOversamplingReady() const;
    juce::PopupMenu liveListeningSetupMenu();
    void showLiveListeningSetupMenu();
    bool normalSystemOutputSwitchReady() const;
    bool preservingOutputSwitchLease() const;
    bool requestOutputSwitch(const juce::String& endpoint, int agreedRate = 0, int agreedPeriod = 0,
        int agreedPrefill = 0, int agreedMode = 0, int agreedReserve = 0, OutputSampleFormat encoding = OutputSampleFormat::automatic);
    bool outputSwitchConflictsWithInput(const juce::String& endpoint, const juce::var& current) const;
    void pollOutputSwitchProbe();
    void pollOutputSwitch();
    void cancelOutputSwitch(bool keepOutputFormat = false);
    struct OutputCabinetLayout
    {
        WorkerMixer::ViewState view;
        juce::Point<int> outer;
        std::vector<topology::Endpoint> endpoints;
        std::vector<topology::Connection> connections;
        bool matches(const topology::Snapshot&) const;
    };
    struct OutputSwitch
    {
        enum class Stage { checking, rackCapture, rackCheck, arming, saving, opening, returning, switchingMode, waitingForSilence };
        Stage stage = Stage::saving;
        juce::String previous, target, failure;
        juce::File saved;
        int rate = 0, period = 0;
        bool system = false;
        bool normalPolicy = false;
        uint64_t started = 0;
        int previousRate = 0, previousPeriod = 0;
        juce::String systemCapture, systemTarget, systemSourceMode;
        std::optional<OrdinaryPlaybackDefaults> existingPlayback;
        juce::File journal;
        std::shared_ptr<OutputRateScan> preparedOutput;
        bool usedPreparedOutput = false;
        juce::var previousRouteFormat;
        bool rejectedReopen = false;
        int requestedPrefill = 0;
        int requestedReserve = 0, previousReserve = 0;
        int requestedMode = 0, previousMode = 0;
        OutputSampleFormat requestedEncoding = OutputSampleFormat::automatic;
        int previousFormatId = 0;
        int retainedModeBuffer = 0;
        uint64_t retainedModeSequence = 0, silentPrefillSequence = 0;
        uint64_t silentPrefillBindingRevision = 0, silentPrefillDeviceEpoch = 0;
        bool silentPrefillCancellationRequested = false;
        std::shared_ptr<const OutputCabinetLayout> layout;
    };
    uint64_t outputFormatMenuEpoch = 0;
    struct BufferRestore
    {
        uint32_t routePid = 0;
        uint64_t routeCreated = 0;
        int previousFrames = 0, currentFrames = 0;
        uint64_t silentSequence = 0, bindingRevision = 0;
        juce::String generation;
        bool reverted = false;
    } prefillRestore, reserveRestore;
    bool revertShortPrefillOnUnderrun();
    bool revertedPrefillCurrent() const;
    struct ImmediatePrefillOffer
    {
        uint32_t owner = 0;
        uint64_t created = 0, bindingRevision = 0, deviceEpoch = 0, sequence = 0;
        juce::String generation, outputMode;
        int currentFrames = 0, desiredFrames = 0;
        bool operator==(const ImmediatePrefillOffer&) const = default;
    };
    std::optional<ImmediatePrefillOffer> immediatePrefillOffer;
    struct OutputFormatRestore
    {
        uint32_t routePid = 0;
        uint64_t routeCreated = 0;
        int rate = 0, period = 0, reserve = 0, buffer = 0;
        int appliedPeriod = 0;
        int appliedMode = 0;
        OutputSampleFormat format = OutputSampleFormat::automatic;
    } outputFormatRestore;
    struct OutputSwitchProbe;
    struct OutputRackCheck;
    void beginOutputSwitch(OutputSwitch pending);
    void pollRetainedOutputMode();
    bool canAdjustPrefillAtSilence(int frames) const;
    int quickPrefillTarget(bool fromRack = false) const;
    void activateQuickPrefill(int target, bool fromRack);
    int displayedQuickPrefill = 0;
    uint64_t lastQuickPrefillClick = 0;
    bool requestPrefillAtSilence(int frames);
    void pollPrefillAtSilence();
    bool hasImmediatePrefillOffer() const;
    juce::PopupMenu immediatePrefillMenu();
    void pollOutputRackCheck();
    bool canPrepareOutputSuccessor(const OutputSwitch&) const;
    bool prepareOutputSuccessor(const OutputRackCheck&);
    bool admitOutputSuccessor(const juce::var& request);
    void cancelOutputSuccessor();
    void pollOutputSuccessor();
    bool outputSwitchProbeCurrent(const OutputSwitchProbe&) const;
    bool outputSwitchPeriodFits(uint32_t frames, uint32_t rate, int prefillFrames = 0, int reserveQuanta = 0) const;
    void selectOutputSwitchBuffer(const std::shared_ptr<OutputSwitchProbe>& offer, int choice);
    std::shared_ptr<OutputSwitchProbe> outputSwitchProbe;
    std::shared_ptr<OutputSwitchProbe> outputBufferOffer;
    std::shared_ptr<OutputRackCheck> outputRackCheck;
    struct OutputSuccessor;
    std::unique_ptr<OutputSuccessor> outputSuccessor;
    std::optional<OutputSwitch> outputSwitch;
    // Preflight override used by the output-switch checks.
    std::function<void(OutputRateScan&)> switchOutputProfile;
    void updateReserveLabels();
    void updatePrefillLabels();
    void pickSession(bool management = false, juce::Component* anchor = nullptr);
    void chooseSessionFile();
    juce::PopupMenu sessionMenu(bool management = false, bool fromWiring = false, bool combined = false) const;
    std::function<void(int)> sessionMenuSelection(bool management, bool fromWiring = false);
    bool rackPresetMenuActive() const;
    std::function<void(const juce::File&)> sessionFileSelection();
    bool eqTextImportReady() const;
    std::function<void(const juce::File&)> eqTextFileSelection(GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase);
    void chooseEqTextFile(GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase);
    void pasteEqText();
    void showEqTextPaste(const juce::String&);
    void chooseSessionExport();
    std::function<void(const juce::File&)> sessionExportSelection();
    void chooseApoProfileExport();
    bool canExportApoProfile() const;
    std::function<void(const juce::File&)> apoProfileExportSelection();
    void cancelSessionExport();
    bool canCancelPendingExport() const;
    bool liveSessionExportCurrent() const;
    bool exportSessionFile(const juce::File&);
    bool exportSessionBytes(const juce::MemoryBlock&, const juce::File& source, const juce::File& destination, bool live);
    void chooseListeningSetup(bool save);
    struct BufferProfile { uint32_t period = 0, quanta = 0, prefill = 0; };
    enum class BufferPreset { responsive, roomy, intensive, compactExclusive, shortInputWait, largerInputBuffer };
    BufferProfile bufferProfile(BufferPreset) const;
    BufferProfile bufferProfile(bool responsive) const
    { return bufferProfile(responsive ? BufferPreset::responsive : BufferPreset::roomy); }
    std::function<OutputCapacity(const std::wstring&, bool, bool, uint32_t, uint32_t)> outputCapacityQuery =
        [this](const std::wstring& id, bool exclusive, bool raw, uint32_t hz, uint32_t frames)
        { return queryOutputCapacity(id, exclusive, raw, hz, frames, selectedOutputFormat()); };
    OutputSampleFormat selectedOutputFormat() const noexcept;
    enum class OutputFormatMenuPurpose { settings, listening, quietOutput, wiringRepair, liveSettings };
    struct EncodingReturn
    {
        uint32_t routePid = 0;
        uint64_t routeCreated = 0;
        int previousId = 0;
    } encodingReturn;
    struct OutputFormatMenuScan;
    std::shared_ptr<OutputFormatMenuScan> captureOutputFormatMenu(OutputFormatMenuPurpose = OutputFormatMenuPurpose::settings) const;
    bool outputFormatMenuCurrent(const OutputFormatMenuScan&) const;
    juce::Component* outputFormatMenuAnchor(OutputFormatMenuPurpose);
    bool showOutputFormatChoices(OutputFormatMenuPurpose = OutputFormatMenuPurpose::settings);
    bool eligibleWiringOutputEncoding(const OutputFormatMenuScan&, int item) const;
    bool eligibleLiveOutputEncoding(const OutputFormatMenuScan&, int item) const;
    bool selectLiveOutputEncoding(const OutputFormatMenuScan&, int item);
    void pollOutputFormatMenu();
    void discardUnavailableOutputFormatRequest();
    juce::PopupMenu outputFormatMenu(const OutputFormatMenuScan*) const;
    juce::PopupMenu outputFormatMenu(const std::function<OutputOptions(const std::wstring&, bool, uint32_t, bool, OutputSampleFormat)>&) const;
    std::shared_ptr<OutputFormatMenuScan> requestedOutputFormatMenu, activeOutputFormatMenu, openOutputFormatMenu;
    juce::String outputEffectsEndpoint() const;
    bool canViewStartupOutputEffects() const;
    void rememberOutputModeEffects(const juce::var& previous);
    bool hasOutputModeEffectsComparison() const;
    juce::String outputModeEffectsComparison() const;
    struct OutputModeEffectsHistory
    {
        juce::var previousReport, previousMode, currentMode, endpoint;
        uint32_t owner = 0;
        uint64_t created = 0;
    };
    OutputModeEffectsHistory outputModeEffectsHistory;
    bool canCheckOutputEffects() const;
    void checkOutputEffects();
    bool outputEffectsPending = false;
    OutputCapacity prepareOutputCapacity(const std::wstring&, bool exclusive, bool raw, uint32_t rate, uint32_t period);
    juce::String bufferProfileCaption(BufferPreset) const;
    juce::String bufferProfileCaption(bool responsive) const
    { return bufferProfileCaption(responsive ? BufferPreset::responsive : BufferPreset::roomy); }
    uint32_t bufferProfilePrefill(BufferPreset preset) const { return bufferProfile(preset).prefill; }
    uint32_t bufferProfilePrefill(bool responsive) const
    { return bufferProfilePrefill(responsive ? BufferPreset::responsive : BufferPreset::roomy); }
    uint32_t bufferProfilePrefill(uint32_t frames, uint32_t nominalInputFrames) const;
    uint32_t dailyBufferPeriod() const;
    bool applyDailyBufferProfile(std::optional<OutputCapacity> checked = {});
    void requestBufferProfile(std::optional<BufferPreset> preset);
    bool setInputReception(bool exclusive, uint32_t frames, bool pcm24In32 = false);
    bool setInputSampleRate(uint32_t);
    struct InputRateMenuScan;
    juce::PopupMenu inputSampleRateMenu(const InputRateMenuScan&) const;
    void showInputRateChoices(juce::Component& anchor);
    void pollInputRateMenu();
    bool inputRateMenuCurrent(const InputRateMenuScan&) const;
    juce::Component::SafePointer<juce::Component> inputRateMenuAnchor;
    std::shared_ptr<InputRateMenuScan> requestedInputRateMenu, activeInputRateMenu;
    bool inputSettingsEditable() const;
    bool inputChannelSettingsEditable() const;
    bool setStereoDownmix(bool enabled);
    juce::PopupMenu inputReceptionMenu(bool includeRate) const;
    void showWiringReception();
    std::function<void(int)> wiringReceptionSelection(const juce::PopupMenu&);
    void selectInputReception(int result);
    bool dailyConfigurationReady() const;
    std::function<bool()> dailyConfigurationAction(const juce::String& configurationAtOpen);
    bool startDailyConfigurationPreparation();
    bool cancelDailyConfigurationPreparation();
    bool prepareDailyConfiguration(
        const std::function<InputOptions(const std::wstring&, EndpointFlow)>&,
        const std::function<std::vector<OutputOptions>(const std::wstring&, bool, bool)>&,
        const std::function<OutputMixRate(const std::wstring&)>&, bool preserveSelectedBuffers = false);
    struct DailyPreparation;
    bool startDevicePreparation(std::shared_ptr<DailyPreparation>);
    std::shared_ptr<DailyPreparation> captureDailyPreparation(bool preserveSelectedBuffers, bool reuseCheckedRates = false);
    bool adoptDailyPreparation(DailyPreparation&);
    bool applyBufferProfile(BufferPreset, std::optional<OutputCapacity> checked = {});
    bool applyBufferProfile(bool responsive)
    { return applyBufferProfile(responsive ? BufferPreset::responsive : BufferPreset::roomy); }
    bool exportListeningSetup(const juce::var&, const juce::File&);
    juce::var listeningSetupDocument() const;
    juce::PopupMenu listeningSetupMenu() const;
    bool importListeningSetup(const juce::File&);
    bool importEqTextFile(const juce::File&, GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase,
                          const EqTextFilePreview* preview = nullptr);
    bool importEqText(std::string_view, const juce::String&, GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase);
    void selectSession(const juce::File&, bool allowPresetUndo = false);
    bool selectListeningSession(const juce::File&, bool allowPresetUndo = true);
    void selectFactoryPreset(const juce::String&);
    bool canSwitchSession() const;
    bool applyCapturedSession(const juce::File&, juce::var verifiedState = {});
    bool livePresetUndoCurrent() const;
    bool livePresetUndoReady() const;
    void undoLivePreset();
    void rememberSession(const juce::File&, bool persist = true);
    void updateSessionTitle(const juce::var& state = {}, bool persist = true);
    void updateStoppedSelection();
    juce::String presetOriginText() const;
    void showPresetOrigin();
    double sessionBaseRate() const;
    bool setSessionOversampling(int factor, bool fromWiring = false);
    juce::File prepareOversamplingCopy(const juce::var&, const juce::String& fileName, int factor, juce::String& error);
    juce::String processingProblem() const;
    juce::String processingProblem(const juce::var& state, int factor, int baseRate = 0) const;
    double refreshProcessingInternalRate();
    juce::var signalReadoutStatus(double internalRate) const;
    bool canReviewOutputFromMeasurements() const;
    juce::String recentSessionLabel(const juce::File&) const;
    juce::var preferences() const;
    bool restorePreferences(const juce::var&, bool apply = true, bool backgroundOutputScan = false);
    bool prepareFirstConnection();
    bool savePreferences(bool queueHistory = false);
    class LiveHistory;
    std::unique_ptr<LiveHistory> liveHistory;
    void finishLiveHistory(bool wait);
    juce::String outputLevelKey() const;
    juce::PopupMenu outputLevelMenu() const;
    std::function<void(int)> outputLevelAction();
    juce::Array<juce::var> outputLevelMemories;
    void updateControls(bool fromTimer = false);
    bool urgentInputAction() const;
    struct InputActionPresentation
    {
        bool testing = false, urgent = false, held = false, setup = false, fallback = false;
        bool auxiliary = false, testReady = false, directPlaybackInMonitor = false;
        bool steadyPlayback = false;
    };
    InputActionPresentation inputActionPresentation() const;
    void layoutInputActions();
    void layoutInputActions(const InputActionPresentation&);
    bool liveInputMatches(const AudioEndpoint&, const AudioEndpoint&) const;
    juce::String independentPlayerEntry(const AudioEndpoint&, const AudioEndpoint&, const OrdinaryPlaybackDefaults&) const;
    juce::String stoppedPlayerEntry() const;
    juce::String stoppedPlayerAdvice() const;
    bool playerRepeatReady() const;
    void repeatPlayerConnection();
    std::optional<ConnectionGuide::PlayerPlayback> currentPlaybackPath() const;
    std::optional<OrdinaryPlaybackDefaults> separatePlayerPlayback() const;
    void openPlaybackPath(bool refreshCatalog = false);
    juce::PopupMenu inputActionsMenu();
    void showInputActions();
    std::function<void(int)> inputActionsSelection();
    enum class SettingsSection { devices, processing, application };
    void selectSettingsSection(SettingsSection);
    void layoutSettingsControls();
    void refreshSettingsSection();
    void layoutProgrammeActions();
    juce::StringArray idleCabinetPaintState;
    void updateInputSignal(uint64_t now);
    bool outputQuietWithInput() const;
    bool quietIntegerEncoding() const;
    struct QuietOutputAdvice
    {
        juce::String message;
        int mutedLane = -1;
        bool outputUnwired = false;
        bool quantizedQuiet = false;
        bool identifiedCause() const { return mutedLane >= 0 || outputUnwired || quantizedQuiet; }
    };
    QuietOutputAdvice quietOutputMixerAdvice() const;
    enum class DeviceCheckAction { none, readOutput, openOutputSettings, readInput, openVolumeMixer, openOutputVolumeMixer, reviewChannelOrder, testInput, openEntryMixer };
    struct DeviceCheckReading
    {
        juce::String caption, detail;
        DeviceCheckAction action = DeviceCheckAction::none;
        bool otherPlayback = false;
        juce::String compactDestination;
    };
    struct DeviceCheck
    {
        DWORD owner = 0;
        uint64_t created = 0, completedAt = 0;
        juce::String endpoint, mode, name, sharedModeSequence;
        bool input = false;
        EndpointVolume volume;
        EndpointAudioSessions sessions;
        juce::StringArray alternateOutputs;
        std::vector<EndpointAudioSessions> alternateSessions;
    };
    bool deviceCheckReady() const;
    bool deviceCheckCurrent(const DeviceCheck&) const;
    DeviceCheckReading outputCheckReading() const;
    DeviceCheckReading inputCheckReading() const;
    juce::StringArray inputCheckAlternateOutputs(const juce::String& ingress) const;
    void checkAudioDevice(bool input);
    struct ListeningVolume;
    std::unique_ptr<ListeningVolume> listeningVolume;
    void updateListeningVolume();
    std::shared_ptr<DeviceCheck> deviceCheck;
    DeviceCheckAction deviceCheckAction = DeviceCheckAction::none;
    bool canFocusMonitorGainFromFeedback(bool outputGainMayHelp) const;
    std::optional<float> monitorHeadroomTarget() const;
    std::function<bool()> monitorHeadroomAction(float target, double expiresAt);
    void showMonitorHeadroom(bool fromMeter = false);
    std::optional<float> headroomGain;
    uint64_t headroomHoldUntil = 0, headroomHoldRevision = 0;
    void updateOutputActivity();
    juce::String stoppedDefaultRoles() const;
    bool stoppedCaptureInput() const noexcept;
    bool canOpenSoundSettings() const;
    struct WindowsPlaybackStatus
    {
        juce::String caption, detail;
        bool redirected = false, releaseExclusive = false;
    };
    WindowsPlaybackStatus windowsPlaybackStatus() const;
    juce::String directPlaybackSettingsDetail() const;
    void updateSourceSetup();
    bool canRefreshSessionLists() const;
    void showSourceSetup(bool refreshCatalog = true);
    void showConnectionSetup();
    bool connectionSetupEditable() const;
    void showSystemWiring(bool fromMeasurementOutputSettings = false);
    void updateSystemWiring();
    bool wiringMasterMuted() const;
    juce::String speakerCheckTarget() const;
    void toggleSpeakerCheck();
    void cancelSpeakerCheck();
    void pollSpeakerCheck();
    void updateSpeakerCheck(SystemWiringPanel::StatusText&);
    InputTestSignal speakerSignal;
    juce::String speakerSignalId;
    int speakerMode = 0;
    InputTestSignal::Side speakerSide = InputTestSignal::Side::quiet;
    uint64_t speakerResultUntil = 0;
    bool speakerStopping = false, speakerFailed = false, speakerPropertyRefresh = false;
    juce::String wiringVolumeTarget() const;
    void updateWiringVolumeAlert(bool checking);
    enum class WiringRepair { none, refresh, input, inputDownmix, inputDevice, mode, retryOutput, format, rate, period, reserve, prefill, oversampling, ordinaryShared };
    bool queriedWiringInputCanDownmix() const;
    WiringRepair queriedOutputRepair() const;
    bool wiringRepairRateCompatible(uint32_t hz) const;
    const OutputOptions* queriedWiringRateAlternative(bool requireUnique = true) const;
    WiringRepair currentWiringRepair() const;
    std::vector<int> wiringOversamplingChoices() const;
    void showWiringOversamplingChoices();
    bool wiringPlaybackOffline() const;
    bool selectedOutputPeriodUnavailable() const;
    std::vector<int> wiringOutputPeriodChoices() const;
    bool wiringPrefillFaultCurrent() const;
    bool wiringPrefillRequestMatches(const juce::var& status) const;
    // A confirmed input shortage can leave no higher prefill to try.
    std::optional<int> recoveredPrefillSuggestion(bool fromMeasurements = false) const;
    int prefillReconnectFrames() const;
    bool canReconnectAfterDeadline() const;
    int reserveReconnectQuanta() const;
    bool canRetryFaultWithBuffer() const;
    bool retryWithLargerBuffer(juce::ComboBox&, int);
    bool retryWithLargerPrefill(int frames);
    bool hasStoppedCaptureIssue() const;
    bool canChooseOtherIngressAfterGap() const;
    bool wiringDeviceFaultCurrent() const;
    enum class OutputFaultReview { none, period, rate };
    OutputFaultReview wiringOutputFaultReview() const;
    bool wiringOutputFormatRejected() const;
    bool wiringInputFormatRejected() const;
    bool wiringExclusiveOutputDenied() const;
    bool wiringRawOutputDenied() const;
    bool wiringFaultCanUseSharedReception() const;
    const AudioEndpoint* wiringFaultPairedReceiver() const;
    bool canOpenWiringFromFeedback() const;
    bool canOpenReserveFromFault() const;
    bool canOfferLargerBufferFromFault() const;
    int nextProcessingReserve() const;
    bool roomyPresetIncreasesReserve() const;
    bool canStopForOutputBacklog() const;
    bool canOpenOutputPeriodRecovery() const;
    bool stoppedForOutputBacklog() const;
    bool outputBacklogRecoveryEditable() const;
    bool matchesOutputBacklogRequest() const;
    struct BacklogRateChoice
    {
        int sampleRate, periodFrames;
        bool operator==(const BacklogRateChoice&) const = default;
    };
    std::optional<BacklogRateChoice> matchInputRateAfterBacklog() const;
    bool applyBacklogRateChoice(BacklogRateChoice);
    std::vector<int> largerOutputPeriodsForCurrentRoute() const;
    std::vector<int> outputPeriodRecoveryChoices() const;
    void showOutputPeriodRecoveryChoices(bool fromWiring = false);
    int minimumReserveAfterFault() const;
    void followWiringRepair();
    bool applyWiringBufferChoice(juce::ComboBox&, int);
    bool canListenAfterWiringReserveRepair() const;
    bool canRecallMeasuredPrefill(const juce::var& status) const;
    bool systemWiringEditable() const;
    enum class WiringStart { check, listen, playerOnly };
    bool startSystemWiringPreparation(WiringStart intent = WiringStart::check);
    bool cancelSystemWiringPreparation();
    bool prepareSystemWiring(const std::function<bool()>& prepare);
    bool canCheckAndListen(WiringStart intent = WiringStart::listen) const;
    void listenAfterWiringCheck(const juce::String& target, const OrdinaryPlaybackDefaults& approvedPlayback,
                                WiringStart intent = WiringStart::listen);
    struct PreparedSystemWiring;
    std::optional<PreparedSystemWiring> beginSystemWiringPreparation(bool listenAfter = false);
    bool completeSystemWiringPreparation(const PreparedSystemWiring&, const juce::File&, int mode,
        std::optional<OutputCapacity> = {});
    void pollWiringPreparation();
    std::shared_ptr<DailyPreparation> wiringPreparationJob;
    bool preparedSystemWiringCurrent() const;
    void showSignalInspector(bool focusFeedback = false);
    enum class PageLayout { immediate, atDestination };
    void hideInspection(PageLayout = PageLayout::immediate);
    void layoutInspection();
    bool canShowInspection() const;
    void startStop(bool recovering = false);
    void reportRouteWriteFailure(const juce::File& folder, DWORD error);
    void setAutomaticRecovery(bool enabled);
    bool automaticRecoveryReady(uint64_t now);
    juce::var manualAsioRecoveryGuard() const;
    juce::String recoveryConfiguration() const;
    struct SystemOutputBinding;
    void setSystemRecovery(bool enabled);
    void setDirectOutputHold(bool enabled);
    void restorePendingDefault(bool directConsent = false);
    juce::PopupMenu directRestoreMenu() const;
    bool pendingRestoreReady() const;
    bool canRestoreFromRack() const;
    std::function<void(int)> directRestoreMenuSelection(bool fromRack = false);
    void cancelSystemRecovery();
    juce::String systemRecoverySettings() const;
    bool armSystemRecovery(const SystemOutputBinding&, const juce::var&);
    bool systemRecoveryOwnsDeviceFault() const;
    bool systemRecoveryReady(uint64_t now);
    bool expireSystemRecoveryLaunch(uint64_t now);
    void requestMonitor(control::Op, bool applyWhenMeasured = false);
    bool monitorCommandReady() const;
    bool monitorMuteReady() const;
    bool muteFromGlobalHotkey();
    void setGlobalMuteHotkey(bool enabled);
    bool referenceMatchAllowed(control::Op) const;
    std::optional<control::Op> primaryReferenceMatchOperation() const;
    void activateReferenceMatch();
    void showReferenceMatch();
    std::function<void(int)> referenceMatchMenuAction();
    void stepMonitorGain(float delta);
    bool setMonitorGain(float target);
    void beginMonitorGainGesture(bool buttonSteps);
    bool monitorGainGestureReady() const;
    std::optional<float> monitorGainStepTarget() const;
    void queueMonitorGain(float target);
    void flushMonitorGain();
    struct MonitorGainGesture
    {
        juce::File directory;
        DWORD owner = 0, worker = 0;
        uint64_t ownerCreated = 0, workerCreated = 0;
        std::optional<float> target, lastSent;
        bool inFlight = false, buttonSteps = false;
    };
    std::optional<MonitorGainGesture> monitorGainGesture;
    bool monitorGainDraggingLive = false;
    // An engaged empty file is a real drag on the new, unsaved rack.
    std::optional<juce::File> monitorGainStoppedSession;
    struct SessionFileObservation;
    bool stoppedGainReady() const;
    std::optional<float> stoppedMasterGain() const;
    std::optional<float> stoppedMasterGain(const SessionFileObservation&) const;
    bool setStoppedMasterGain(float target);
    std::optional<bool> stoppedMasterMute() const;
    bool setStoppedMasterMute(bool target);
    bool setStoppedMaster(std::optional<float> gain, std::optional<bool> mute);
    juce::String validation() const;
    juce::String validation(const SessionFileObservation&) const;
    bool inputConflictsWithOutput(const juce::String& input, EndpointFlow, const juce::String& output,
                                  const juce::String& pairedPlayback = {}) const;
    bool knownCableReturn(const juce::String& capture, const juce::String& playback) const;
    juce::String loopbackFeedbackAdvice() const;
    struct SrcPlan
    {
        juce::String caption, detail, problem;
        bool attention = false, formatKnown = false, preciseFormatAvailable = false, regularReady = false;
    };
    SrcPlan srcPlan() const;
    juce::String phaseText() const;
    juce::String listeningState() const;
    juce::String listeningState(const SessionFileObservation&) const;
    juce::String nextAction() const;
    juce::String nextAction(const SessionFileObservation&) const;
    juce::var configuration() const;
    bool ownsRoute() const;
    bool audioRunning() const;
    bool acceptStoppedSession();
    bool acceptLiveSession();
    void adoptConfirmedRunningSession(const juce::File&, const juce::var& captured = {});
    void requestLiveSave(bool exportToFile = false);
    void requestRouteStop(bool cancelOutputChange = true);
    void closeWorkerControls();
    // Scoped to the initiating click. A deferred tab switch never replays it.
    struct DraftFocus
    {
        juce::String voicing, instance;
        bool locateOnly, appendSaved;
        juce::String firstChoice, libraryFilter;
    };
    void startAuthoring(bool createNew, const DraftFocus& focus = {});
    void launchAuthoring(bool createNew, const juce::File& input, const DraftFocus& focus = {});
    void pollGraphEditing();
    bool graphEditing() const;
    juce::File currentWorkerDirectory() const;
    bool ownsAuthoring() const;
    bool inheritRunningCabinetPresentation(juce::var&) const;
    bool acceptAuthoredSession();
    bool returnRetiredAuthoringPresentation();
    bool showingCabinetStartup() const noexcept;
    void layoutEmbeddedCabinet();
    enum class Workspace { system, nodes, mixer };
    enum class WorkspaceAccessory { none, settings, signal, status, source };
    enum class EditorDestination { cabinet, system, devices };
    struct EditorLayoutChoice
    {
        int cabinetHeight = -1;
        bool expanded = false;
        bool followPanelHeight = true;
    };
    EditorLayoutChoice editorLayoutChoice() const;
    void restoreEditorLayout(EditorLayoutChoice);
    void requestWorkspace(Workspace, bool chooseFirstEffect = false, const DraftFocus& focus = {});
    void requestWorkspaceAccessory(WorkspaceAccessory, bool rememberOrigin = true);
    void returnFromInspection();
    void completePreparedWiringPresentation();
    bool inspectionOriginCurrent() const;
    bool inspectionBackOnSystemTab() const;
    juce::String inspectionReturnCaption() const;
    struct InspectionOrigin
    {
        Workspace workspace = Workspace::system;
        bool pending = false, authoring = false;
        juce::File directory;
        DWORD owner = 0, worker = 0;
        uint64_t ownerCreated = 0, workerCreated = 0;
        juce::Component::SafePointer<WorkerMixer> cabinet;
        juce::String editorEndpoint;
        uint64_t editorTopologyEpoch = 0;
        EditorLayoutChoice editorLayout;
        EditorDestination editorDestination = EditorDestination::cabinet;
    } inspectionOrigin;
    std::optional<control::Command> inspectionEditorCommand(const InspectionOrigin&) const;
    void serviceWorkspaceNavigation(const DraftFocus& focus = {});
    bool acceptAuthoringViewResult(uint64_t token, bool accepted);
    bool isWorkspaceHeaderControl(const juce::Component*) const noexcept;
    void layoutWorkspaceHeader(const SessionFileObservation* = nullptr);
    bool simpleListening() const noexcept;
    bool simpleDraftReview() const;
    juce::Point<int> desktopArea;
    bool desktopCompact = false;
    bool refitDesktop(bool resizedArea);
    bool dailySettings() const;
    bool canFoldDeviceSettings() const;
    bool canOpenFrontDevice() const;
    bool canReviewSettingsDevices() const;
    bool canEditSettingsDevices() const;
    bool offersProcessingPreset() const;
    bool needsSettingsConnection() const;
    bool reviewingSettingsConnection() const;
    juce::String frontDeviceName() const;
    void openFrontDevice(bool allowFirstConnection = true);
    bool listeningRack() const noexcept;
    bool listeningEditor() const noexcept;
    bool showRackComparisonTools() const noexcept;
    bool onListeningFace() const noexcept;
    void layoutListeningFront(const SessionFileObservation*);
    void paintListeningFront(juce::Graphics&, bool confirmed);
    bool authoringVisible = false, workspacePending = false, authoringViewSent = false;
    bool workspaceOpenFirstEffect = false;
    Workspace workspace = Workspace::system, requestedWorkspace = Workspace::system;
    WorkspaceAccessory requestedAccessory = WorkspaceAccessory::none;
    uint64_t authoringViewToken = 0;
    juce::String workspaceWait;
    void showLiveMixer(std::optional<Workspace> requestedView = std::nullopt);
    void hideLiveMixer(PageLayout = PageLayout::immediate);
    bool holdingDrawerForMeasurements() const;
    void restoreDrawerCabinet();
    void layoutLiveMixer();
    void layoutMonitorStrip(int top);
    void paintMonitorStrip(juce::Graphics&, bool editing);
    juce::String liveEditorMonitorCaption() const;
    bool matchesActiveMixer() const;
    bool liveMixerReady() const;
    bool programmeEditorsReady() const;
    bool canSearchStoppedRack() const;
    bool canNavigateStoppedProgramme() const;
    bool showProgrammeSearch(bool insideEditor = false);
    void openListeningControl(const juce::String& id, const juce::String& request, bool live);
    bool showSavedEffects(juce::Component& anchor, const juce::String& stripId = {});
    void dismissEditorSearch();
    const topology::Endpoint* programmeEndpoint(uint32_t lane, uint32_t slot) const;
    void switchProgrammeEffect(uint64_t epoch, ProgrammeReadout::Target, bool bypass);
    bool programmeAppendAvailable() const;
    void appendFromProgramme(uint64_t epoch, std::optional<juce::String> selection = std::nullopt,
                             uintptr_t fader = 0, const juce::String& filter = {});
    juce::String quickOutputTail() const;
    bool programmeStarterAvailable() const;
    void selectProgrammeStarter(uint64_t epoch, const juce::String& selection, const juce::String& filter = {});
    void addFromProgramme(const juce::String& selection, const juce::String& previous, uintptr_t starterFader = 0);
    enum class AddOrigin { programmeFirst, programme, editor, rack };
    bool showListeningGuide();
    bool offerListeningEffects(bool live, juce::Component* append = nullptr);
    bool offerQuickAppend(juce::Component& anchor, AddOrigin);
    void appendLiveStarter(const juce::String& id, AddOrigin);
    void appendFromOutputRack(bool fromProgramme, const std::optional<juce::String>& selection, const juce::String& filter = {});
    void openProgrammeEditor(std::optional<ProgrammeReadout::Target> shortcut = {});
    std::optional<control::Command> programmeResumeCommand() const;
    std::optional<control::Command> preparedEditorCommand(const juce::String& endpoint) const;
    bool stoppedCabinetEditReady() const;
    bool canOpenMissingPluginRecovery() const;
    void refreshLiveMixer();
    void refreshSignalMeters();
    bool signalMeterViewVisible() const;
    void pollLiveMixerReturn();
    void loadLiveMixerTopology(bool fromProgramme = false);
    bool liveInsertUndoCurrent() const;
    bool liveInsertUndoReady() const;
    bool outputInsertUndoCurrent() const;
    bool programmeInsertUndoCurrent() const;
    bool editorInsertUndoCurrent() const;
    void undoEditorInsert();
    void cancelProgrammeFollowUp();
    bool programmeInsertUndoReady() const;
    bool insertChangeAllowed(bool fromEditor = false) const;
    bool liveInsertChangeReady() const;
    void refreshLiveInsertUndo();
    bool liveInsertUndoForSelectedRack() const;
    void requestLiveInsertUndo();
    void editLiveInsert(const juce::String& id, int delta = 0);
    bool applyLiveInsertChange(const juce::File& captured, const juce::var& verified);
    bool sendLiveMixerCommand(control::Command, PageLayout = PageLayout::immediate);
    size_t mixerTargetCount() const;
    bool mixerTargetsBusy() const;
    bool mixerTargetOwnerCurrent() const;
    bool mixerTopologyCurrent() const;
    void flushMixerTargets();
    void abandonMixerTargets();
    void pollMixerSave();
    struct MixerTargetOwner
    {
        juce::File directory;
        DWORD owner = 0, worker = 0;
        uint64_t ownerCreated = 0, workerCreated = 0, topologyEpoch = 0;
        juce::String generation;
    };
    struct EditorInsertUndo
    {
        MixerTargetOwner owner;
        juce::String previous, effect;
        uint64_t deadline = 0;
    };
    std::optional<EditorInsertUndo> editorInsertUndo;
    struct ProgrammeEditorPosition
    {
        MixerTargetOwner owner;
        juce::String endpoint;
        EditorLayoutChoice layout;
    };
    std::optional<ProgrammeEditorPosition> programmeEditorPosition;
    struct LiveMachineChoice
    {
        juce::String endpoint, caption;
        uint32_t lane = 0, slot = 0;
        int itemId = 0;
        juce::String screenName, screenPath;
        bool bypassed = false;
        juce::String displayPath() const
        {
            return bypassed ? juce::String::fromUTF8("已关闭 · ") + screenPath : screenPath;
        }
    };
    class LiveMachineRail final : public juce::ListBox, private juce::ListBoxModel
    {
    public:
        explicit LiveMachineRail(SystemControlView& owner);
        ~LiveMachineRail() override;
        void refresh(bool choicesChanged, bool navigationReady);
    private:
        int getNumRows() override;
        juce::String getNameForRow(int row) override;
        juce::String getTooltipForRow(int row) override;
        void paintListBoxItem(int row, juce::Graphics&, int width, int height, bool selected) override;
        void listBoxItemClicked(int row, const juce::MouseEvent&) override;
        void returnKeyPressed(int row) override;
        SystemControlView& view;
        juce::Time choicesUpdatedAt;
        juce::String interactionHint(int item) const;
        int confirmedItem = 0;
        int openingItem = 0, retryItem = 0;
        uint64_t retryUntil = 0;
        bool canNavigate = false;
    };
    bool liveMachineChoiceOwnerCurrent(const MixerTargetOwner&) const;
    bool liveMachineNavigationReady() const;
    bool canParkLiveEditorForMeasurements() const;
    juce::String currentLiveMachineEndpoint() const;
    enum class EditorRackChange { append, replace };
    juce::String liveEditorRackOwner(EditorRackChange) const;
    void editRackFromLiveEditor(EditorRackChange, std::optional<juce::String> selection = std::nullopt);
    void refreshLiveEditorRackActions(bool outputInsert);
    const control::SlotView* confirmedLiveEditorSlot() const;
    std::optional<bool> liveEditorBypassState() const;
    void refreshLiveEditorBypass();
    void refreshLiveEditorLatency(double internalRate);
    bool navigateLiveMachine(int itemId);
    int adjacentLiveMachineItem(int direction) const;
    void refreshLiveMachineChoice();
    std::vector<LiveMachineChoice> liveMachineChoices;
    std::optional<MixerTargetOwner> liveMachineChoiceOwner;
    std::optional<LiveMachineChoice> liveMachineRequested;
    int liveMachineNextItemId = 1, liveMachineCurrentItemId = 0;
    uint64_t liveMachineProjectionKey = 0;
    bool liveMachineProjectionValid = false;
    struct MixerTarget { control::Command command; juce::String endpoint; bool dirty = true; };
    std::array<std::optional<MixerTarget>, control::capacity> mixerTargets;
    std::optional<MixerTargetOwner> mixerTargetOwner;
    std::optional<MixerTargetOwner> mixerTopologyOwner;
    struct ReopenedCabinet
    {
        std::shared_ptr<const OutputCabinetLayout> layout;
        juce::File directory;
        DWORD owner;
        uint64_t created;
        juce::String generation;
    };
    std::optional<ReopenedCabinet> reopenedCabinet;
    void restoreReopenedCabinet();
    std::optional<MixerTargetOwner> programmeFirstEffectOrigin;
    topology::Snapshot mixerTargetTopology;
    std::vector<ProgrammeStrip> programmeStrips;
    size_t programmeOutputCount() const noexcept
    {
        return programmeStrips.size() == 1 && programmeStrips.front().orderedOutput
            ? programmeStrips.front().slots.size() : 0;
    }
    uint64_t mixerTopologyEpoch = 0;
    struct LiveInsertSplice
    {
        juce::File route;
        DWORD owner = 0, worker = 0;
        uint64_t ownerCreated = 0, workerCreated = 0;
        juce::String effect, previous, next, name;
        std::vector<topology::Connection> reordered;
        struct RemovedInsert
        {
            juce::String section;
            int slot = -1, stripPosition = -1, layerPosition = -1;
            juce::var state, node;
            juce::Array<juce::var> edges;
        };
        std::optional<RemovedInsert> removed;
        juce::var parallelBaseline;
        bool parallelRetiresSum = false;
        bool parallelMove = false;
        juce::String parallelDryLane;
        juce::String anchor;
        bool recordUndo = false;
        juce::String firstEffect;
        bool returnToProgramme = false;
        std::optional<MixerTargetOwner> undoFromEditor;
        std::optional<MixerTargetOwner> addFromSystem;
        uintptr_t starterFader = 0;
    };
    bool liveInsertTargetCurrent(const LiveInsertSplice&) const;
    bool applyLiveParallelUndo(const LiveInsertSplice&, const juce::File&, juce::var);
    void captureLiveInsertChange(LiveInsertSplice, bool undo);
    void rememberLiveOwner();
    void rememberLiveCabinet();
    std::optional<LiveInsertSplice> liveInsertUndo, pendingInsertChange;
    bool mixerTargetInFlight = false;
    std::optional<size_t> mixerTargetActive;
    uint64_t mixerTargetWaitAt = 0;
    std::optional<bool> mixerSaveRequest;
    uint64_t mixerSaveStarted = 0;
    bool ensureLiveEditorHost();
    enum class EditorExit { navigation, inspection, cabinet };
    void closeLiveEditor(EditorExit = EditorExit::navigation);
    void setEditorDestination(EditorDestination);
    void setLiveEditorExpanded(bool);
    void returnFromLiveEditor(EditorDestination);
    void pollLiveEditor();
    void repaintLiveMachineCaption();
    void retireLiveEditor();
    hifi::LookAndFeel theme;
    EditorFaceCache<juce::uint32> workspacePlate, frontMeterWell;
    ListeningFrontArt frontPlate;
    ListeningFace listeningFace = ListeningFace::instrument;
    ListeningPanelSwitch faceToggle;
    bool detailedConnection = false, rackToolsOpen = false;
    ListeningReadout frontStatus;
    ListeningDeviceKey frontDevice;
    juce::Rectangle<int> lastWorkspaceBounds;
    ListeningFrontArt listeningCabinetSurface;
    bool firstSetupOnInterface = false;
    juce::String highlightedConnectionStep;
    enum class DeviceChoice { inlinePair, automatic, manual };
    DeviceChoice deviceChoice = DeviceChoice::inlinePair;
    juce::TextButton deskManualPair;
    hifi::SettingsPlate settingsCabinetSurface;
    const bool developerControlsEnabled;
    const bool managesAppearance;
    hifi::Skin appearanceSkin = hifi::currentSkin();
    hifi::FinishSelector appearanceButton;
    bool appearanceChangeReady() const;
    bool setAppearance(hifi::Skin, bool persist = true);
    PanelTooltip tooltips{this, 650};
    InputDeviceSelector source;
    juce::ComboBox mode, period, reserve, prefill;
    uint32_t prefillLabelRate = 0;
    OutputDeviceSelector output;
    juce::ComboBox asioDriver, asioLeft, asioRight;
    juce::ComboBox asioInputLeft, asioInputRight;
    juce::TextButton asioProbe{juce::String::fromUTF8("查询所选 ASIO 驱动")};
    juce::Label asioNativeFormat;
    std::vector<AsioDriverInfo> asioDrivers;
    AsioOutputInfo asioInfo;
    std::wstring selectedAsioDriver, probedAsioDriver;
    int asioRate = 0, asioFrames = 0;
    uint32_t asioLeftChannel = 0, asioRightChannel = 1;
    uint32_t asioInputLeftChannel = 0, asioInputRightChannel = 1;
    std::function<bool(const std::wstring&, AsioOutputInfo&, std::string&)> asioProbeQuery = AsioOutput::probe;
    std::function<bool(const std::wstring&, AsioOutputInfo&, std::string&)> asioInputProbeQuery = AsioOutput::probeWithInputs;
    DecoratedMenuSelector rate, oversampling;
    PopupComboBox sampleFormat;
    DeviceSetupDisplay deviceSetupDisplay{{&source, &output, &mode, &rate, &sampleFormat, &period}};
    juce::TextButton inputReceptionControl, inputRateControl;
    GlobalMuteHotkey globalMuteHotkey;
    hifi::SettingsSwitch globalMuteOption{juce::String::fromUTF8("全局静音快捷键")};
    juce::ComboBox globalMuteChordChoice;
    hifi::SettingsSwitch stayInTray{juce::String::fromUTF8("关闭窗口后继续运行")};
    juce::ToggleButton startupReserve{juce::String::fromUTF8("保留启动缓冲（实验）")};
    // Session-only opt-in: never exported as a listening preference.
    juce::ToggleButton clockTracking{juce::String::fromUTF8("设备时钟跟踪（实验）")};
    hifi::SettingsSwitch dither{juce::String::fromUTF8("整数输出抖动 · TPDF")};
    hifi::SettingsSwitch highQualitySrc{juce::String::fromUTF8("精密采样率转换 · 预览")};
    juce::Label srcPlanReadout, srcPlanHelp;
    juce::TextButton refresh{juce::String::fromUTF8("刷新设备")}, sessionButton{juce::String::fromUTF8("会话 / 预设")}, start{juce::String::fromUTF8("启动处理")};
    juce::TextButton presetUndoButton{juce::String::fromUTF8("撤销切换")};
    juce::TextButton programmeInsertUndoButton{juce::String::fromUTF8("撤销添加")};
    juce::TextButton programmeActions{juce::String::fromUTF8("预设 ⋯")};
    juce::TextButton firstStartAction;
    juce::TextButton mixerButton{juce::String::fromUTF8("声路工作台")};
    juce::TextButton workspaceSystem{juce::String::fromUTF8("系统输出")},
        workspaceNodes{juce::String::fromUTF8("节点")}, workspaceMixer{juce::String::fromUTF8("混音台")};
    juce::TextButton signalButton{juce::String::fromUTF8("测量")};
    juce::TextButton soundSettings{juce::String::fromUTF8("设置")};
    bool advancedSettingsOpen = false;
    SettingsSection settingsSection = SettingsSection::devices;
    bool bufferDetailsOpen = false;
    juce::Range<int> settingsEndpointBand = hifi::SettingsBands{true}.endpoints(false);
    juce::TextButton settingsDevices{juce::String::fromUTF8("设备与缓冲")},
        settingsProcessing{juce::String::fromUTF8("处理与转换")}, settingsApplication{juce::String::fromUTF8("应用偏好")};
    juce::TextButton bufferDetails{juce::String::fromUTF8("缓冲细项  ▸")};
    juce::TextButton livePeriod;
    juce::TextButton liveRatePicker;
    juce::TextButton liveEncodingPicker;
    juce::TextButton liveModePicker;
    juce::TextButton livePrefillPicker;
    juce::TextButton quickPrefill;
    juce::TextButton liveReservePicker;
    juce::TextButton deviceTiming;
    juce::TextButton processingPreset{juce::String::fromUTF8("选择效果预设  ▾")};
    struct DeviceReadout : juce::Label
    {
        void paint(juce::Graphics&) override;
    };
    struct QueueHistory
    {
        struct Sample { juce::int64 uptime; double ms; };
        std::array<Sample, 48> history{};
        size_t count = 0;
        uint64_t owner = 0;
        uint32_t pid = 0;
        int hz = 0, target = 0, period = 0;
        bool converted = false;
        juce::String range;
        bool observe(const RouteProcess::Snapshot&, bool valid);
    };
    struct QueueReadout final : DeviceReadout, QueueHistory
    {
        void observe(const RouteProcess::Snapshot& state, bool valid)
        {
            if (QueueHistory::observe(state, valid)) repaint();
        }
        void paint(juce::Graphics&) override;
    } inputQueueDisplay;
    struct RackTiming
    {
        juce::Component::SafePointer<SignalCabinet::TimingButton> button;
        MixerTargetOwner owner;
        Workspace origin = Workspace::system;
        QueueHistory history;
        uint64_t revision = 0, lastReading = 0;
        int originalPrefill = 0, trialPrefill = 0;
        bool stale = false;
    };
    std::optional<RackTiming> rackTiming;
    void refreshRackTiming();
    DeviceReadout inputModeDisplay, inputRateDisplay, inputEncodingDisplay, stopPolicyReadout;
    DeviceReadout outputModeDisplay, outputRateDisplay, outputEncodingDisplay, outputPeriodDisplay;
    juce::TextButton monitorMute{juce::String::fromUTF8("输出静音")};
    struct ReferenceSelector final : juce::TextButton
    {
        using juce::TextButton::TextButton;
        enum class Contact { toggle, processed, reference, cancel };
        Contact intent = Contact::toggle;
        bool startedOnReference = false;
        Contact contactAt(int x) const noexcept;
        void mouseDown(const juce::MouseEvent&) override;
        void mouseDrag(const juce::MouseEvent&) override;
        void mouseUp(const juce::MouseEvent&) override;
        bool keyPressed(const juce::KeyPress&) override;
    } monitorReference{juce::String::fromUTF8("原声对照")};
    class MatchButton final : public juce::TextButton
    {
    public:
        MatchButton();
        juce::Button& optionsButton() { return options; }
        void showOptions(bool show)
        {
            if (options.isVisible() == show) return;
            options.setVisible(show);
            resized();
            repaint();
        }
    private:
        void focusOfChildComponentChanged(FocusChangeType) override;
        void resized() override;
        class OptionsButton final : public juce::Button
        {
        public:
            OptionsButton();
        private:
            void paintButton(juce::Graphics&, bool highlighted, bool pressed) override;
        } options;
    } monitorMatch;
    juce::Label monitorMatchStatus;
    MonitorPeakDisplay monitorPeaks;
    struct CabinetMotion final : private juce::Timer
    {
        explicit CabinetMotion(SystemControlView& desk) : owner(desk) {}
        ~CabinetMotion() override { stopTimer(); owner.monitorPeaks.setResizing(nullptr); }
        void sheetResized(juce::Rectangle<int> previous);
        bool inMotion() const { return isTimerRunning(); }
        MovingMonitorGlass glass;
    private:
        void timerCallback() override;
        void setResizing(bool moving);
        SystemControlView& owner;
        juce::Rectangle<int> target;
        hifi::Skin skin{};
    } cabinetMotion{*this};
    std::optional<control::Op> displayedMatchOperation;
    std::optional<uint32_t> displayedAuditionLane;
    control::RmsMatchView displayedMatchResult{};
    uint32_t displayedMatchMetric = 0;
    DWORD displayedMatchWorker = 0;
    uint64_t displayedMatchWorkerCreated = 0;
    juce::TextButton monitorQuieter{"-1 dB"}, monitorLouder{"+1 dB"};
    // Each editor command briefly locks the monitor. Retain both engraved
    // scales for this desk, never the moving pointer, focus or signal ring.
    std::shared_ptr<MeteredSlider::SharedPaintCache> monitorScales =
        std::make_shared<MeteredSlider::SharedPaintCache>([](const juce::LookAndFeel& look)
        { return typeid(look) == typeid(hifi::LookAndFeel); });
    MeteredSlider monitorGain;
    uint64_t monitorMeterRevision = UINT64_MAX;
    bool monitorGainAccessible = true;
    juce::Label monitorNumber;
    std::function<bool(const juce::String&)> monitorNumberAction();
    std::function<bool(const juce::String&)> monitorNumberCommit;
    juce::TextButton setupButton{juce::String::fromUTF8("教程")};
    juce::TextButton listeningSetup{juce::String::fromUTF8("听音配置")};
    juce::TextButton saveButton{juce::String::fromUTF8("保存当前处理")};
    juce::TextButton newButton{juce::String::fromUTF8("新建处理链")}, editButton{juce::String::fromUTF8("编辑处理链")};
    juce::Label sessionLabel, chainSummary, sourceActivity, outputActivity;
    struct PlaybackReadout final : ListeningReadout
    {
        struct PathKey final : juce::TextButton
        {
            void paintButton(juce::Graphics&, bool over, bool down) override;
            juce::String getTooltip() override;
            bool keyPressed(const juce::KeyPress& key) override
            {
                if (isEnabled() && !key.getModifiers().isAnyModifierKeyDown()
                    && (key.isKeyCode(juce::KeyPress::spaceKey) || key.isKeyCode(juce::KeyPress::returnKey)))
                { triggerClick(); return true; }
                return juce::TextButton::keyPressed(key);
            }
        } path;
        const juce::BorderSize<int> originalBorder = getBorderSize();
        void resized() override
        {
            juce::Label::resized();
            path.setBounds(getLocalBounds());
        }
        void offerPath(bool show);
    } defaultIngress;
    ProgrammeReadout programmeReadout;
    ProgrammeReadout::Data savedProgramme;
    ListeningFeedback feedback;
    bool recoveryInHeader = false;
    enum class InputSignal { unavailable, waiting, present };
    struct SignalActivity
    {
        InputSignal update(const RouteProcess::Snapshot&, bool running, const char* endpoint, const char* started, const char* counter, uint64_t now);
        juce::String endpointId;
        DWORD owner = 0;
        uint64_t created = 0, revision = 0, updatedAt = 0, signalAt = 0, activeSince = 0;
        juce::int64 frames = 0;
        bool baseline = false, confirmed = false;
    } inputActivity, renderActivity, beforeEncodingActivity;
    InputSignal inputSignal = InputSignal::unavailable, outputSignal = InputSignal::unavailable;
    DWORD inputPeakOwner = 0, inputPeakWorker = 0;
    uint64_t inputPeakOwnerCreated = 0, inputPeakWorkerCreated = 0, inputPeakRevision = 0, inputPeakNow = 0, inputPeakHoldUntil = 0;
    juce::String savedChainCaption, savedChainDetail;
    juce::TextButton soundRecovery{juce::String::fromUTF8("Windows 声音面板")};
    juce::TextButton systemConnect{juce::String::fromUTF8("输入接线…")};
    juce::TextButton inputPairPlayback{juce::String::fromUTF8("配对播放端")};
    SystemWiringPanel::PlayerButton repeatPlayer{juce::String::fromUTF8("重接播放器")};
    juce::TextButton inspectPlayback{juce::String::fromUTF8("检查播放器去向")};
    juce::TextButton inputActions{juce::String::fromUTF8("输入  ⋯")};
    DefaultOutputLease defaultLease;
    bool holdDirectOutput = false;
    bool firstConnectionPending = false;
    PendingDefaultRecovery pendingDefaultRecovery;
    juce::var heldResumeLaunch;
    juce::String heldResumeConfiguration;
    std::function<PendingDefaultRecovery(const juce::File&)> defaultRecoveryQuery = findPendingDefaultRecovery;
    bool defaultRecoveryInProgress = false;
    bool ownLeaseRecoveryScanPending = false;
    std::wstring takeoverTarget, takeoverCapture;
    juce::String takeoverSourceMode = "capture";
    struct SystemOutputBinding { juce::String capture, target, physical, sourceMode = "capture"; };
    std::optional<ConnectionGuide::PlayerPlayback> boundPlaybackPath(const SystemOutputBinding&,
        const OrdinaryPlaybackDefaults&, const juce::var* activeLease) const;
    std::optional<SystemOutputBinding> pendingSystemOutput, lastSystemOutput;
    juce::String lastWasapiListeningOutput;
    juce::String disconnectedListeningOutput;
    struct OutputReturnRequest
    {
        int mode, rate, period;
        OutputSampleFormat format;
    };
    std::optional<OutputReturnRequest> disconnectedListeningRequest;
    std::optional<SystemOutputBinding> manualInputPlayback;
    std::optional<SystemOutputBinding> processingOnlyInputPlayback;
    struct PreparedSystemWiring
    {
        SystemOutputBinding binding;
        juce::String configuration;
        uint64_t revision = 0;
        DWORD owner = 0;
        uint64_t ownerCreated = 0;
        std::optional<OutputCapacity> outputCapacity;
        bool existingInputOnly = false;
        bool playbackChanged = false;
        std::optional<OrdinaryPlaybackDefaults> playbackAtPreparation;
    };
    struct PreparedPlaybackConfirmation
    {
        DWORD routePid = 0;
        uint64_t routeCreated = 0;
        OrdinaryPlaybackDefaults playback;
        PreparedSystemWiring wiring;
    };
    std::optional<PreparedPlaybackConfirmation> preparedPlaybackConfirmation;
    std::optional<PreparedSystemWiring> preparedSystemWiring;
    std::optional<PreparedSystemWiring> processingOnlyRestartWiring;
    juce::String wiringPlaybackTarget;
    bool systemWiringRequiresPreparation = false;
    bool returnAfterPreparedWiring = false; // Ephemeral GUI intent, never a route policy or preference.
    WiringRepair wiringRepair = WiringRepair::none;
    std::optional<OutputOptions> wiringRateAlternative;
    std::vector<OutputOptions> wiringCheckedRates;
    int wiringBufferAlternative = 0;
    uint32_t wiringOutputBufferShortage = 0;
    struct ReserveListenChoice
    {
        OrdinaryPlaybackDefaults playback;
        WiringStart intent;
        uint32_t outputRate;
    };
    std::optional<ReserveListenChoice> wiringReserveListen;
    juce::String wiringRepairNotice;
    uint64_t wiringRepairRevision = 0;
    bool settingsReturnToWiring = false;
    bool ingressHelpReturnToWiring = false;
    bool wiringReturnToMeasurements = false;
    struct SourceSetupPair { RenderEndpoint playback; bool manual = false, current = false; };
    SourceSetupPair sourceSetupPair(bool systemActive) const;
    juce::String inputTestTarget() const;
    juce::String inputTestBinding() const;
    juce::String inputTestContinuationBinding() const;
    bool inputTestResultForCurrentRoute() const;
    bool inputTestResultCurrent(uint64_t now) const;
    void toggleInputTest(InputTestSignal::Pattern pattern = InputTestSignal::Pattern::both);
    void pollInputTest();
    juce::TextButton inputTestButton{juce::String::fromUTF8("停止测试音")};
    juce::TextButton inputTestStart{juce::String::fromUTF8("测试输入")};
    InputTestSignal inputTest;
    InputTestSignal::Pattern inputTestPattern = InputTestSignal::Pattern::both;
    uint64_t inputTestUiGeneration = 0; // Local menu intent; never an audio/process identity.
    juce::String inputTestOwnerBinding, inputTestDestination;
    uint64_t inputTestStartRevision = 0;
    uint64_t inputTestReadbackRevision = 0, inputTestReadbackDeadline = 0;
    uint64_t inputTestInitialMeterRevision = 0;
    uint64_t inputTestResultUntil = 0;
    juce::String inputTestResultCaption, inputTestResultDetail;
    bool inputTestOutputConfirmed = false, inputTestOutputReversed = false, inputTestResultRecalled = false;
    bool inputTestCleanTone = false;
    bool inputTestHighPeak = false;
    std::array<juce::int64, 2> inputTestStartFrames{};
    juce::int64 inputTestStartToneFrames = -1;
    juce::int64 inputTestStartRenderToneFrames = -1;
    juce::int64 inputTestStartRenderStereoEnd = -1;
    juce::int64 inputTestStartObservedFrames = -1, inputTestStartPeakFrames = -1, inputTestStartDiscontinuities = -1;
    juce::int64 inputTestStartConcealedFrames = -1;
    InputTestSignal::Snapshot inputTestObserved;
    struct SystemRecoveryEpoch
    {
        SystemOutputBinding binding;
        juce::var baseline;
        juce::String settings;
        juce::File selectedSession;
        DWORD routePid = 0;
        uint64_t routeCreated = 0, deadline = 0;
    };
    std::optional<SystemRecoveryEpoch> systemRecoveryEpoch;
    bool systemRecoveryEnabled = false, systemRecoveryRequested = false, systemRecoveryRetry = false;
    juce::var systemRecoveryLaunch;
    std::function<juce::var()> systemRecoveryRoleQuery = querySystemRecoveryRoles;
    std::function<juce::var()> systemRecoveryStatusQuery = [this] { return defaultLease.status(); };
    std::function<bool()> systemRecoveryLeaseClosedQuery = [this] { return defaultLease.canClose(); };
    std::function<bool(const juce::var&)> systemRecoveryTerminalQuery = [this](const juce::var& baseline)
    { return defaultLease.systemRecoveryRestored(baseline); };
    std::function<void()> systemRecoveryReadyAction = [this] { startStop(true); updateControls(); };
    uint64_t systemOutputBindingRevision = 0;
    AudioRecovery::ExclusiveBacklogTrend outputBacklogTrend;
    struct OutputBacklogStop { DWORD processId; uint64_t ownerCreated, bindingRevision; };
    std::optional<OutputBacklogStop> outputBacklogStop;
    std::function<void()> systemOutputReadyAction = [this]
    {
        if (!ownsRoute()) startStop(); else pollSystemOutput();
        updateControls();
    };
    void pollLoginConnection(uint64_t now);
    uint64_t loginConnectionDeadline = 0, loginConnectionNextCheck = 0;
    bool loginConnectionFailed = false;
    juce::String leaseNotice;
    bool takeoverRequested = false, takeoverAttempted = false, leaseStopPending = false;
    EndpointNotifications endpointNotifications;
    bool endpointChangesPending = false;
    bool renderCatalogFailed = false;
    bool endpointDeviceListChangesPending = false;
    uint64_t endpointRefreshAt = 0;
    bool defaultRolesPending = false;
    uint64_t defaultRolesRefreshAt = 0;
    std::function<DefaultRenderEndpoints()> defaultRoleQuery = queryDefaultRenderEndpoints;
    std::function<bool()> openSoundSettingsAction = [] { return juce::Process::openDocument("control.exe", "mmsys.cpl"); };
    std::function<bool()> openVolumeMixerAction = [] { return juce::Process::openDocument("ms-settings:apps-volume", {}); };
    std::vector<AudioEndpoint> endpoints;
    std::function<int32_t(std::vector<RenderEndpoint>&)> liveRenderQuery = listRenderEndpoints;
    std::wstring rememberedSource, rememberedOutput;
    EndpointFlow rememberedSourceFlow = EndpointFlow::render;
    int rememberedRate = 0, rememberedPeriod = 0;
    bool exclusiveInput = false;
    bool stereoDownmix = false;
    bool inputPcm24In32 = false;
    uint32_t inputPeriodFrames = 0;
    uint32_t inputSampleRate = 0; // 0 keeps the legacy Windows mix-rate request.
    std::function<InputOptions(const std::wstring&, uint32_t, bool)> exclusiveInputQuery = queryExclusiveInputOptions;
    std::function<InputOptions(const std::wstring&, EndpointFlow, bool)> sharedInputQuery =
        [](const std::wstring& id, EndpointFlow flow, bool downmix)
        { return downmix ? queryStereoDownmixInputOptions(id, flow) : queryInputOptions(id, flow); };
    // Ephemeral, explicit integration diagnostics; never stored in listening preferences.
    uint32_t diagnosticTraceSeconds = 0;
    bool recordNextTransportTiming = false;
    juce::File measuredPrefillDirectory;
    juce::String measuredPrefillRequest;
    DefaultRenderEndpoints defaultOutputs;
    InputOptions inputOptions;
    OutputOptions options;
    std::wstring outputDeviceFormatId;
    EndpointDeviceFormat outputDeviceFormat;
    std::vector<OutputOptions> rateOptions;
    const juce::File selectedPlaybackData;
    juce::File session, stateRoot, routeDirectory, routeSessionAtStart;
    juce::File listeningRoutes() const;
    juce::File quietBackgroundFaultRoute; // Power-requested stop remains quiet after wake.
    juce::var savedProcessingSession;
    double preparedProcessingBaseRate = 0;
    int preparedProcessingFactor = 0;
    bool preparedOutputUnwired = false;
    DWORD processingWorkerPid = 0, processingOwnerPid = 0;
    uint64_t processingWorkerCreated = 0, processingOwnerCreated = 0;
    juce::File recoverySession;
    bool systemSuspended = false;
    bool automaticRecovery = false, recoveryArmed = false, recoveryAttempted = false;
    uint64_t recoveryDue = 0;
    juce::String recoveryBinding;
    bool manualWasapiRoute = false;
    juce::String recoveryFailure;
    juce::File preferencesFile;
    juce::StringArray recentSessions;
    juce::StringPairArray recentSceneTitles;
    bool restoringPreferences = false;
    struct LiveEditorHost
    {
        NativeAuthoringHost slot;
        uintptr_t pendingFader = 0;
        int minimumPanelHeight = 0;
        bool awaitingFirstHeight = false;
        HANDLE worker = nullptr;
        DWORD workerPid = 0, routePid = 0;
        uint64_t workerCreated = 0, routeCreated = 0;
        // Some native editors take seconds to tear down during their first
        // redraws. A quick fold can share the measurement parking mechanism.
        // Time starts at first admission, never on each fold or reopen.
        uint64_t admittedChild = 0, foldDeadline = 0;
        bool folded = false;
        void releaseHold()
        {
            folded = false;
            slot.endInspection();
        }
        bool foldedChildReady() const
        {
            return folded && GetTickCount64() < foldDeadline && slot.parkedChildReady(admittedChild, workerPid);
        }
        ~LiveEditorHost() { if (worker) CloseHandle(worker); }
    };
    // Reverse member destruction reclaims the exact route Job before either
    // current or retired native parent slots are destroyed.
    std::unique_ptr<LiveEditorHost> liveEditorHost;
    std::vector<std::unique_ptr<LiveEditorHost>> retiredEditorHosts;
    RouteProcess route;
    NativeAuthoringHost authoringHost;
    bool embeddedCabinet = false, surfaceAccepted = false;
    hifi::ControlMotion rackWake;
    bool wakingRack = false;
    juce::String openingSubject;
    RouteProcess authoring;
    RouteProcess::Snapshot authored;
    juce::File authoringDirectory;
    bool authoringOutcomeHandled = true;
    WorkerControlClient controls;
    std::optional<juce::VBlankAttachment> returnFrame;
    juce::TimedCallback signalMeterTimer{[this] { refreshSignalMeters(); }};
    bool servicingLifecycle = false;
    std::unique_ptr<WorkerMixer> mixer;
    CabinetContextViewport mixerViewport;
    MachineDrawerDivider liveEditorDivider;
    MachineDrawerCabinetState liveEditorCabinetState;
    int liveEditorCabinetHeight = -1;
    bool followLivePanelHeight = true;
    juce::Rectangle<int> liveEditorBounds;
    juce::TextButton mixerReturn{juce::String::fromUTF8("返回监听")};
    juce::TextButton editorReturn, editorReplace{juce::String::fromUTF8("更换")};
    juce::TextButton editorAppend{juce::String::fromUTF8("+ 添加效果")};
    juce::TextButton editorUndoAdd{juce::String::fromUTF8("撤销添加")};
    struct EditorBypassButton final : juce::TextButton
    {
        using juce::TextButton::TextButton;
        void paintButton(juce::Graphics&, bool, bool) override;
    } editorBypass{juce::String::fromUTF8("效果旁通")};
    juce::TextButton liveMachinePrevious{juce::String::fromUTF8("‹")}, liveMachineNext{juce::String::fromUTF8("›")};
    EffectOrderKeys liveEffectKeys;
    PopupComboBox liveMachineChoice;
    juce::Component::SafePointer<juce::CallOutBox> editorSearch;
    LiveMachineRail liveMachineRail{*this};
    AuditionStatusReadout liveAuditionStatus;
    juce::Label liveEditorLatency;
    struct EditorSizeButton final : juce::TextButton
    {
        void paintButton(juce::Graphics&, bool, bool) override;
    } liveEditorExpand;
    juce::String liveEditorCaption, liveEditorIssue;
    bool liveEditorPanel = false, liveEditorAccepted = false, liveEditorClosePending = false;
    EditorDestination editorDestination = EditorDestination::cabinet;
    uint32_t liveEditorLane = 0, liveEditorSlot = 0;
    bool mixerOpen = false;
    bool preferFirstEffectDraft = false;
    bool mixerTopologyReadAttempted = false;
    std::pair<DWORD, uint64_t> programmeTopologyAttempted{};
    juce::File mixerDirectory;
    DWORD mixerOwner = 0;
    uint64_t mixerOwnerCreated = 0;
    DWORD mixerWorker = 0;
    uint64_t mixerWorkerCreated = 0;
    struct CabinetReturn
    {
        bool pending = false, committed = false;
        bool cancelToProgramme = false;
        bool appendFromProgramme = false;
        juce::String addingFromSystem;
        uintptr_t starterFader = 0;
        bool openFullLibrary = false;
        bool keepUserWorkspace = false;
        juce::File directory;
        DWORD owner = 0, worker = 0;
        uint64_t ownerCreated = 0, workerCreated = 0, graphSequence = 0, reboundCreated = 0;
        juce::String generation;
        uint64_t topologyEpoch = 0;
        juce::Point<int> outer;
        WorkerMixer::ViewState view;
        juce::String draftMixerChannel, starterEffect, firstSlotId, appliedStarter, parallelMoveEffect, replacementEffect;
        juce::String insertSearch;
        juce::File replacementBaseline;
        juce::String returnEditor;
        EditorLayoutChoice returnEditorLayout;
        EditorDestination editorDestination = EditorDestination::cabinet;
        bool openParallelEffect = false;
        juce::var parallelBaseline;
        std::vector<topology::Connection> parallelBaseRoutes;
        std::optional<std::vector<juce::String>> previousMixerChannels;
        std::optional<std::vector<topology::Connection>> appendBase;
        bool directEdit = false;
        juce::String reveal;
        std::optional<LiveInsertSplice> directUndo;
        std::vector<topology::Connection> expectedOrder;
    } cabinetReturn;
    std::unique_ptr<SignalInspectorPanel> signalInspector;
    std::unique_ptr<SourceSetupPanel> sourceSetup;
    std::unique_ptr<SystemWiringPanel> systemWiring;
    enum class Inspection { none, source, signal, wiring };
    Inspection inspection = Inspection::none;
    juce::TextButton inspectionReturn{juce::String::fromUTF8("返回监听")};
    RouteProcess::Snapshot observed;
    std::unique_ptr<juce::FileChooser> chooser;
    std::unique_ptr<EqTextFilePreview> eqTextPreview;
    std::unique_ptr<EqTextPastePanel> eqTextPaste;
    uint64_t eqTextPasteRequest = 0;
    std::unique_ptr<juce::FileChooser> eqTextChooser;
    std::unique_ptr<juce::FileChooser> exportChooser;
    std::unique_ptr<juce::DocumentWindow> liveExportChooser;
    std::unique_ptr<juce::FileChooser> setupChooser;
    bool sessionExportPending = false, bufferPreparing = false;
    uint64_t sessionExportRequest = 0;
    struct LiveSessionExport
    {
        WorkerControlClient::SaveResult save;
        juce::File directory, captured;
        DWORD owner = 0;
        uint64_t ownerCreated = 0;
        juce::String generation;
        juce::MemoryBlock bytes;
    };
    std::optional<LiveSessionExport> liveSessionExport;
    std::function<void()> liveExportReadyAction = [this] { chooseSessionExport(); };
    bool eqTextImportPending = false, sessionFilePending = false;
    uint64_t sessionFileRequest = 0;
    juce::String notice;
    bool closing = false, outcomeSaved = false, snapshotAccepted = false;
    bool stopAfterControls = false;
    uint64_t controlStopAt = 0;
    uint64_t handledSaveSequence = 0;
    uint64_t handledSaveCreated = 0;
    DWORD handledSavePid = 0;
    enum class GraphFlow { idle, closingEditors, closingInsertEditor, capturing, capturingInsertChange, editing, handoff };
    GraphFlow graphFlow = GraphFlow::idle;
    bool runningCreateNew = false, authoringForRunning = false;
    struct RetainedStoppedDraft
    {
        juce::File route, directory;
        DWORD pid = 0;
        uint64_t created = 0;
    };
    std::optional<RetainedStoppedDraft> retainedStoppedDraft;
    juce::File supersededStoppedRoute;
    bool retainedStoppedDraftCurrent() const;
    bool draftDelaysDirectPlayback() const;
    bool retainLiveDraftAtManualStop();
    int runningOversampling = 0; // Intent only; consumed after this capture's verified receipt.
    uint64_t graphEditStarted = 0, pendingGraphSequence = 0;
    juce::File pendingGraphSession;
    juce::File runningSessionFile;
    enum class LiveUndoAction { presetSwitch, effectReplacement };
    struct PresetSwitchIntent
    {
        juce::File candidate;
        bool undo = false;
        LiveUndoAction action = LiveUndoAction::presetSwitch;
    };
    struct PresetUndo
    {
        juce::var previous;
        juce::File directory;
        DWORD owner = 0;
        uint64_t created = 0, sequence = 0;
        LiveUndoAction action = LiveUndoAction::presetSwitch;
    };
    std::optional<PresetSwitchIntent> presetSwitchIntent;
    std::optional<PresetUndo> pendingPresetUndo, livePresetUndo;
    size_t unconfirmedAtStop = 0;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SystemControlView)
};
}
