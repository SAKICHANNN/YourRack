#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "transport/LoopbackProbeProcess.h"

namespace aura
{
class DigitalLoopbackPanel final : public juce::Component, private juce::Timer
{
public:
    DigitalLoopbackPanel();
    ~DigitalLoopbackPanel() override;
    std::function<bool()> canOperate;
    std::function<juce::File()> currentSavedRack;
    std::function<void(bool)> onActivityChanged;
    void setRecordRoot(const juce::File&);
    void refreshAvailability();
    bool active() const noexcept { return process.active(); }
    void requestStop();
    void paint(juce::Graphics&) override;
    void resized() override;
private:
    enum Mode { direct = 1, savedFile, currentRack };
    friend juce::var runLoopbackPanelChecks(const juce::File&, const juce::var&);
    void query();
    void chooseRack();
    void measure();
    void launch(bool measuring);
    void timerCallback() override;
    void invalidate();
    void loadInspection();
    bool loadMeasurement();
    bool usesRack() const noexcept { return mode.getSelectedId() != direct; }
    juce::ComboBox driver, inputL, inputR, outputL, outputR, mode;
    juce::TextButton readChannels, run, records, rackFile;
    juce::Label currentRackName;
    juce::ToggleButton connected;
    juce::StringArray driverIds;
    LoopbackProbeProcess process;
    juce::File root, runDirectory, selectedRack, displayedCurrentRack, rackSnapshot;
    std::unique_ptr<juce::FileChooser> chooser;
    juce::var inspection;
    juce::String status, rateText, rackSnapshotHash;
    std::array<int, 2> lag{};
    std::array<int, 2> returnLag{};
    int preparedPdc = 0, excludedMachines = 0;
    bool measuring = false, qualified = false, announced = false;
    bool blockedByPlayback = false;
    juce::String lastPanelStatus;
};
juce::var runLoopbackPanelChecks(const juce::File&, const juce::var&);
}
