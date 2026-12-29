#include "MatrixIrProcessor.h"
#include "ui/MatrixIrEditor.h"
#include "SampleRates.h"

#include <cmath>
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace aura
{
static_assert(std::is_nothrow_move_constructible_v<IrAsset>
              && std::is_nothrow_move_assignable_v<IrAsset>,
              "Asset publication must not partially fail after validation");
static_assert(std::atomic<float>::is_always_lock_free);

namespace
{
constexpr std::size_t mixHeaderBytes = 8;
constexpr std::size_t trimHeaderBytes = 12;
bool validMix(float value) noexcept
{
    return std::isfinite(value) && value >= 0.0f && value <= 100.0f;
}
bool validTrim(float value) noexcept
{
    return std::isfinite(value) && value >= -24.0f && value <= 12.0f;
}
std::uint32_t mixWord(const std::uint8_t* bytes) noexcept
{
    return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8)
        | (std::uint32_t{bytes[2]} << 16) | (std::uint32_t{bytes[3]} << 24);
}
}

MatrixIrProcessor::MatrixIrProcessor()
{
    addParameter(mix = new juce::AudioParameterFloat("mix", "Wet mix (%)", 0.0f, 100.0f, 100.0f));
    addParameter(trim = new juce::AudioParameterFloat("trim", "Output trim (dB)",
        juce::NormalisableRange<float>(-24.0f, 12.0f, .01f), 0.0f));
}

bool MatrixIrProcessor::setParameterPlain(const juce::String& id, float value)
{
    if (id == "mix" && validMix(value)) { *mix = value; return true; }
    if (id == "trim" && validTrim(value)) { *trim = value; return true; }
    return false;
}

const juce::String MatrixIrProcessor::getName() const
{
    return "Matrix IR";
}

bool MatrixIrProcessor::setOriginalAsset(const IrAsset& asset, std::string& error)
{
    error.clear();
    try
    {
        // Encode validates both content and metadata. This temporary wire is
        // discarded, never retained as a successful-state fallback or cache.
        std::vector<std::uint8_t> validation;
        if (!IrAssetCodec::encode(asset, validation, error))
        {
            errorText = error;
            return false;
        }
        IrAsset candidate = asset;
        // An aliased input has already been copied before releasing/publishing.
        releaseResources();
        original = std::move(candidate);
        configured = stateAccepted = true;
        stateSaved = false;
        errorText.clear();
        return true;
    }
    catch (const std::bad_alloc&) { error = "IR allocation"; }
    catch (...) { error = "IR processor"; }
    errorText = error;
    return false;
}

juce::AudioProcessorEditor* MatrixIrProcessor::createEditor()
{
    return new MatrixIrEditor(*this);
}

void MatrixIrProcessor::releaseResources()
{
    ready = false;
    core.release();
    for (auto& history : dryHistory) history.clear();
    dryPosition = 0;
    engineRate = 0;
    historySamples = 0;
    maximumGainBound = std::numeric_limits<double>::quiet_NaN();
    setLatencySamples(0);
    // Original AIR1 content survives stopped release/reprepare and capture.
}

void MatrixIrProcessor::reset()
{
    // No allocation, deallocation, host notification, or state/asset mutation.
    core.reset();
    for (auto& history : dryHistory) std::fill(history.begin(), history.end(), 0.0f);
    dryPosition = 0;
    mixSmoothing.setCurrentAndTargetValue(wetMixPercent() / 100.0f);
    trimSmoothing.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(outputTrimDb()));
}

