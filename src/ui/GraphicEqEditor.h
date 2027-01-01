#pragma once
#include "PanelTooltip.h"
#include "EditorFaceCache.h"
#include "ControlLevelMeter.h"
#include "audio/GraphicEqProcessor.h"
#include "HifiLookAndFeel.h"
#include "GraphicEqResponsePreview.h"
#include "NonModalExportPicker.h"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace aura
{
class SystemControlView;
class GraphicEqEditor final : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit GraphicEqEditor(GraphicEqProcessor&);
    ~GraphicEqEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    // Only a stopped rack owner opts in. The owner validates/prepares a replacement;
    // the editor never mutates the processor or generates an impulse.
    using CommitAction = std::function<void(GraphicEqCurve, GraphicEqProcessor::PhaseMode)>;
    void setCurveCommitAction(CommitAction);
    void setPreviewSampleRate(double rate);
    // Explicit opt-in by the live worker; stopped RackView retains its Apply
    // transaction. No phase/latency geometry changes while auditioning.
    void setLiveCurveEditing(bool);
    void finishCurveCommit(const juce::String& error);
    const GraphicEqCurve& draftCurve() const noexcept { return draft; }
    GraphicEqProcessor::PhaseMode draftPhase() const noexcept { return stagedPhase; }
    // Ephemeral faceplate context for the stopped owner's processor/editor
    // replacement. Selection is not curve state or a history operation.
    int selectedCurvePoint() const noexcept { return selectedPoint; }
    bool restoreCurvePointSelection(int index);
    bool isDetailView() const noexcept { return authoring() && detailShown; }
    void setDetailView(bool);
    bool hasUnappliedDraft() const noexcept { return bool(commitAction) && draftChanged(); }
    bool canApplyDraft() const noexcept { return applyCurve.isVisible() && applyCurve.isEnabled(); }
    bool supportsResponsiveLayout() const noexcept { return authoring(); }
    // Discard only this stopped editor's curve draft; processor tuning and
    // rack undo remain untouched. A pending Apply cannot be revoked here.
    bool discardUnappliedDraft();
    void mouseMove(const juce::MouseEvent&) override;
    void mouseExit(const juce::MouseEvent&) override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;
    bool keyPressed(const juce::KeyPress&) override;
private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    friend juce::var runLiveEqImportIntegration(SystemControlView&, const juce::File&);
    class SourceDisplay;
    struct ResponseJob;
    GraphicEqProcessor& effect;
    const std::uint64_t snapshotLifetime;
    GraphicEqResponsePreview response;
    std::shared_ptr<ResponseJob> responseJob;
    struct MixedResponse
    {
        float mix = 0, trim = 0;
        std::array<double, GraphicEqResponsePreview::points> levels{};
        double minimum = 0, maximum = 0;
        juce::Rectangle<float> plot;
        std::pair<double, double> scale{};
        juce::Path path;
    };
    mutable std::optional<MixedResponse> mixedResponse;
    MixedResponse& responseForMix() const;
    const juce::Path& appliedResponsePath(juce::Rectangle<float>, double minimum, double maximum) const;
    GraphicEqCurve savedCurve;
    GraphicEqCurve draft;
    GraphicEqProcessor::PhaseMode savedPhase, stagedPhase;
    CommitAction commitAction;
    juce::Slider frequency; MeteredSlider gain, preamp;
    juce::TextButton addPoint, deletePoint, applyCurve, resetCurve, undoCurve, redoCurve, headroom;
    juce::ComboBox phase;
    struct DraftState { GraphicEqCurve curve; GraphicEqProcessor::PhaseMode phase; int selected; };
    std::vector<DraftState> undoStates, redoStates;
    std::optional<DraftState> gestureStart;
    DraftState draftState() const { return {draft, stagedPhase, selectedPoint}; }
    struct PointMove
    {
        GraphicEqPoint point;
        bool changed, livePending, notice;
    };
    PointMove capturePointMove() const;
    void draftEdited(std::optional<DraftState> before, std::optional<PointMove> previousHandle = {});
    void pushUndo(DraftState);
    void stepHistory(bool redo);
    void clearHistory();
    juce::TextButton exportCurve, transientHeadroom;
    juce::TextButton curveTools, detailView;
    bool detailShown = false;
    void showCurveTools();
    std::unique_ptr<NonModalExportPicker> curveExportChooser;
    juce::String exportNotice;
    std::uint64_t curveExportRequest = 0;
    bool exportPending = false;
    juce::String curveTargetText() const;
    std::function<void(const juce::File&)> curveExportSelection();
    void chooseCurveExport(bool show = true);
    juce::String commitError, headroomNotice;
    void reserveHeadroom();
    bool canReserveTransientHeadroom() const;
    void reserveTransientHeadroom();
    int selectedPoint = -1;
    bool commitPending = false, graphDragging = false, axesFrozen = false, syncingControls = false;
    std::optional<juce::Point<float>> pendingGraphInsert;
    juce::Point<float> graphGrabOffset;
    static constexpr float pointHitRadius = 14.f;
    bool liveEditing = false, liveDirty = false, responseNeedsRefresh = false;
    // A new editor follows prior requests. A local target, including a failed
    // submission, stays visible until that exact target has become audible.
    bool ownsLiveDraft = false;
    // Applied response may advance while a numeric Label is still modal.
    // Follow its point array only after that input is confirmed or cancelled.
    bool deferredDraftFollow = false;
    std::uint64_t displayedAudible = 0, localDraftGeneration = 0;
    double frozenMinimum = -12, frozenMaximum = 12;
    juce::String savedTitle;
    uint32_t preparedRate = 0, previewRate = 0;
    size_t preparedTaps = 0;
    double gridErrorDb = 0, gridErrorHz = 0;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 650};
    juce::Slider mix; MeteredSlider trim;
    std::unique_ptr<juce::SliderParameterAttachment> attachment, trimAttachment;
    juce::TextButton showSource;
    juce::Viewport viewport;
    std::unique_ptr<SourceDisplay> source;
    std::uint64_t sourceGeneration = 0;
    void updateSourceDisplay();
    void fitSourceDisplay();
    bool sourceShown = false;
    float displayedMix = -1, displayedTrim = -100;
    void timerCallback() override;
    void serviceResponsePreview();
    bool authoring() const noexcept { return bool(commitAction) || liveEditing; }
    bool canEdit() const noexcept { return authoring() && !commitPending; }
    bool draftChanged() const noexcept { return draft != savedCurve || stagedPhase != savedPhase; }
    struct PanelLayout
    {
        juce::Rectangle<int> graph, status, summary, actions;
        juce::Rectangle<float> plot;
        int controlsY = 0;
        static constexpr int readingWidth = 156;
        juce::Rectangle<int> legend() const noexcept { return graph.reduced(12, 5).withTrimmedLeft(28).withHeight(18); }
        bool canFloatReading() const noexcept { return plot.getWidth() >= 160 && plot.getHeight() >= 60; }
        bool hasPointReading() const noexcept { return legend().getWidth() >= 440; }
    };
    struct GridKey
    {
        bool editing, detail, source;
        double minimum, maximum;
        bool operator==(const GridKey&) const = default;
    };
    EditorFaceCache<GridKey> face;
    PanelLayout panelLayout() const;
    juce::Rectangle<int> dragReadoutBounds(const GraphicEqPoint&) const;
    std::array<juce::Rectangle<int>, 5> dragPaintBounds(const PointMove& previous) const;
    juce::Rectangle<float> plotBounds() const;
    std::pair<double, double> plotRange() const;
    juce::Point<float> pointPosition(const GraphicEqPoint&) const;
    int hoveredPoint = -1;
    void highlightPoint(int);
    int nearestPoint(juce::Point<float>, float maximumDistance) const;
    void selectInitialPoint();
    void setSelectedPoint(double hz, double db);
    void insertPoint(double hz, double db);
    void updateDraftControls();
    void beginDraftGesture();
    void endDraftGesture();
    void submitLiveDraft();
};
}
