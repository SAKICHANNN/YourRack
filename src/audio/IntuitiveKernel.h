#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace aura
{
// Original listening-character macros. Names describe artistic directions,
// not recovered information, a quality score or validated listener outcomes.
class IntuitiveKernel
{
  public:
    static constexpr std::size_t controlCount = 48, stateSize = 196;
    static constexpr double minimumSampleRate = 8000, maximumSampleRate = 384000;
    using Settings = std::array<float, controlCount>;
    struct Descriptor
    {
        const char *id, *zh, *en, *aliases, *operation;
        int bank;
    };
    static const std::array<Descriptor, controlCount> &descriptors() noexcept;
    static bool validRate(double) noexcept;
    static bool validSettings(const Settings &) noexcept;
    // Validate raw values before snapping to the signed .001 control grid.
    static Settings canonical(const Settings &) noexcept;
    static bool encodeState(const Settings &, std::array<std::uint8_t, stateSize> &) noexcept;
    static bool decodeState(const void *, std::size_t, Settings &) noexcept;
    // Derived ColorProcessor {drive dB, bias, residual mix, trim dB}. Invalid
    // settings return four NaNs. The all-zero macro target maps to exact zero.
    static std::array<float, 4> colourTargets(const Settings &) noexcept;

    IntuitiveKernel();
    ~IntuitiveKernel();
    IntuitiveKernel(const IntuitiveKernel &) = delete;
    IntuitiveKernel &operator=(const IntuitiveKernel &) = delete;
    bool prepare(const Settings &, double sampleRate) noexcept;
    bool setSettings(const Settings &) noexcept;
    // One processing owner; no callback allocation, locks or I/O. Complete
    // input validation precedes mutation. A failed call clears both channels
    // and requires a fresh prepare; reset does not hide a processing failure.
    // Partial channel overlap is unsupported. No peak clipping is applied.
    bool process(float *left, float *right, std::size_t frames) noexcept;
    void reset() noexcept;
    void release() noexcept;
    bool isPrepared() const noexcept;
    double sampleRate() const noexcept;

  private:
    struct State;
    std::unique_ptr<State> state;
};
} // namespace aura