void MatrixIrProcessor::prepareToPlay(double sampleRate, int maximumExpectedFrames)
{
    releaseResources();
    errorText.clear();
    if (!configured || !stateAccepted)
    {
        errorText = "IR unset";
        return;
    }
    // Exact integer rates only: no rounding or historical engine-rate fallback.
    if (!supportedInternalProcessingSampleRate(sampleRate))
    {
        errorText = "IR rate";
        return;
    }
    if (maximumExpectedFrames < 1 || maximumExpectedFrames > maxFrames)
    {
        errorText = "IR block";
        return;
    }
    if (!validMix(wetMixPercent()))
    {
        errorText = "IR mix";
        return;
    }
    if (!validTrim(outputTrimDb()))
    {
        errorText = "IR trim";
        return;
    }
    try
    {
        const auto selectedRate = static_cast<std::uint32_t>(sampleRate);
        IrResampler::Result converted;
        if (!IrResampler::convert(original.matrix, original.sourceRate, selectedRate,
                                  converted, errorText))
            return;
        const auto length = converted.matrix[0].size();
        const auto latency = MatrixConvolver::latencySamples
                           + static_cast<std::size_t>(converted.additionalLatencySamples);
        if (converted.sampleRate != selectedRate || length == 0
            || latency > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        {
            errorText = "IR health";
            return;
        }
        // Output-first row sums, after SRC and its float rounding. Do not use
        // signed/DC sums, diagonal-only gains or the original source-rate taps.
        std::array<double, 4> pathL1{};
        for (std::size_t path = 0; path < converted.matrix.size(); ++path)
            for (const auto tap : converted.matrix[path])
                pathL1[path] += std::abs(static_cast<double>(tap));
        const auto convertedBound = std::max({1.0, pathL1[0] + pathL1[1], pathL1[2] + pathL1[3]});
        if (!std::isfinite(convertedBound)) { errorText = "IR gain bound"; return; }
        if (!core.prepare(converted.matrix) || !core.isPrepared())
        {
            releaseResources();
            errorText = "IR prepare";
            return;
        }
        for (auto& history : dryHistory) history.assign(latency, 0.0f);
        dryPosition = 0;
        mixSmoothing.reset(sampleRate, 0.02);
        mixSmoothing.setCurrentAndTargetValue(wetMixPercent() / 100.0f);
        trimSmoothing.reset(sampleRate, 0.02);
        trimSmoothing.setCurrentAndTargetValue(juce::Decibels::decibelsToGain(outputTrimDb()));
        // Leading silence and physical propagation remain in the coefficients.
        // D is reported for PDC, but converted length already includes D's
        // prefix and both SRC filter wings when computing complete support.
        historySamples = MatrixConvolver::latencySamples + length - 1;
        engineRate = selectedRate;
        maximumGainBound = convertedBound;
        setLatencySamples(static_cast<int>(latency));
        ready = true;
    }
    catch (const std::bad_alloc&)
    {
        releaseResources();
        errorText = "IR allocation";
    }
    catch (...)
    {
        releaseResources();
        errorText = "IR processor";
    }
}

void MatrixIrProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    if (!ready || buffer.getNumChannels() != 2)
    {
        buffer.clear();
        return;
    }
    const auto target = wetMixPercent();
    const auto targetTrim = outputTrimDb();
    if (!validMix(target) || !validTrim(targetTrim))
    {
        buffer.clear();
        return;
    }
    mixSmoothing.setTargetValue(target / 100.0f);
    trimSmoothing.setTargetValue(juce::Decibels::decibelsToGain(targetTrim));
    // Chunk only the fixed dry scratch, independent of prepare's block hint.
    // Both dry and wet histories always advance, including at either endpoint.
    auto* left = buffer.getWritePointer(0);
    auto* right = buffer.getWritePointer(1);
    const auto frames = static_cast<std::size_t>(buffer.getNumSamples());
    for (std::size_t offset = 0; offset < frames;)
    {
        const auto count = std::min(static_cast<std::size_t>(maxFrames), frames - offset);
        for (std::size_t i = 0; i < count; ++i)
        {
            dryScratch[0][i] = dryHistory[0][dryPosition];
            dryScratch[1][i] = dryHistory[1][dryPosition];
            const auto l = left[offset + i], r = right[offset + i];
            dryHistory[0][dryPosition] = std::isfinite(l) ? l : 0.0f;
            dryHistory[1][dryPosition] = std::isfinite(r) ? r : 0.0f;
            if (++dryPosition == dryHistory[0].size()) dryPosition = 0;
        }
        core.process(left + offset, right + offset, left + offset, right + offset, count);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto wet = mixSmoothing.getNextValue();
            const auto outputGain = trimSmoothing.getNextValue();
            // Pure wet remains the exact established core output. Pure dry is
            // compensated by 256 + SRC D, excluding authored propagation.
            if (wet == 1.0f && outputGain == 1.0f) continue;
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                auto& output = (channel == 0 ? left : right)[offset + i];
                if (wet != 1.0f)
                    output = wet == 0.0f ? dryScratch[channel][i]
                        : static_cast<float>(double(wet) * output
                            + (1.0 - double(wet)) * dryScratch[channel][i]);
                // One post-MIX linear-gain ramp serves both channels. Unity
                // skips multiplication, retaining all established zero-trim PCM.
                if (outputGain != 1.0f) output = static_cast<float>(double(output) * outputGain);
            }
        }
        offset += count;
    }
}

