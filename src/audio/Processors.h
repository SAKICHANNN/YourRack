#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <atomic>

namespace aura
{
class EffectBase : public juce::AudioProcessor
{
  public:
    EffectBase()
        : AudioProcessor(BusesProperties()
                             .withInput("Input", juce::AudioChannelSet::stereo(), true)
                             .withOutput("Output", juce::AudioChannelSet::stereo(), true))
    {
    }
    bool isBusesLayoutSupported(const BusesLayout &b) const override
    {
        return b.getMainInputChannelSet() == juce::AudioChannelSet::stereo() &&
               b.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }
    bool acceptsMidi() const override
    {
        return false;
    }
    bool producesMidi() const override
    {
        return false;
    }
    bool isMidiEffect() const override
    {
        return false;
    }
    double getTailLengthSeconds() const override
    {
        return 0;
    }
    int getNumPrograms() override
    {
        return 1;
    }
    int getCurrentProgram() override
    {
        return 0;
    }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override
    {
        return {};
    }
    void changeProgramName(int, const juce::String &) override {}
    void releaseResources() override {}
    bool hasEditor() const override
    {
        return true;
    }
    juce::AudioProcessorEditor *createEditor() override;
};

class Builtin final : public EffectBase
{
  public:
    explicit Builtin(juce::String kind) : type(std::move(kind))
    {
        if (type == "Trim")
            addParameter(amount = new juce::AudioParameterFloat("amount", "Gain (dB)", -60.0f, 18.0f, 0.0f));
        else if (type == "Warmth")
            addParameter(amount = new juce::AudioParameterFloat("amount", "Drive", 1.0f, 8.0f, 1.0f));
        else
            addParameter(amount = new juce::AudioParameterFloat(
                             "amount", "Cutoff (Hz)", juce::NormalisableRange<float>(20, 2000, 1, 0.3f), 80));
    }
    const juce::String getName() const override
    {
        return type;
    }
    void prepareToPlay(double sr, int) override
    {
        rate = sr;
        prevIn.fill(0);
        prevOut.fill(0);
        smoothing.reset(sr, 0.015);
        smoothing.setCurrentAndTargetValue(amount->get());
        responseRate.store(std::isfinite(sr) && sr > 0 ? sr : 0, std::memory_order_release);
    }
    void releaseResources() override { responseRate.store(0, std::memory_order_release); }
    // UI target-response metadata only; the existing audio recurrence is unchanged.
    double responseSampleRate() const noexcept { return responseRate.load(std::memory_order_acquire); }
    void processBlock(juce::AudioBuffer<float> &b, juce::MidiBuffer &) override
    {
        smoothing.setTargetValue(amount->get());
        for (int i = 0; i < b.getNumSamples(); ++i)
        {
            const float a = smoothing.getNextValue();
            for (int ch = 0; ch < 2; ++ch)
            {
                auto &x = b.getWritePointer(ch)[i];
                if (type == "Trim")
                    x *= juce::Decibels::decibelsToGain(a);
                else if (type == "Warmth")
                    x = std::tanh(x * a) / std::tanh(a);
                else
                {
                    float alpha =
                        static_cast<float>(rate / (rate + 2.0 * juce::MathConstants<double>::pi * a));
                    float y = alpha * (prevOut[ch] + x - prevIn[ch]);
                    prevIn[ch] = x;
                    prevOut[ch] = y;
                    x = y;
                }
            }
        }
    }
    void getStateInformation(juce::MemoryBlock &b) override
    {
        float v = amount->get();
        b.replaceAll(&v, sizeof(v));
    }
    void setStateInformation(const void *p, int n) override
    {
        if (n == sizeof(float))
        {
            float v;
            memcpy(&v, p, sizeof(v));
            if (std::isfinite(v))
                *amount = juce::jlimit(amount->range.start, amount->range.end, v);
        }
    }
    juce::String type;
    juce::AudioParameterFloat *amount{};

  private:
    double rate = 48000;
    std::atomic<double> responseRate{0};
    std::array<float, 2> prevIn{}, prevOut{};
    juce::SmoothedValue<float> smoothing;
};
} // namespace aura
