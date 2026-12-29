#pragma once

#include "StereoFieldKernel.h"

namespace aura
{
using StereoFieldProfileBytes = std::array<std::uint8_t, StereoFieldKernel::stateSize>;

// Device profiles share the two float fields of rack state. STF2 specifies
// reversed channel order. Rack serialization continues to use its own format.
inline bool encodeStereoFieldProfile(const StereoFieldSettings& settings, StereoFieldProfileBytes& bytes) noexcept
{
    if (!StereoFieldKernel::encode({settings.widthPercent, settings.gainDb}, bytes)) return false;
    if (settings.swapChannels) bytes[3] = '2';
    return true;
}

inline bool decodeStereoFieldProfile(const void* data, std::size_t length, StereoFieldSettings& settings) noexcept
{
    if (!data || length != StereoFieldKernel::stateSize) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    if (bytes[3] != '2') return StereoFieldKernel::decode(data, length, settings);
    StereoFieldProfileBytes legacy{};
    std::copy_n(bytes, legacy.size(), legacy.begin());
    legacy[3] = '1';
    if (!StereoFieldKernel::decode(legacy.data(), legacy.size(), settings)) return false;
    settings.swapChannels = true;
    return true;
}
} // namespace aura
