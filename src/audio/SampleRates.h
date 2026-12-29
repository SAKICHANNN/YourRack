#pragma once
#include <array>
#include <cstdint>

namespace aura
{
// Product nominal PCM rates. Device queries still decide what can be offered;
// accepting a rate here never proves a device stream or deadline qualification.
inline constexpr std::array<uint32_t, 8> audioSampleRates{44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};
constexpr bool supportedAudioSampleRate(double rate) noexcept
{
    for (const auto nominal : audioSampleRates) if (rate == double(nominal)) return true;
    return false;
}

// Built-in DSP may run above the device/source domain when the whole chain is
// oversampled. The processing ceiling remains 384 kHz even when a nominal
// source/device rate reaches that ceiling; oversampling must fit below it.
inline constexpr std::array<uint32_t, 8> internalProcessingSampleRates{
    44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};
constexpr bool supportedInternalProcessingSampleRate(double rate) noexcept
{
    for (const auto nominal : internalProcessingSampleRates) if (rate == double(nominal)) return true;
    return false;
}
}
