#pragma once
#include "PanelTooltip.h"
#include "ControlLevelMeter.h"
#include "audio/PluginLibrary.h"
#include "audio/Engine.h"
#include "HifiLookAndFeel.h"
#include "EditorFaceCache.h"
#include "audio/SpatialIr.h"
#include "MachineDrawer.h"
#include "MachinePicker.h"
#include "audio/GraphicEqDesign.h"
#include <array>
#include <string_view>

namespace aura
{
class EqTextFilePreview;
class EqTextPastePanel;
class Skin final : public hifi::LookAndFeel
{
  public:
    Skin();
    void drawButtonBackground(juce::Graphics &, juce::Button &, const juce::Colour &, bool, bool) override;
    void drawButtonText(juce::Graphics &, juce::TextButton &, bool, bool) override;
    void drawLinearSlider(juce::Graphics &, int, int, int, int, float, float, float,
                          juce::Slider::SliderStyle, juce::Slider &) override;
};
class Strip;
class EditorWindow;
class MachineEditorPanel;
class DevicePanel;
class AuthoringNodeCanvas;
class RoomSceneDesigner;
class GraphicEqEditor;
class RackView final : public juce::Component, private juce::Timer, public juce::ListBoxModel
{
  public:
    explicit RackView(bool isolatedAuthoring = false, bool rememberLibrary = true);
    ~RackView() override;
    void paint(juce::Graphics &) override;
    void resized() override;
    bool keyPressed(const juce::KeyPress&) override;
    int getNumRows() override;
    void listBoxItemDoubleClicked(int, const juce::MouseEvent&) override;
    void paintListBoxItem(int, juce::Graphics &, int, int, bool) override;
    void selectedRowsChanged(int) override;
    void showAddMenu(int lane);
    void editSlot(int lane, int slot, bool retainUndo = false, std::optional<MachineOpeningPointer> opening = {},
                  bool returnToSystem = false);
    std::function<void()> machineNavigationAction(const juce::String& id);
    void deleteSlot(int lane, int slot);
    void deleteLane(int lane);
    void duplicateLane(int lane);
    void moveSlot(int lane, int slot, int delta);
    void showSlotActions(int lane, int slot);
    bool applyExternalSidechainChoice(int lane, int slot, bool enabled, uint64_t revision);
    void relinkSlotNow(int lane, int slot, const PluginRecord&);
    void setMissingSlotExcludedNow(int lane, int slot, bool excluded);
    void mutateGraph(const std::function<void()> &);
    juce::String undoLastStructureEdit();
    bool canUndoStructure() const noexcept;
    void clearStructureUndo(bool retainRouting = false, const juce::String& tunedEndpoint = {});
    bool applyOutputProtectionChoice(int choice);
    void rebuild();
    void audioSettings();
    void startStop();
    void startScan(const juce::File &);
    void startFolderDiscovery(const juce::File &);
    void startScans(const juce::Array<juce::File> &, const juce::var& discovery = {});
    void cancelScans();
    juce::var scanReport() const;
    juce::String screenshot(const juce::File &);
    juce::var uiTests();
    static juce::var authoringNodePreview(const juce::File& evidenceDirectory, const juce::File& replacementSession = {});
    static juce::var offlineMachineChecks(const juce::File& evidenceDirectory);
    static juce::var compactMachineDrawerChecks(const juce::File& evidenceDirectory);
    static juce::var installedDrawerChecks(const juce::File& session);
    static juce::var drawerNavigationChecks(const juce::File& evidenceDirectory);
    static juce::var fixedTerminalPersistenceChecks(const juce::File& evidenceDirectory);
    static juce::var headphoneProfileChecks(const juce::File& evidenceDirectory);
    static juce::var listeningProfileChecks(const juce::File& evidenceDirectory);
    static juce::var usabilityChecks(const juce::File& evidenceDirectory);
    static juce::var mixerUsabilityChecks(const juce::File& evidenceDirectory);
    static juce::var authoringRefreshChecks(const juce::File& evidenceDirectory);
    static juce::var directInsertWorkflowChecks(const juce::File& evidenceDirectory);
    static juce::var nodeControlHierarchyChecks(const juce::File& evidenceDirectory);
    static juce::var newMachineCameraChecks(const juce::File& evidenceDirectory);
    static juce::var insertDisclosureChecks(const juce::File& evidenceDirectory);
    static juce::var mixerReadabilityChecks(const juce::File& evidenceDirectory);
    static juce::var rasterCostProfile(const juce::File& evidenceDirectory);
    juce::String openAuthoringSession(const juce::File&);
    juce::var finishAuthoring(juce::String& error, bool saveChanges);
    void dismissPassivePickerForCancel();
    bool hasUnappliedCurveDraft() const noexcept;
    void requestAuthoringExit();
    bool authoringBusy() const noexcept { return activityDepth != 0 || scanBusy || pluginImportPending || irImportPending || eqImportPending || bool(machinePicker) || bool(authoringConsent); }
    bool authoringSurfaceCanResize() const noexcept;
    // Last presentation request wins until consent opens. A consent choice
    // owns its original action; later navigation must be requested again.
    void requestNodesOrMixer(bool mixer, uint64_t token = 0, bool chooseFirstEffect = false);
    uint64_t workspaceRequestResult() const noexcept { return completedWorkspaceRequest; }
    bool authoringMixerView() const noexcept;
    void setWorkspaceNavigationExternal(bool);
    bool isAuthoring() const noexcept { return isolated; }
    std::function<void(bool, const juce::String&)> onAuthoringFinish;
    std::function<bool()> onReturnToSystem;
    Engine engine;
    PluginLibrary library;
    juce::String notice = "Choose an audio route to get started.";
    juce::String input, output, backend;
    double requestedRate = 48000;
    int requestedBlock = 256;
    // These requests describe the base/output clock. Machine factories use
    // the whole-chain clock and the same bounded capacity as ProcessGraph.
    double requestedProcessingRate() const noexcept { return requestedRate * engine.getOversamplingFactor(); }
    void updateEqEditorPreviewRate();
    int requestedProcessingBlock() const noexcept
    {
        return requestedBlock < 1 || requestedBlock > ProcessGraph::maxFrames ? 0
            : juce::jmin(requestedBlock * engine.getOversamplingFactor(), ProcessGraph::maxFrames);
    }
    Skin skin;
    juce::TextButton start{"START ENGINE"}, settings{"Audio setup"}, save{"Save"}, load{"Open"},
        addBus{"+ Parallel bus"}, importPlugin{juce::String::fromUTF8("+ 导入插件")}, protect{juce::String::fromUTF8("峰值保护 · 开")};
    juce::TextButton savePreset{juce::String::fromUTF8("存为预设")};
    juce::TextButton cancelStarter{juce::String::fromUTF8("取消添加…")};
    juce::TextButton undoStructure{juce::String::fromUTF8("撤销编排")};
    juce::TextButton rackMenu{juce::String::fromUTF8("操作  ▾")};
    void showRackMenu();
    juce::TextEditor search;
    juce::ListBox pluginList;
    juce::Viewport viewport;
    juce::Viewport masterViewport;
    juce::Component board;
    std::vector<std::unique_ptr<Strip>> strips;
    std::vector<std::unique_ptr<EditorWindow>> editors;
    std::unique_ptr<juce::FileChooser> chooser;
    std::unique_ptr<juce::ChildProcess> scanner;
    juce::File scanOutput;
    juce::uint32 scanStarted = 0;
    bool scanBusy = false;
    bool discoveringFolder = false;
    juce::Array<int> filtered;
    int selectedPlugin = -1;
    std::unique_ptr<juce::DialogWindow> settingsWindow;
    juce::TextButton scanResultsButton{juce::String::fromUTF8("导入结果")};
    std::unique_ptr<juce::DialogWindow> scanResultsWindow;

