#pragma once
#include "measurement/DigitalLoopback.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace aura::measurement
{
// Optional, explicitly selected saved-rack processor for the stopped helper.
// Construct/prepare on its owner before ASIO Start. Destroy only after ASIO
// stop has quiesced Input/Render/Submitted. No owner mutation while processing.
class LoopbackProcessor
{
public:
    virtual ~LoopbackProcessor() = default;
    virtual uint32_t latencyFrames() const noexcept = 0;
    virtual uint32_t oversamplingFactor() const noexcept = 0;
    // Exactly one prepared native block, through production 256-frame quanta.
    // False invalidates the measurement; no bypass or gain fallback.
    virtual bool process(float* const stereo[2], uint32_t frames) noexcept = 0;
    // Owner only after stop (or before start). Never called from ASIO.
    virtual std::string metadataJson() const = 0;
    virtual std::string failure() const = 0;
};
// App-only factory; the direct standalone probe does not link the DSP graph.
using LoopbackProcessorFactory = std::unique_ptr<LoopbackProcessor> (*)(
    const std::filesystem::path&, const std::string& expectedSha256, DigitalLoopback::Timing, std::string& error);
}
