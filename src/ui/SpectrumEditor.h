#pragma once
#include "audio/SpectrumProcessor.h"
#include "EditorFaceCache.h"
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <optional>

namespace aura {
// Message-thread-only analysis. Values are Hann coherent-gain-corrected
// sinusoid peak amplitudes per FFT bin, not noise-band power or RMS.
class SpectrumAnalysis {
public:
    static constexpr int size = SpectrumReference::fftSize, bins = SpectrumReference::bins;
    SpectrumAnalysis();
    void clear() noexcept;
    bool append(const float*, const float*, std::size_t) noexcept;
    bool analyse();
    bool ready() const noexcept { return count == size; }
    float level(int channel, int bin) const noexcept { return levels[std::size_t(channel)][std::size_t(bin)]; }
    const SpectrumReference::Levels& measuredLevels() const noexcept { return levels; }
    bool hasSignal() const noexcept { return measuredSignal; }
private:
    juce::dsp::FFT fft{12};
    std::array<float, size> window{};
    std::array<std::array<float, size>, 2> history{};
    SpectrumReference::Levels levels{};
    std::array<float, 2 * size> work{};
    int cursor = 0, count = 0;
    double windowSum = 0;
    bool measuredSignal = false;
};

class SpectrumEditor final : public juce::AudioProcessorEditor, private juce::Timer {
public:
    struct ProbeReading {
        int bin; double frequency; float leftDb, rightDb;
        std::optional<float> leftReferenceDb, rightReferenceDb;
        std::optional<float> leftDifferenceDb, rightDifferenceDb;
    };
    explicit SpectrumEditor(SpectrumProcessor&);
    ~SpectrumEditor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void mouseMove(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseExit(const juce::MouseEvent&) override;
    std::optional<ProbeReading> probeReading() const;
    juce::String screenshot(const juce::File&);
private:
    friend juce::var runSpectrumTests(const juce::File&);
    enum class DisplayStatus { busy, held, stopped, abnormal, filling, waiting, live };
    void timerCallback() override;
    bool refresh();
    bool refreshDisplay();
    DisplayStatus displayStatus() const noexcept;
    double displayedRate() const noexcept;
    bool currentCaptureIsFresh() const noexcept;
    bool currentMeasurementIsLive() const noexcept;
    bool canRememberReference() const noexcept;
    bool rememberReference();
    void updateReferenceButtons();
    juce::Rectangle<int> screenBounds() const noexcept;
    juce::Rectangle<float> plotBounds() const;
    void updatePlotColumns(juce::Rectangle<float>, double rate, double lower, double upper);
    void buildTrace(const std::array<float, SpectrumAnalysis::bins>&, float floor, juce::Path&, juce::Path* stems) const;
    void drawPlotUnderlay(juce::Graphics&, double lower, double upper, float floor, bool showReference) const;
    SpectrumProcessor& effect;
    SpectrumAnalysis analysis;
    std::array<float, SpectrumTap::maxReadFrames> left{}, right{};
    hifi::LookAndFeel look;
    juce::TextButton hold, range, remember, clearReference;
    bool observing = false, held = false, wide = false, valid = false, abnormal = false;
    double rate = 0, updatedAt = 0;
    float probePosition = -1;
    std::uint64_t generation = 0, measurementRevision = 0;
    struct PanelKey {
        double rate;
        float floor;
        std::uint64_t revision;
        bool operator==(const PanelKey&) const = default;
    };
    EditorFaceCache<PanelKey> panel;
    DisplayStatus lastDisplayStatus = DisplayStatus::stopped;
    double lastDisplayRate = -1;
    std::uint64_t lastDisplayReference = 0, plottedReference = 0;
    juce::Rectangle<float> plottedBounds;
    double plottedRate = -1;
    float plottedFloor = 0;
    int plotColumnCount = 0;
    std::array<int, SpectrumAnalysis::bins> binColumns{};
    std::array<juce::Path, 2> currentTraces, currentStems, referenceTraces;
    std::array<int, SpectrumAnalysis::bins> columnX{};
    bool traceDirty = true;
};
}