double MatrixIrProcessor::getTailLengthSeconds() const
{
    return engineRate ? static_cast<double>(historySamples) / engineRate : 0.0;
}

void MatrixIrProcessor::getStateInformation(juce::MemoryBlock& destination)
{
    stateSaved = false;
    destination.reset();
    if (!configured || !stateAccepted)
    {
        errorText = "IR unset";
        return;
    }
    try
    {
        const auto target = wetMixPercent();
        const auto targetTrim = outputTrimDb();
        if (!validMix(target)) { errorText = "IR mix"; return; }
        if (!validTrim(targetTrim)) { errorText = "IR trim"; return; }
        std::vector<std::uint8_t> encoded;
        if (!IrAssetCodec::encode(original, encoded, errorText))
            return;
        // Zero trim retains exact AIR1/MIR1. MIR2 adds only the two targets,
        // never smoothing position, the bound, derived rate or RT histories.
        if (targetTrim == 0.0f && target == 100.0f) destination.replaceAll(encoded.data(), encoded.size());
        else
        {
            const bool hasTrim = targetTrim != 0.0f;
            const auto headerBytes = hasTrim ? trimHeaderBytes : mixHeaderBytes;
            if (encoded.size() > IrAssetCodec::maxBytes - headerBytes)
            { errorText = "IR state size"; return; }
            std::array<std::uint8_t, trimHeaderBytes> header{{'M', 'I', 'R', static_cast<std::uint8_t>(hasTrim ? '2' : '1')}};
            const auto word = std::bit_cast<std::uint32_t>(target);
            const auto trimWord = std::bit_cast<std::uint32_t>(targetTrim);
            for (unsigned byte = 0; byte < 4; ++byte)
            {
                header[4 + byte] = static_cast<std::uint8_t>(word >> (8 * byte));
                header[8 + byte] = static_cast<std::uint8_t>(trimWord >> (8 * byte));
            }
            destination.replaceAll(header.data(), headerBytes);
            destination.append(encoded.data(), encoded.size());
        }
        stateSaved = true;
    }
    catch (const std::bad_alloc&)
    {
        destination.reset();
        errorText = "IR allocation";
    }
    catch (...)
    {
        destination.reset();
        errorText = "IR processor";
    }
}

void MatrixIrProcessor::setStateInformation(const void* data, int size)
{
    releaseResources();
    configured = stateAccepted = stateSaved = false;
    // Detach the old document immediately. Keep its storage alive only until
    // this call returns, so an input byte view into it cannot dangle. It is not
    // available to prepare/capture and can never be a failed-restore fallback.
    [[maybe_unused]] IrAsset previousStorage = std::move(original);
    original = IrAsset{};
    *mix = 100.0f;
    *trim = 0.0f;
    errorText.clear();
    if (!data || size <= 0 || size > static_cast<int>(IrAssetCodec::maxBytes))
    {
        errorText = "AIR size";
        return;
    }
    try
    {
        IrAsset candidate;
        auto bytes = std::span<const std::uint8_t>(
            static_cast<const std::uint8_t*>(data), static_cast<std::size_t>(size));
        float candidateMix = 100.0f;
        float candidateTrim = 0.0f;
        const bool hasTrim = bytes.size() >= 4 && std::memcmp(bytes.data(), "MIR2", 4) == 0;
        if (hasTrim || (bytes.size() >= 4 && std::memcmp(bytes.data(), "MIR1", 4) == 0))
        {
            const auto headerBytes = hasTrim ? trimHeaderBytes : mixHeaderBytes;
            if (bytes.size() < headerBytes) { errorText = "IR state size"; return; }
            candidateMix = std::bit_cast<float>(mixWord(bytes.data() + 4));
            if (!validMix(candidateMix)) { errorText = "IR mix"; return; }
            candidateTrim = hasTrim ? std::bit_cast<float>(mixWord(bytes.data() + 8)) : 0.0f;
            if (!validTrim(candidateTrim)) { errorText = "IR trim"; return; }
            bytes = bytes.subspan(headerBytes);
        }
        if (!IrAssetCodec::decode(bytes, candidate, errorText))
            return;
        original = std::move(candidate);
        *mix = candidateMix;
        *trim = candidateTrim;
        configured = stateAccepted = true;
    }
    catch (const std::bad_alloc&) { errorText = "IR allocation"; }
    catch (...) { errorText = "IR processor"; }
}
} // namespace aura
