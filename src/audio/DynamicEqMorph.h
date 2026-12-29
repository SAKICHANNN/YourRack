#pragma once
#include "DynamicEqKernel.h"
#include <bit>
#include <cstdint>

namespace aura
{
// Audio-owner-only manual shape transitions. Each bank has fixed poles and
// its own detector history; dynamic GR never causes a bank transition.
// Cold destination histories settle after adoption: 20 ms is the crossfade,
// not a promise that a low-frequency/high-Q detector has reached equilibrium.
class DynamicEqMorph
{
public:
    using Controls = DynamicEqKernel::Controls;
    struct Shape
    {
        double frequencyHz = 1000, q = 1;
        bool operator==(const Shape&) const = default;
    };
    static bool validShape(double rate, Shape shape) noexcept
    {
        return std::isfinite(rate) && rate >= 8000 && rate <= 384000
            && std::isfinite(shape.frequencyHz) && shape.frequencyHz >= 20
            && shape.frequencyHz <= 20000 && shape.frequencyHz < .45 * rate
            && std::isfinite(shape.q) && shape.q >= .3 && shape.q <= 8;
    }
    bool prepare(double sampleRate, Shape shape, const Controls& next) noexcept
    {
        if (!validShape(sampleRate, shape) || !DynamicEqKernel::validControls(next)) return false;
        rate = sampleRate; controls = next; requested = shape; shapes = {shape, shape};
        for (auto& bank : banks) bank.prepare(rate, shape.frequencyHz, shape.q, next);
        fadeFrames = std::max(std::size_t(1), std::size_t(std::ceil(.02 * rate)));
        active = fadePosition = 0; transitioning = false; ready = true; failed = false;
        return true;
    }
    bool setShape(Shape next) noexcept
    {
        if (!ready || !validShape(rate, next)) return false;
        requested = next;
        if (!transitioning && requested != shapes[active]) beginTransition();
        return true;
    }
    bool setControls(const Controls& next) noexcept
    {
        if (!ready) return false;
        if (controls == next) return true;
        if (!DynamicEqKernel::validControls(next)) return false;
        controls = next;
        for (auto& bank : banks) bank.setControls(next);
        return true;
    }
    void reset() noexcept { if (ready) prepare(rate, requested, controls); }
    void release() noexcept
    {
        for (auto& bank : banks) bank.release();
        ready = transitioning = failed = false; active = fadePosition = 0;
    }
    bool isPrepared() const noexcept { return ready; }
    bool processingFailed() const noexcept { return failed; }
    bool isTransitioning() const noexcept { return transitioning; }
    Shape requestedShape() const noexcept { return requested; }
    Shape sourceShape() const noexcept { return shapes[active]; }
    Shape destinationShape() const noexcept { return shapes[transitioning ? 1 - active : active]; }
    double transitionFraction() const noexcept
    { return transitioning ? double(fadePosition) / double(fadeFrames) : 1.; }
    double sourceReductionDb() const noexcept { return banks[active].reductionDb(); }
    double destinationReductionDb() const noexcept
    { return banks[transitioning ? 1 - active : active].reductionDb(); }

    // Every processing failure clears THIS entire buffer, including subsequent
    // calls after a latched fault. No accidental dry leak on an ignored old block.
    bool process(float* left, float* right, std::size_t frames) noexcept
    {
        if (!ready || failed || (frames && (!left || !right))) return fail(left, right, frames);
        for (std::size_t n = 0; n < frames; ++n)
        {
            // Once the last requested shape has settled, a single bank owns
            // the remaining block. Process its tail in-place without the
            // per-sample crossfade copies or repeated validation.
            if (!transitioning)
            {
                if (!banks[active].process(left + n, right + n, frames - n)) return fail(left, right, frames);
                return true;
            }
            float sourceL = left[n], sourceR = right[n];
            if (!banks[active].process(&sourceL, &sourceR, 1)) return fail(left, right, frames);
            float targetL = left[n], targetR = right[n];
            if (!banks[1 - active].process(&targetL, &targetR, 1)) return fail(left, right, frames);
            const bool final = fadePosition + 1 == fadeFrames;
            const double weight = double(fadePosition + 1) / double(fadeFrames);
            left[n] = blend(sourceL, targetL, weight, final);
            right[n] = blend(sourceR, targetR, weight, final);
            if (++fadePosition == fadeFrames)
            {
                active = 1 - active; transitioning = false; fadePosition = 0;
                if (requested != shapes[active]) beginTransition(true);
            }
        }
        return true;
    }
private:
    static float blend(float source, float target, double weight, bool final) noexcept
    {
        if (final) return target;
        if (std::bit_cast<std::uint32_t>(source) == std::bit_cast<std::uint32_t>(target)) return source;
        return float((1 - weight) * source + weight * target);
    }
    void beginTransition(bool sourceJustProcessed = false) noexcept
    {
        const auto destination = 1 - active;
        // Only the old source at the exact adoption boundary has consumed the
        // complete input prefix. An immediate queued return can reuse it; an
        // otherwise inactive bank has missed samples and must still reset.
        if (!sourceJustProcessed || shapes[destination] != requested)
            banks[destination].prepare(rate, requested.frequencyHz, requested.q, controls);
        shapes[destination] = requested; fadePosition = 0; transitioning = true;
    }
    bool fail(float* left, float* right, std::size_t frames) noexcept
    {
        if (left) std::fill_n(left, frames, 0.f);
        if (right) std::fill_n(right, frames, 0.f);
        failed = true; return false;
    }
    std::array<DynamicEqKernel, 2> banks;
    std::array<Shape, 2> shapes{};
    Controls controls;
    Shape requested;
    double rate = 0;
    std::size_t active = 0, fadePosition = 0, fadeFrames = 1;
    bool ready = false, transitioning = false, failed = false;
};
}
