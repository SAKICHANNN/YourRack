#pragma once
#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace aura
{
// Device times are 100ns; frames always belong to the selected client format.
inline bool deviceTimeFrames(int64_t time, uint32_t rate, uint32_t& frames) noexcept
{
    if (time <= 0 || !rate || uint64_t(time) > (UINT64_MAX - 9999999) / rate) return false;
    const auto value = (uint64_t(time) * rate + 9999999) / 10000000;
    if (!value || value > UINT32_MAX) return false;
    frames = uint32_t(value); return true;
}
inline std::vector<uint32_t> sharedPeriods(uint32_t fundamental, uint32_t minimum, uint32_t maximum)
{
    std::vector<uint32_t> result;
    if (!fundamental || !minimum || maximum < minimum || minimum > 8192) return result;
    for (uint32_t frames = minimum; frames <= std::min(8192u, maximum); ++frames)
        if (frames % fundamental == 0) result.push_back(frames);
    return result;
}
inline std::vector<uint32_t> exclusivePeriods(uint32_t minimum, uint32_t normal, uint32_t sampleRate)
{
    std::vector<uint32_t> result;
    if (!minimum || minimum > 8192 || normal < minimum) return result;
    const auto doubleNormal = normal <= 4096 ? normal * 2 : 0;
    uint32_t fifteenMs = 0;
    deviceTimeFrames(150000, sampleRate, fifteenMs);
    for (auto frames : {minimum, normal, doubleNormal, fifteenMs, 64u, 128u, 256u, 480u, 512u, 640u, 960u, 1024u, 2048u})
        if (frames >= minimum && frames <= 8192
            && std::find(result.begin(), result.end(), frames) == result.end()) result.push_back(frames);
    std::sort(result.begin(), result.end()); return result;
}
}
