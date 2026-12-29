#pragma once
#include "ClockBridge.h"
#include "SharedTransport.h"
#include <array>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace aura::transport
{
// One serialized native-callback owner, not an independently clocked FIFO/SRC.
// Stopped prepare; exact fixed callback size and no sample dropping or retries.
class AsioInputBlocks
{
public:
    bool prepare(uint32_t nativeFrames) noexcept
    {
        status=ClockBridge::Status::unprepared;
        if (!nativeFrames || nativeFrames > maximumFrames) return false;
        count=nativeFrames; capacityFrames=nativeFrames+frames;
        prefix=frames-std::gcd(nativeFrames,frames);
        read=0; write=available=prefix; status=ClockBridge::Status::running;
        for (auto& channel:storage) std::fill_n(channel.data(),prefix,0.f);
        return true;
    }
    bool accept(const float* const input[2],uint32_t n) noexcept
    {
        if (status!=ClockBridge::Status::running || n!=count || !input || !input[0] || !input[1])
            return fail(ClockBridge::Status::invalidCall);
        if (n>capacityFrames-available) return fail(ClockBridge::Status::overflow);
        for (unsigned ch=0;ch<2;++ch) for (uint32_t i=0;i<n;++i)
            if (!std::isfinite(input[ch][i])) return fail(ClockBridge::Status::invalidCall);
        for (uint32_t i=0;i<n;++i)
        {
            for (unsigned ch=0;ch<2;++ch) storage[ch][write]=input[ch][i];
            write=(write+1)%capacityFrames;
        }
        available+=n; return true;
    }
    bool render(float* const output[2],uint32_t n,ClockBridge::SourceObservation* observation=nullptr) noexcept
    {
        if (observation) *observation={}; // No independent-clock/fit observation.
        if (status!=ClockBridge::Status::running || n!=frames || !output || !output[0] || !output[1])
            return fail(ClockBridge::Status::invalidCall);
        if (available<n) return fail(ClockBridge::Status::underrun);
        for (uint32_t i=0;i<n;++i)
        {
            for (unsigned ch=0;ch<2;++ch) output[ch][i]=storage[ch][read];
            read=(read+1)%capacityFrames;
        }
        available-=n; return true;
    }
    struct Status { ClockBridge::Status status; };
    Status diagnostics() const noexcept { return {status}; }
    uint32_t paddingFrames() const noexcept { return prefix; }
private:
    bool fail(ClockBridge::Status value) noexcept { status=value; return false; }
    static constexpr uint32_t maximumFrames=8192;
    std::array<std::array<float,maximumFrames+frames>,2> storage{};
    uint32_t count=0,capacityFrames=0,prefix=0,read=0,write=0,available=0;
    ClockBridge::Status status=ClockBridge::Status::unprepared;
};
}
