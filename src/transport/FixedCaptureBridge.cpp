#include "FixedCaptureBridge.h"
#include "CDSPResampler.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <vector>

namespace aura
{
struct FixedCaptureBridge::State
{
    Config config;
    ClockBridge clock;
    std::unique_ptr<r8b::CDSPResampler24> fixed[2];
    std::vector<double> joined[2];
    std::vector<float> converted[2];
    uint32_t maximumOutput = 0, numerator = 1, denominator = 1;
    uint64_t acceptedRaw = 0, publishedConverted = 0; // Producer only.
    std::atomic<uint64_t> consumedRawFloor {0};
    std::atomic<bool> failed {false};
};
FixedCaptureBridge::FixedCaptureBridge() = default;
FixedCaptureBridge::~FixedCaptureBridge() = default;
FixedCaptureBridge::Preparation FixedCaptureBridge::prepare(const Config& config)
{
    state.reset();
    Preparation result;
    if (!supportedAudioSampleRate(config.inputRate) || !supportedAudioSampleRate(config.outputRate)
        || config.inputRate <= config.outputRate || !config.maximumPacketFrames
        || config.maximumPacketFrames > 8192 || config.rawTargetFrames > 65536
        || !config.maximumRenderFrames || config.maximumRenderFrames > 65536
        || config.normalizedTargetFrames < 512 || config.normalizedTargetFrames > 16384
        || config.normalizedTargetFrames < uint32_t(std::ceil(config.maximumRenderFrames * 1.0005)) + ClockBridge::lookaheadFrames
        || (config.driftCorrection && config.normalizedTargetFrames < ClockBridge::minimumTrackingTarget(
            config.outputRate, config.outputRate, config.maximumRenderFrames))) return result;
    auto next = std::make_unique<State>();
    next->config = config;
    const auto divisor = std::gcd(config.inputRate, config.outputRate);
    next->numerator = config.inputRate / divisor;
    next->denominator = config.outputRate / divisor;
    for (int c = 0; c < 2; ++c)
    {
        next->fixed[c] = std::make_unique<r8b::CDSPResampler24>(config.inputRate,
            config.outputRate, int(config.maximumPacketFrames * 2));
        // This core currently admits only a zero-offset linear-phase grid.
        // Refuse a fractional content delay rather than hiding it in mapping.
        if (next->fixed[c]->getLatencyFrac() != 0) return result;
        next->joined[c].resize(config.maximumPacketFrames * 2);
    }
    result.firstOutputRequiredRawFrames = uint32_t(next->fixed[0]->getInputRequiredForOutput(1));
    result.minimumRawTargetFrames = uint32_t(next->fixed[0]->getInputRequiredForOutput(int(config.normalizedTargetFrames)));
    result.maximumConvertedBlockFrames = uint32_t(next->fixed[0]->getMaxOutLen(int(config.maximumPacketFrames * 2)));
    if (config.rawTargetFrames < result.minimumRawTargetFrames || !result.maximumConvertedBlockFrames) return result;
    next->maximumOutput = result.maximumConvertedBlockFrames;
    for (int c = 0; c < 2; ++c) next->converted[c].resize(next->maximumOutput);
    if (!next->clock.prepare(config.outputRate, config.outputRate, next->maximumOutput,
        config.normalizedTargetFrames, config.driftCorrection, false, false, false, config.inputRate)) return result;
    state = std::move(next);
    result.accepted = true;
    return result;
}
FixedCaptureBridge::Coordinate FixedCaptureBridge::rawGrid(uint64_t index) const noexcept
{
    if (!state) return {};
    const auto& s = *state;
    const uint64_t quotient = index / s.denominator;
    const uint64_t residue = (index % s.denominator) * s.numerator;
    const uint64_t addition = residue / s.denominator;
    if (quotient > (UINT64_MAX - addition) / s.numerator) return {UINT64_MAX, 0, s.denominator};
    return {quotient * s.numerator + addition, uint32_t(residue % s.denominator), s.denominator};
}
void FixedCaptureBridge::observeCaptureClock(uint64_t frame, uint64_t qpc) noexcept
{ if (state) state->clock.observeCaptureClock(frame, qpc); }
void FixedCaptureBridge::invalidateCaptureClock() noexcept
{ if (state) state->clock.invalidateCaptureClock(); }
void FixedCaptureBridge::observeRenderClock(uint64_t position, uint64_t frequency, uint64_t qpc, bool accurate) noexcept
{ if (state) state->clock.observeRenderClock(position, frequency, qpc, accurate); }
uint64_t FixedCaptureBridge::outstandingRawFrames() const noexcept
{
    if (!state) return 0;
    const auto consumed = state->consumedRawFloor.load(std::memory_order_acquire);
    return state->acceptedRaw - std::min(consumed, state->acceptedRaw);
}
uint64_t FixedCaptureBridge::acceptedRawFrames() const noexcept { return state ? state->acceptedRaw : 0; }
uint64_t FixedCaptureBridge::convertedFrames() const noexcept { return state ? state->publishedConverted : 0; }
bool FixedCaptureBridge::faulted() const noexcept { return state && state->failed.load(std::memory_order_acquire); }
ClockBridge::Diagnostics FixedCaptureBridge::normalizedDiagnostics() const noexcept
{
    if (!state) return {};
    auto result = state->clock.diagnostics();
    if (state->failed.load(std::memory_order_acquire)
        && (result.status == ClockBridge::Status::priming || result.status == ClockBridge::Status::running))
        result.status = ClockBridge::Status::invalidCall;
    return result;
}
FixedCaptureBridge::Admission FixedCaptureBridge::push(const float* const packet[2], uint32_t frames) noexcept
{ return admit(nullptr, 0, packet, frames); }
FixedCaptureBridge::Admission FixedCaptureBridge::pushCapturePacket(const float* const packet[2], uint32_t frames, bool clean) noexcept
{ return admit(nullptr, 0, packet, frames, clean); }
FixedCaptureBridge::Admission FixedCaptureBridge::repair(const float* const gap[2], uint32_t gapFrames,
    const float* const packet[2], uint32_t frames) noexcept
{
    if (!gapFrames) return Admission::invalidData;
    return admit(gap, gapFrames, packet, frames);
}
FixedCaptureBridge::Admission FixedCaptureBridge::admit(const float* const gap[2], uint32_t gapFrames,
    const float* const packet[2], uint32_t frames, bool clean) noexcept
{
    if (!state) return Admission::unprepared;
    auto& s = *state;
    if (s.failed.load(std::memory_order_acquire)) return Admission::faulted;
    if (!frames || frames > s.config.maximumPacketFrames || !packet || !packet[0] || !packet[1]
        || gapFrames > std::min(s.config.rawTargetFrames, s.config.maximumPacketFrames)
        || (gapFrames && (!gap || !gap[0] || !gap[1]))) return Admission::invalidData;
    const uint32_t total = frames + gapFrames;
    if (s.acceptedRaw > UINT64_MAX - total) return Admission::invalidData;
    if (gapFrames && outstandingRawFrames() + total > uint64_t(s.config.rawTargetFrames) * 2)
        return Admission::bufferBudget;
    for (int c = 0; c < 2; ++c)
    {
        for (uint32_t n = 0; n < gapFrames; ++n)
            if (!std::isfinite(gap[c][n])) return Admission::invalidData;
        for (uint32_t n = 0; n < frames; ++n)
            if (!std::isfinite(packet[c][n])) return Admission::invalidData;
    }
    // Reserve the constructor's full bound, not an estimated fractional packet
    // length. There is one producer; the consumer can only free ring storage.
    if (s.clock.writableInputFrames() < s.maximumOutput) return Admission::noSpace;
    for (int c = 0; c < 2; ++c)
    {
        for (uint32_t n = 0; n < gapFrames; ++n) s.joined[c][n] = gap[c][n];
        for (uint32_t n = 0; n < frames; ++n) s.joined[c][gapFrames + n] = packet[c][n];
    }
    // From here on failure is terminal: filter state cannot be rolled back.
    double* output[2]{};
    const int left = s.fixed[0]->process(s.joined[0].data(), int(total), output[0]);
    const int right = s.fixed[1]->process(s.joined[1].data(), int(total), output[1]);
    auto fail = [&] { s.failed.store(true, std::memory_order_release); return Admission::faulted; };
    if (left < 0 || left != right || uint32_t(left) > s.maximumOutput
        || (left && (!output[0] || !output[1]))) return fail();
    for (int c = 0; c < 2; ++c) for (int n = 0; n < left; ++n)
    {
        if (!std::isfinite(output[c][n]) || std::abs(output[c][n]) > std::numeric_limits<float>::max()) return fail();
        const float sample = float(output[c][n]);
        if (!std::isfinite(sample)) return fail();
        s.converted[c][size_t(n)] = sample;
    }
    const float* converted[2]{s.converted[0].data(), s.converted[1].data()};
    const bool published = gapFrames ? s.clock.pushConvertedSpan(converted, uint32_t(left), true)
                                    : s.clock.pushCapturePacket(converted, uint32_t(left), clean);
    if (!published) return fail();
    s.acceptedRaw += total;
    s.publishedConverted += uint32_t(left);
    return Admission::accepted;
}
bool FixedCaptureBridge::render(float* const output[2], uint32_t frames, Observation* observation) noexcept
{
    if (observation) *observation = {};
    if (!state || state->failed.load(std::memory_order_acquire)
        || frames > state->config.maximumRenderFrames)
    {
        if (output) for (int c = 0; c < 2; ++c) if (output[c]) std::fill_n(output[c], frames, 0.f);
        return false;
    }
    auto& s = *state;
    ClockBridge::SourceObservation actual;
    const bool accepted = s.clock.render(output, frames, &actual);
    const uint64_t history = ClockBridge::lookaheadFrames - 1;
    const auto before = rawGrid(actual.cursorBefore >= history ? actual.cursorBefore - history : 0);
    const auto after = rawGrid(actual.cursorAfter >= history ? actual.cursorAfter - history : 0);
    if (actual.sourceBacked) s.consumedRawFloor.store(after.whole, std::memory_order_release);
    if (!accepted && s.clock.diagnostics().status != ClockBridge::Status::priming)
        s.failed.store(true, std::memory_order_release);
    if (observation) { observation->normalized = actual; observation->rawGridBefore = before; observation->rawGridAfter = after; }
    return accepted;
}
}
