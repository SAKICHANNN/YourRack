#pragma once
#include "PanelTooltip.h"
#include "EditorFaceCache.h"
#include "audio/ParametricEqProcessor.h"
#include "HifiLookAndFeel.h"
#include "ControlLevelMeter.h"
#include <optional>

namespace aura
{
// Native control surface; the curve describes target parameters at the
// prepared rate, not a live analyser or a measurement of a listening system.
class ParametricEqEditor final : public juce::AudioProcessorEditor, private juce::Timer,
    private juce::AudioProcessorParameter::Listener, private juce::AsyncUpdater
{
public:
    explicit ParametricEqEditor(ParametricEqProcessor&);
    ~ParametricEqEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
    void mouseMove(const juce::MouseEvent&) override;
    void mouseExit(const juce::MouseEvent&) override;
    bool keyPressed(const juce::KeyPress&) override;
    juce::String screenshot(const juce::File&);
    juce::String saveProfile(const juce::File&, bool draft = false);
    juce::String loadProfile(const juce::File&);
    juce::String equalizerApoText() const;
    juce::String exportApoProfile(const juce::File&);
    juce::String reserveHeadroom();
    void setPreviewSampleRate(double rate);
    void setPhaseChangeAction(std::function<void(const char*)> action) { phaseChangeAction = std::move(action); }
private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    friend juce::var parametricEqEditorLayoutChecks(const juce::File&);
    template<class Base = juce::Slider> class ParameterSlider final : public Base
    {
    public:
        bool keyPressed(const juce::KeyPress& key) override
        {
            // JUCE arrow nudges omit slider drag notifications. Bracket them
            // like mouse/text/accessibility edits so the host and history see
            // one complete gesture. Modified keys still bubble normally.
            if (!key.getModifiers().isAnyModifierKeyDown()
                && (key == juce::KeyPress::upKey || key == juce::KeyPress::downKey
                    || key == juce::KeyPress::leftKey || key == juce::KeyPress::rightKey))
            {
                if (gestureOpen) return juce::Slider::keyPressed(key);
                const juce::Slider::ScopedDragNotification gesture(*this);
                return juce::Slider::keyPressed(key);
            }
            return juce::Slider::keyPressed(key);
        }
    private:
        void startedDragging() override { gestureOpen = true; juce::Slider::startedDragging(); }
        void stoppedDragging() override { juce::Slider::stoppedDragging(); gestureOpen = false; }
        bool gestureOpen = false;
    };
    class BandControls;
    class InfoRegion final : public juce::Component, public juce::SettableTooltipClient {};
    void timerCallback() override;
    void handleAsyncUpdate() override;
    void selectBand(int);
    void showActions();
    bool canChangePhase() const;
    int currentPhaseChoice() const;
    std::function<void(const char*)> phaseChangeAction;
    juce::Rectangle<int> bandBounds() const;
    void updateLinearInformation();
    void restoreAppliedTuning();
    juce::Rectangle<float> plot() const;
    double displayRate() const;
    struct BandHit { int index; juce::Point<float> centre; };
    std::optional<BandHit> bandAt(juce::Point<float>, float radius) const;
    int widthBandAt(juce::Point<float>) const;
    void endDrag();
    void updateProbe(juce::Point<float>);
    void refreshProbe();
    struct ResponseKey
    {
        EqSettings settings;
        double rate = 48000;
        juce::Rectangle<float> area;
        bool operator==(const ResponseKey&) const = default;
    };
    struct ResponsePresentation
    {
        ResponseKey curve;
        bool rateKnown = false, prepared = false;
        int latency = 0;
        juce::String caption;
        std::optional<EqSettings> applied;
        bool operator==(const ResponsePresentation&) const = default;
    };
    ResponseKey responseKey() const;
    static bool buildResponsePath(const ResponseKey&, juce::Path&);
    bool refreshResponseCurve();
    bool refreshResponsePresentation();
    juce::Rectangle<int> responseScreenBounds() const;
    enum class ProfileAction { load, save, exportApo, saveDraft };
    void chooseProfile(ProfileAction);
    using HistoryState = std::array<float, 14>;
    HistoryState historyState() const;
    void parameterValueChanged(int, float) override;
    void parameterGestureChanged(int, bool) override;
    void syncHistory();
    void discardHistory();
    void updateHistoryControls();
    void stepHistory(bool redo);
    void switchTuning(int);
    void copyTuning();
    ParametricEqProcessor& effect;
    double previewRate = 48000.0;
    const bool linear;
    hifi::LookAndFeel theme;
    PanelTooltip tooltips{this, 600};
    std::array<std::unique_ptr<BandControls>, 5> bands;
    std::array<juce::TextButton, 5> bandSelectors;
    int selectedBand = -1;
    bool detailed = false;
    juce::TextButton detailView;
    void showDetails(bool);
    void arrangeControls();
    void highlightBand(int);
    struct PlateKey
    {
        bool details, linear;
        double sampleRate;
        bool operator==(const PlateKey&) const = default;
    };
    EditorFaceCache<PlateKey> plate;
    juce::TextButton actions{juce::String::fromUTF8("预设 ⋯")};
    ParameterSlider<MeteredSlider> preamp;
    std::unique_ptr<juce::SliderParameterAttachment> preampAttachment;
    juce::TextButton flat{"FLAT / RESET"};
    juce::TextButton headroom{juce::String::fromUTF8("预留余量")};
    juce::TextButton load{"LOAD EQ"}, save{"SAVE EQ"};
    juce::TextButton exportApo{"EXPORT APO"};
    juce::TextButton undoEq{juce::String::fromUTF8("撤销")}, redoEq{juce::String::fromUTF8("重做")};
    juce::TextButton compareA{"A"}, compareB{"B"}, copyTuningButton{"COPY A > B"};
    std::vector<HistoryState> undoStates, redoStates;
    std::optional<HistoryState> gestureStart;
    uint32_t historyGestures = 0;
    bool restoringHistory = false;
    std::atomic<uint64_t> foreignHistoryChanges{0};
    uint64_t seenForeignHistoryChanges = 0;
    std::unique_ptr<juce::FileChooser> profileChooser;
    juce::String profileNotice;
    juce::Label probeReadout;
    InfoRegion phaseInformation, linearInformation;
    juce::TextButton restoreApplied;
    juce::String linearCaption, linearDetail;
    std::optional<ResponseKey> cachedResponseKey;
    juce::Path responseCurve;
    bool responseClipped = false;
    std::optional<ResponseKey> appliedResponseKey;
    juce::Path appliedResponseCurve;
    bool appliedResponseClipped = false;
    // Timer observations are independent of paint: a meter-only damage clip
    // must never consume a pending curve/status invalidation.
    std::optional<ResponsePresentation> observedResponsePresentation;
    float probePosition = -1;
    int probeWidthBand = -1;
    juce::Point<float> probePoint{-1, -1};
    int dragging = -1;
    juce::Point<float> dragOffset;
    float dragStartFrequency = 0;
    float dragStartGain = 0;
};
}
