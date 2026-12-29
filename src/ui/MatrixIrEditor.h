#pragma once
#include "ControlLevelMeter.h"
#include "IrResponseView.h"
#include "audio/MatrixIrProcessor.h"
#include <atomic>
#include <limits>

namespace aura
{
class MatrixIrEditor final : public juce::AudioProcessorEditor, private juce::Timer, private juce::AudioProcessorParameter::Listener
{
public:
    explicit MatrixIrEditor(MatrixIrProcessor&);
    ~MatrixIrEditor() override;
    void resized() override;
    void paint(juce::Graphics&) override;
    bool supportsResponsiveLayout() const noexcept { return !responseShown; }
    // Only the stopped authoring owner supplies this action. Worker editors
    // retain their default read-only response asset controls.
    void setReplacementAction(std::function<void()> replace);
    void setSpeakerAngleAction(std::function<void(int)> select);
private:
    void refreshComparison();
    void compareDry();
    void showResponse(bool);
    void rebuildSpeakerFace();
    void reserveHeadroom();
    void refreshHeadroom();
    int faceCompression() const noexcept { return juce::jlimit(0, 62, 522 - getHeight()); }
    int faceHeaderShift() const noexcept { return (22 * faceCompression() + 31) / 62; }
    void timerCallback() override { refreshComparison(); refreshHeadroom(); }
    void parameterValueChanged(int, float) override { mixChanges.fetch_add(1, std::memory_order_relaxed); }
    void parameterGestureChanged(int, bool) override {}
    MatrixIrProcessor& effect;
    juce::RangedAudioParameter* mixParameter = nullptr;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> mixChanges{0};
    uint64_t recallGeneration = 0;
    float recallMix = 0;
    bool recallAvailable = false;
    hifi::LookAndFeel theme;
    bool virtualSpeakers = false, roomModel = false, responseShown = false;
    juce::Point<int> faceSize{880, 522};
    int speakerAngle = 0;
    juce::Image speakerFace;
    IrResponseView response;
    juce::Slider mix; MeteredSlider trim;
    juce::TextButton dry{"DRY / 0%"}, wet{"IR / 100%"};
    juce::TextButton responseButton;
    juce::TextButton replaceButton;
    juce::TextButton angleButton;
    juce::TextButton headroomButton;
    juce::String headroomNotice;
    double displayedHeadroomBound = std::numeric_limits<double>::quiet_NaN();
    float displayedTrim = 0;
    std::function<void(int)> angleAction;
    std::unique_ptr<juce::SliderParameterAttachment> mixAttachment;
    std::unique_ptr<juce::SliderParameterAttachment> trimAttachment;
};
}
