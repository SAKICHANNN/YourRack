#include "Engine.h"

namespace aura
{
Engine::~Engine()
{
    stop();
}
juce::Array<juce::AudioIODeviceType *> Engine::deviceTypes()
{
    // The isolated rack edits a stopped graph. Register device and MIDI
    // listeners only when the development rack actually needs the devices.
    if (!enumerator)
        enumerator = std::make_unique<juce::AudioDeviceManager>();

    juce::Array<juce::AudioIODeviceType *> out;
    for (auto *t : enumerator->getAvailableDeviceTypes())
        if (t->getTypeName().startsWith("Windows Audio"))
        {
            t->scanForDevices();
            out.add(t);
        }
    return out;
}
void Engine::audioDeviceIOCallbackWithContext(const float *const *i, int ni, float *const *o, int no, int n,
                                              const juce::AudioIODeviceCallbackContext &)
{
    process(i, ni, o, no, n);
}
void Engine::audioDeviceAboutToStart(juce::AudioIODevice *)
{
    running = true;
}
void Engine::audioDeviceStopped()
{
    running = false;
}
void Engine::audioDeviceError(const juce::String &)
{
    deviceFailed = true;
    running = false;
}
juce::String Engine::start(const juce::String &backend, const juce::String &input, const juce::String &output,
                           double sr, int block)
{
    stop();
    deviceFailed = false;
    deviceError.clear();
    clipped = false;
    if (input.isEmpty() || output.isEmpty())
        return "Choose a capture input and a physical output first.";
    if (input == output)
        return "Input and output must be separate endpoints.";
    if (input.containsIgnoreCase("CABLE") && output.containsIgnoreCase("CABLE"))
        return "Virtual-cable input and output may form a feedback loop. Choose a physical output.";
    if (input.startsWithIgnoreCase("Loopback ") && output.startsWithIgnoreCase("Playback ") &&
        input.fromFirstOccurrenceOf(" ", false, false) == output.fromFirstOccurrenceOf(" ", false, false))
        return "A hardware loopback cannot be sent back to its matching playback pair.";
    for (auto *type : deviceTypes())
        if (type->getTypeName() == backend)
        {
            device.reset(type->createDevice(output, input));
            break;
        }
    if (!device)
        return "The selected audio endpoint is no longer available.";
    juce::BigInteger ins, outs;
    ins.setRange(0, juce::jmin(2, device->getInputChannelNames().size()), true);
    outs.setRange(0, juce::jmin(2, device->getOutputChannelNames().size()), true);
    if (ins.isZero() || outs.countNumberOfSetBits() != 2)
    {
        stop();
        return "A capture input and a stereo output are required.";
    }
    const auto error = device->open(ins, outs, sr, block);
    if (error.isNotEmpty())
    {
        stop();
        return error;
    }
    auto preparedError = prepare(device->getCurrentSampleRate(), device->getCurrentBufferSizeSamples());
    if (preparedError.isNotEmpty())
    {
        stop();
        return preparedError;
    }
    selectedBackend = backend;
    selectedInput = input;
    selectedOutput = output;
    device->start(this);
    if (!device->isPlaying())
    {
        stop();
        return "The audio device failed to start.";
    }
    return {};
}
void Engine::stop()
{
    if (device)
    {
        device->stop();
        device->close();
        device.reset();
    }
    ProcessGraph::stop();
}
} // namespace aura
