#pragma once
#include "PanelTooltip.h"
#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <memory>
#include <vector>
#include <atomic>
#include <array>
#include <functional>
#include <optional>
#include "HifiLookAndFeel.h"
#include "EditorFaceCache.h"
#include "ReadoutChange.h"
#include "PanelSwitch.h"
#include "audio/CompressorKernel.h"
#include "GraphicEqPhaseControl.h"
#include "audio/QShelfKernel.h"
#include "audio/StereoObservation.h"

namespace aura
{
// Editor-only attachments. No DSP ownership or audio device operations here.
class BuiltinEditor final : public juce::AudioProcessorEditor, private juce::Timer, private juce::AudioProcessorParameter::Listener
{
public:
    explicit BuiltinEditor(juce::AudioProcessor&);
    ~BuiltinEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;
    juce::String screenshot(const juce::File&);
    void setColourQualityAction(std::function<void(int)>);
    std::optional<float> colourReturnMix();
    void restoreColourReturnMix(float);
    void setShelfPhaseAction(std::function<void(GraphicEqDesign::PhaseMode)>);
    bool supportsResponsiveBasicLayout() const noexcept;
    bool supportsResponsiveOutputLayout() const noexcept;
    bool supportsResponsiveColourLayout() const noexcept;
    bool supportsResponsiveCompressorLayout() const noexcept;
    bool supportsResponsiveSpectralLayout() const noexcept;
private:
    class Knob;
    class FocusControl;
    class ProtectionControl;
    void timerCallback() override;
    void refreshLevelMatch();
    void refreshPeakHold();
    void refreshPanelReadings();
    void refreshDialTargets();
    juce::String colourDelayText() const;
    juce::String limiterDelayText() const;
    float limiterReductionDb() const;
    void paintOutput(juce::Graphics&);
    struct LampReading
    {
        juce::String text;
        bool emphatic;
        bool operator==(const LampReading&) const = default;
    };
    LampReading colourMixReading() const;
    LampReading limiterPeakReading() const;
    struct StereoReading
    {
        bool observed, fresh, validSignal, validCorrelation;
        double left, right, correlation;
        bool operator==(const StereoReading&) const = default;
    };
    StereoReading stereoReading() const;
    ReadoutChange<CompressorSettings> compressorCurve;
    ReadoutChange<juce::String> compressorValue, colourDelay, colourMatch, limiterDelay;
    ReadoutChange<LampReading> limiterPeak, colourMix;
    ReadoutChange<StereoReading> stereoOutput;
    ReadoutChange<float> stereoWidth, limiterReduction;
    ReadoutChange<hifi::Skin> panelSkin;
    void refreshSpectralDisplay();
    void refreshComparison();
    void refreshToneComparison();
    void refreshSpectralAdvanced();
    void refreshSpectralStart();
    bool applySpectralStart(int);
    int currentSpectralStart() const;
    void showSpectralStartMenu();
    juce::String saveSpectralProfile(const juce::File&);
    juce::String loadSpectralProfile(const juce::File&);
    void chooseSpectralProfile(bool saving);
    juce::String spectralProfileNotice;
    friend juce::var runBuiltinEditorTests(const juce::File&);
    friend juce::var colourEditorLayoutChecks(const juce::File&);
    friend juce::var compressorEditorLayoutChecks(const juce::File&);
    friend juce::var spectralEditorLayoutChecks(const juce::File&);
    friend juce::var spectralPaintChecks(const juce::File&);
    struct SpectralObservation
    {
        std::array<float, 64> cutDb{};
        float sampleRate = 0, maximum = 0;
        uint64_t frames = 0;
    };
    struct SpectralPaintState
    {
        std::array<float, 17> parameters{};
        std::array<float, 64> cutDb{};
        float sampleRate = 0, maximum = 0, scale = 1;
        bool observed = false, available = false, current = false, prepared = false;
        bool advanced = false, comparisonReturn = false, focusFocused = false, protectionFocused = false;
        bool focusDragging = false, protectionDragging = false;
        int protectionEdge = 0, mode = 0, latency = 0;
        hifi::Skin skin = hifi::Skin::analog;
        juce::Rectangle<int> bounds;
        juce::String notice;
        bool operator==(const SpectralPaintState&) const = default;
    };
    enum SpectralDamage : unsigned { spectralNone = 0, spectralBand = 1, spectralReduction = 2,
        spectralFocusRegion = 4, spectralFull = 8 };
    double spectralNow() const;
    SpectralObservation spectralObservation() const;
    SpectralPaintState spectralPaintState(const SpectralObservation&, double now) const;
    unsigned spectralPaintDamage(const SpectralPaintState&, const SpectralPaintState&) const;
    juce::RectangleList<int> spectralDamageRegions(unsigned) const;
    std::optional<SpectralPaintState> observedSpectralPaint;
    // A deterministic GUI clock seam for the focused component checks only.
    std::optional<double> spectralTimeForChecks;
    struct SpectralLayout
    {
        juce::Rectangle<int> title, start, details, compareA, compareB, copy;
        std::array<juce::Rectangle<int>, 13> controls;
        std::array<juce::Rectangle<int>, 3> groups;
        juce::Rectangle<int> summary, band, bandTitle, bandScope, reduction, reductionTitle, reductionMaximum, reductionStatus;
        juce::Rectangle<int> protectToggle, protectValue, focus, focusTitle, focusValue, note, dry, restore, difference, listening;
        juce::Rectangle<float> bandPlot, reductionPlot, focusPlot;
    };
    SpectralLayout spectralLayout() const;
    struct SpectralFrequencyTick
    {
        int x = 0;
        const char* text = nullptr;
        juce::Rectangle<int> label;
    };
    static std::array<SpectralFrequencyTick, 5> spectralFrequencyTicks(juce::Rectangle<float> plot, double top);
    void paintSpectral(juce::Graphics&);
    struct CompressorLayout
    {
        juce::Rectangle<int> title, reduction, reductionTitle, reductionValue, detector, plot, plotTitle, plotScope, note;
        juce::Rectangle<float> transfer;
        std::array<juce::Rectangle<int>, 8> controls;
    };
    CompressorLayout compressorLayout() const;
    juce::String compressorReductionText() const;
    void paintCompressor(juce::Graphics&);
    struct ColourLayout
    {
        juce::Rectangle<int> title, qualityLabel, quality, latency, controls, rms, measure, apply, match, matchScope;
        juce::Rectangle<int> dry, restore, mix, note, compareA, compareB, copy;
    };
    ColourLayout colourLayout() const;
    void paintColour(juce::Graphics&);
    struct ReductionGrid
    {
        double top = 0;
        bool detailed = false;
        bool operator==(const ReductionGrid&) const = default;
    };
    EditorFaceCache<ReductionGrid> reductionGrid;
    void paintSpectralDisplay(juce::Graphics&);
    void paintSpectralGroups(juce::Graphics&);
    void paintSpectralFocus(juce::Graphics&);
    struct ShelfResponse
    {
        QShelfSettings settings;
        double preparedRate = 0;
        juce::Rectangle<float> area;
        double rate() const { return preparedRate > 0 ? preparedRate : 48000.; }
        double corner() const { return std::min(double(settings.frequencyHz), .45 * preparedRate); }
        juce::Point<float> point() const;
        bool operator==(const ShelfResponse&) const = default;
    };
    struct ShelfTransition
    {
        double delayMs = -1;
        bool pending = false, unapplied = false;
        bool operator==(const ShelfTransition&) const = default;
    };
    ShelfResponse shelfResponse() const;
    ShelfTransition shelfTransition() const;
    void refreshShelfPresentation();
    void paintShelfResponse(juce::Graphics&, const ShelfResponse&);
    juce::Rectangle<int> shelfResponseBounds() const;
    static juce::Rectangle<int> shelfCornerBounds() { return {300,144,260,24}; }
    static juce::Rectangle<int> shelfTransitionBounds() { return {590,144,230,24}; }
    // A partial exposure can rebuild the path, but cannot acknowledge damage
    // for the rest of the response screen or either readout.
    std::optional<ShelfResponse> observedShelfResponse, cachedShelfResponse;
    std::optional<double> observedShelfCorner;
    std::optional<ShelfTransition> observedShelfTransition;
    std::optional<hifi::Skin> observedShelfSkin = hifi::currentSkin();
    juce::Path shelfCurve;
    bool shelfCurveValid = false, shelfCurveClipped = false;
    juce::Rectangle<float> shelfPlot() const;
    juce::Point<float> shelfPoint() const;
    void endShelfDrag();
    bool shelfDragging = false, writingShelfGroup = false;
    juce::ComboBox shelfPhase;
    std::function<void(GraphicEqDesign::PhaseMode)> shelfPhaseAction;
    juce::TextButton restoreShelf{juce::String::fromUTF8("恢复已生效设置")};
    juce::Rectangle<int> basicDisplayBounds() const;
    struct TrimReadout { float decibels; juce::String amplitude; };
    TrimReadout trimReadout() const;
    void paintTrimScale(juce::Graphics&, bool fixedLayer) const;
    using WarmthCycle = std::array<float, 193>; // One period including both endpoints.
    static const WarmthCycle& warmthInput();
    WarmthCycle warmthOutput() const;
    void paintWarmthExample(juce::Graphics&, bool fixedLayer) const;
    std::optional<double> observedHighPassRate;
    void paintHighPassResponse(juce::Graphics&);
    juce::Rectangle<float> highPassPlot() const;
    juce::Point<float> highPassPoint() const;
    double highPassRate() const;
    double highPassResponseDb(double) const;
    void endHighPassDrag();
    bool highPassDragging = false;
    void refreshStereoObservation();
    void paintStereoObservation(juce::Graphics&);
    juce::String saveStereoProfile(const juce::File&);
    juce::String loadStereoProfile(const juce::File&);
    void chooseStereoProfile(bool saving);
    juce::String saveLimiterProfile(const juce::File&);
    juce::String loadLimiterProfile(const juce::File&);
    void chooseLimiterProfile(bool saving);
    void parameterValueChanged(int, float) override { comparisonChanges.fetch_add(1, std::memory_order_relaxed); }
    void parameterGestureChanged(int, bool) override {}
    hifi::LookAndFeel theme;
    EditorFaceCache<bool> fascia;
    PanelTooltip tooltips{this, 650};
    std::vector<std::unique_ptr<Knob>> knobs;
    std::unique_ptr<FocusControl> spectralFocus;
    std::unique_ptr<ProtectionControl> spectralProtection;
    juce::TextButton protect{juce::String::fromUTF8("保护频段")};
    std::unique_ptr<juce::ButtonParameterAttachment> protectAttachment;
    juce::TextButton delta{juce::String::fromUTF8("DELTA · 监听移除的信号")};
    std::unique_ptr<juce::ButtonParameterAttachment> deltaAttachment;
    juce::TextButton dryCompare{juce::String::fromUTF8("DRY · 对齐干声")}, returnCompare{juce::String::fromUTF8("RETURN · 返回试听")};
    float comparisonMix = 1, comparisonDelta = 0;
    bool comparisonReturn = false;
    juce::TextButton toneA{"A"}, toneB{"B"}, toneCopy{"A → B"};
    juce::ComboBox colourQuality;
    std::function<void(int)> colourQualityAction;
    juce::AudioProcessorParameter* comparisonMixParameter = nullptr;
    std::atomic<uint64_t> comparisonChanges{0};
    uint64_t comparisonGeneration = 0;
    juce::TextButton fieldMono{juce::String::fromUTF8("单声道  0%")}, fieldStereo{juce::String::fromUTF8("原始宽度  100%")};
    hifi::PanelSwitch fieldSwap;
    std::unique_ptr<juce::ButtonParameterAttachment> fieldSwapAttachment;
    juce::TextButton fieldLoad{juce::String::fromUTF8("载入参数")}, fieldSave{juce::String::fromUTF8("保存参数")};
    std::unique_ptr<juce::FileChooser> fieldChooser;
    juce::String fieldProfileNotice;
    juce::TextButton limiterLoad{juce::String::fromUTF8("载入参数")}, limiterSave{juce::String::fromUTF8("保存参数")};
    std::unique_ptr<juce::FileChooser> limiterChooser;
    juce::String limiterProfileNotice;
    juce::TextButton measure{"MEASURE / RMS"}, applyMatch{"APPLY TRIM"};
    juce::TextButton peakClear{juce::String::fromUTF8("清零峰值")};
    juce::String matchNote;
    uint64_t spectralFrames = 0;
    double spectralUpdatedAt = 0;
    StereoObservation fieldObservation;
    double fieldUpdatedAt = 0;
    bool spectral = false;
    bool spectralAdvanced = false;
    juce::TextButton spectralDetails;
    juce::TextButton spectralStart;
};
juce::var runBuiltinEditorTests(const juce::File&);
}
