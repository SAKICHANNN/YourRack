#pragma once
#include "ProcessGraph.h"
#include <juce_audio_devices/juce_audio_devices.h>

namespace aura
{
// Legacy development-rack device wrapper. System DSP workers use ProcessGraph
// directly; this wrapper owns and stops callbacks before base graph teardown.
class Engine final : public ProcessGraph, public juce::AudioIODeviceCallback
{
    // Keep any device type owners alive until after the device closes.
    std::unique_ptr<juce::AudioDeviceManager> enumerator;

  public:
    ~Engine() override;
    void audioDeviceIOCallbackWithContext(const float *const *, int, float *const *, int, int,
                                         const juce::AudioIODeviceCallbackContext &) override;
    void audioDeviceAboutToStart(juce::AudioIODevice *) override;
    void audioDeviceStopped() override;
    void audioDeviceError(const juce::String &) override;
    juce::String start(const juce::String &backend, const juce::String &input, const juce::String &output,
                       double sampleRate, int block);
    void stop();
    juce::Array<juce::AudioIODeviceType *> deviceTypes();
    std::atomic<bool> deviceFailed{false};
    juce::String deviceError;
    std::unique_ptr<juce::AudioIODevice> device;
};
} // namespace aura