  private:
    friend class SessionAuthoring;
    juce::var captureAuthoringSnapshot(juce::String& error);
    void commitAuthoringSnapshot();
    juce::Component* foreignEditorContent() const noexcept;
    static void speakerAnglePreviewChecks(const juce::File&, const std::function<void(const char*,bool)>&, const std::function<bool()>&);
    static void curveAuthoringChecks(const juce::File&, const std::function<void(const char*,bool)>&, const std::function<bool()>&);
    friend juce::var runAuthoringUndoTests();
    friend juce::var runMatrixIrHeadroomEditorTests(const juce::File&);
    friend class AuthoringNodeCanvas;
    std::unique_ptr<MachineEditorPanel> machineEditor;
    std::unique_ptr<MachinePicker> machinePicker;
    uint64_t machinePickerGeneration = 0;
    void revealListeningControl(const juce::String& instanceId, const MachinePicker::Choice&);
    void showMachinePicker(const juce::String& context, bool includeIr, std::function<void(MachinePicker::Choice)>,
        bool includeEq = false, std::function<void()> cancelled = {}, const juce::Array<PluginRecord>& imported = {});
    using PluginImportReturn = std::function<void(const juce::Array<PluginRecord>&, const juce::String&)>;
    void showLocalPluginFiles(LocalPluginFiles, PluginImportReturn);
    void showHeadphoneProfiles(const juce::String& context, std::function<void(MachinePicker::Choice)> selected,
        const juce::String& previousQuery, const juce::String& previousCaption, PluginImportReturn back);
    PluginImportReturn capturePluginImportReturn(const juce::String& context, bool includeIr, std::function<void(MachinePicker::Choice)>,
        bool includeEq, std::function<void()> cancelled);
    void rememberMachinePickerImport(const juce::String& context, bool includeIr, std::function<void(MachinePicker::Choice)>,
        bool includeEq, std::function<void()> cancelled = {});
    void returnAfterPluginImport(juce::Array<PluginRecord> imported = {}, const juce::String& summary = {});
    PluginImportReturn pluginImportReturn;
    uint64_t machineEditorGeneration = 0;
    std::unique_ptr<juce::AlertWindow> authoringConsent;
    uint64_t authoringConsentGeneration = 0;
    void clearAuthoringConsent();
    bool applyOpenCurveDraft();
    bool confirmCurveDraftDiscard(std::function<void(uint64_t, uint64_t)> continuation,
        std::function<void()> declined = {}, bool saving = false);
    void finishWorkspaceRequest(uint64_t token, bool accepted);
    bool refuseUnappliedCurveDraftChange();
    void mutateGraphImpl(const std::function<void()>&, const GraphicEqEditor* applyingCurve = nullptr);
    void closeMachineEditor(bool returnRackFocus = false, const juce::String& channel = {});
    MeteredSlider cabinetGain;
    juce::TextButton cabinetMute{juce::String::fromUTF8("静音")};
    void showAuthoringNodes(bool show);
    juce::Rectangle<int> authoringCabinetBounds(bool keepProtectionRail = false) const;
    bool foldsOutputProtection() const;
    bool protectionInHeader() const;
    void serviceWorkspaceRequest();
    bool nodeActionReady(int lane, int slot, uint64_t revision) const;
    bool renameChannel(const juce::String& id, const juce::String& expected, const juce::String& name, uint64_t revision);
    bool renameMachine(const juce::String& id, const juce::String& expected, const juce::String& name, uint64_t revision);
    void addBuiltinToLane(int lane, const juce::String& id, uint64_t revision);
    void toggleSlotBypass(int lane, int slot, uint64_t revision);
    void placeMachine(int lane, int slot, int destination, int boundary, uint64_t revision);
    void showLaneActions(int lane, uint64_t revision);
    bool missingPluginRepairReady(int lane, int slot, uint64_t revision, const juce::String& id) const;
    void showMissingPluginRepair(int lane, int slot);
    bool machineReplacementTarget(int lane, int slot, uint64_t revision, const juce::String& id) const;
    void showMachineReplacement(int lane, int slot, bool offerVariants = true, std::function<void()> cancelled = {});
    bool changeColourQuality(int lane, int slot, uint64_t revision, const juce::String& id, int factor);
    bool changeEqPhase(int lane, int slot, uint64_t revision, const juce::String& id, const char* targetBuiltin);
    enum class ReplacementTuning { defaults, colour, equalizer, shelf };
    bool adoptMachineReplacement(int lane, int slot, uint64_t revision, const juce::String& id,
                                 std::unique_ptr<Slot>, ReplacementTuning = ReplacementTuning::defaults);
    juce::String adoptCurveEdit(int lane, int slot, uint64_t revision, uint64_t generation, const juce::String& id,
                               GraphicEqEditor*, const GraphicEqCurve&, GraphicEqDesign::PhaseMode);
    CabinetContextViewport nodeViewport;
    MachineDrawerDivider machineDivider;
    MachineDrawerCabinetState machineCabinetState;
    int machineCabinetHeight = -1;
    juce::String machineEditorId;
    juce::String starterPreviewMachine;
    bool showingStarterPreview() const noexcept;
    juce::String draftActionHint() const;
    std::unique_ptr<AuthoringNodeCanvas> nodeCanvas;
    juce::TextButton nodesTab{juce::String::fromUTF8("组合效果")}, mixTab{juce::String::fromUTF8("混合与音量")},
        fitNodes{juce::String::fromUTF8("适应画面")};
    bool authoringNodesVisible = true, fitNodeCanvas = false;
    bool workspaceRequestPending = false, requestedMixerWorkspace = false;
    bool requestedFirstEffect = false, liveAuthoringDraft = false;
    bool initialParallelEffect = false, initialOfflineRepair = false;
    juce::String initialMixerChannel, initialStarterEffect, initialParallelMove, initialSavedBuiltin, initialReplacementEffect;
    juce::String initialInsertSearch;
    juce::String initialSavedInstance;
    bool initialLocateOnly = false;
    juce::String initialVoicingControl, initialVoicingPhrase, firstListeningChoice, afterListeningInsert;
    bool focusedPanel = false;
    bool initialFullLibrary = false;
    bool saveAsPresetRequested = false;
    uint64_t requestedWorkspaceToken = 0, completedWorkspaceRequest = 0;
    struct Activity { explicit Activity(RackView& owner) : rack(owner) { ++rack.activityDepth; } ~Activity() { --rack.activityDepth; } RackView& rack; };
    struct StructureUndo
    {
        juce::String before, after, insertedSlot, insertedChannel;
        ProcessGraph::RestoreRequirements required;
        uint64_t revision = 0;
        bool matches(const juce::String& current) const;
    };
    std::unique_ptr<StructureUndo> structureUndo;
    struct RoutingUndo
    {
        std::vector<ProcessGraph::RouteConnection> before, after;
        std::vector<ProcessGraph::RouteEndpoint> endpoints;
        std::vector<const void*> processors;
        std::vector<bool> laneOutputs;
        bool explicitBefore = true, redo = false;
        uint64_t revision = 0;
    };
    std::unique_ptr<RoutingUndo> routingUndo;
    juce::String editRouting(const std::vector<ProcessGraph::RouteConnection>&);
    bool routingUndoMatches() const;
    bool canRedoRouting() const noexcept;
    juce::String redoLastRoutingEdit();
    void refreshStructureUndoControl();
    std::vector<const void*> routingProcessorIdentities() const;
    bool captureUndoState(juce::String&, juce::String&);
    ProcessGraph::RestoreRequirements undoRequirements() const;
    bool validSlot(int lane, int slot) const;
    bool validLane(int lane) const;
    bool validCreationLane(int lane) const;
    void revealNewMachine(const juce::String& id);
    bool isolated = false, authoringFinished = false;
    EditorFaceCache<bool> authoringFace;
    bool externalWorkspaceNavigation = false;
    int activityDepth = 0;
    uint64_t graphRevision = 0;
    juce::StringArray timerPaintState;
    bool irImportPending = false;
    bool eqImportPending = false;
    std::unique_ptr<EqTextFilePreview> eqFilePreview;
    std::unique_ptr<EqTextPastePanel> eqPastePanel;
    uint64_t eqPasteRequest = 0;
    std::unique_ptr<juce::FileChooser> eqChooser;
    void importEqText(const juce::String& anchor, uint64_t revision,
                      GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase, int requestedPort = -1);
    void pasteEqText(const juce::String& anchor, uint64_t revision, int requestedPort = -1);
    void showEqTextPaste(const juce::String& anchor, uint64_t revision, const juce::String&, int requestedPort = -1);
    juce::String adoptEqText(const juce::String& anchor, uint64_t revision, std::string_view text, const juce::String& title,
                             GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase, int requestedPort = -1);
    bool persistLibrary = true, pluginImportPending = false, scanCancelled = false, scanTimedOut = false;
    struct ScanItem
    {
        juce::File file;
        juce::String status = "queued", error;
        int pluginCount = 0;
        bool launched = false, success = false;
    };
    std::vector<ScanItem> scanItems;
    juce::Array<PluginRecord> scannedForImportReturn;
    juce::Array<int> scanQueue;
    int currentScan = -1, scanSelectedCount = 0, scanDuplicateCount = 0, scanRejectedCount = 0,
        scanLaunchedCount = 0, scanSuccessCount = 0, scanFailureCount = 0, scanCancelledCount = 0,
        scanPluginCount = 0;
    std::unique_ptr<juce::FileChooser> pluginChooser;
    juce::Label sessionTitle;
    PanelTooltip tooltips{this, 650};
    juce::String scanPersistenceError, lastScanSummary;
    juce::var lastScanReport;
    juce::var folderDiscovery;
    void scanNext();
    void completeScan(int pluginCount, const juce::String& error, bool cancelled = false);
    void finishScans();
    void showImportResults();
    std::unique_ptr<juce::FileChooser> irChooser;
    std::unique_ptr<juce::DialogWindow> irDetailsWindow;
    std::unique_ptr<RoomSceneDesigner> roomDesigner;
    juce::Component::SafePointer<juce::Component> roomPreviousFocus;
    void closeRoomDesigner();
    juce::String irInsertTargetError(const juce::String& anchor, uint64_t revision, int requestedPort = -1) const;
    juce::String insertConfiguredIr(const juce::String& anchor, uint64_t revision, std::unique_ptr<Slot>, int requestedPort = -1);
    void showRoomDesigner(int lane, int slot, uint64_t revision, const juce::String& anchor = {}, const juce::String& replacementId = {}, int requestedPort = -1);
    bool adoptIrAsset(int lane, int slot, uint64_t revision, const IrAsset&, const juce::String& anchor = {}, const juce::String& replacementId = {}, int requestedPort = -1);
    void importIr(int lane, int slot = -1, const juce::String& anchor = {}, std::function<bool()> targetValid = {}, const juce::String& replacementId = {}, int requestedPort = -1);
    void chooseIrFile(int lane, int slot, uint64_t revision, bool pair, const juce::File& left = {}, bool independent = false, bool separateMono = false, const juce::String& anchor = {}, const juce::String& replacementId = {}, int requestedPort = -1);
    bool adoptIrFiles(int lane, int slot, uint64_t revision, const juce::File& left,
                      const juce::File& right, bool pair, bool independent = false, bool separateMono = false, const juce::String& anchor = {}, const juce::String& replacementId = {}, int requestedPort = -1);
    void showIrDetails(int lane, int slot);
    juce::String irDetails(int lane, int slot, juce::String* processingSummary = nullptr) const;
    juce::var matrixIrUiTests();
    void timerCallback() override;
    void showOutputProtectionMenu();
    juce::PopupMenu outputProtectionChoices(int firstId) const;
    void refreshOutputProtectionControl();
    void refreshFilter();
    void addImportedPlugin(int lane, const PluginRecord&);
    void import();
    void showImportMenu(bool resumeMenu = false);
    void importFolder();
    enum class CurveSave { confirmDraft, includeDraft };
    void saveSession(bool asPreset = false, CurveSave curveSave = CurveSave::confirmDraft,
                     const juce::String& appliedStarter = {});
    void loadSession();
    void copyLaneNow(int lane);
    void transferSlotNow(int lane, int slot, int target, bool createParallel = false);
    void closeEditors();
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(RackView)
};
} // namespace aura
