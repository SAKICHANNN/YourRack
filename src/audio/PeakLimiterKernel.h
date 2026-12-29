#pragma once

#include "SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace aura
{
struct PeakLimiterSettings
{
    float ceilingDb = -1, releaseMs = 100;
    bool operator==(const PeakLimiterSettings&) const = default;
};

// Channel-linked SAMPLE-peak limiter; no intersample/true-peak guarantee.
// Fixed L=ceil(3ms*rate) input delay, unchanged by controls. At input time t,
// emit i=t-L. q[k] is the minimum permitted gain over [k-L,k]; release u[k]
// never exceeds q[k]. Average u[k] over [i,i+L]. Every q[k] includes i, so
// every averaged gain is <= the emitting sample's requirement. Both windows
// contain L+1 values. Unlike following only the largest future peak's deadline,
// this cannot forget an earlier peak and require a last-moment attack step.
// At unchanged controls the gain step is bounded by 1/(L+1) in exact arithmetic.
// Current-ceiling cap still handles immediate control changes and rounding;
// deliberate ceiling reductions can require an abrupt gain change.
// All storage is allocated in prepare. Deque is amortized O(1); the compensated
// positive gain sum normally O(1), with a bounded L+1 re-sum on catastrophic
// cancellation (e.g. C/FLT_MAX replacing unity). Nonfinite input clears BOTH
// histories via counters, restarting delay without allocating or filling rings.
// One processing owner; preparation/release/reset require owner quiescence.
// The desktop keeps its standard allocator. Native adapters can select a
// resident allocator without duplicating or changing the numerical kernel.
template<template<class> class Allocator, std::size_t MaximumChannels = 2>
class BasicPeakLimiterKernel
{
public:
    static constexpr std::size_t stateSize = 12;
    BasicPeakLimiterKernel() = default;
    BasicPeakLimiterKernel(const BasicPeakLimiterKernel&) = delete;
    BasicPeakLimiterKernel& operator=(const BasicPeakLimiterKernel&) = delete;

    static bool validSettings(const PeakLimiterSettings& settings) noexcept
    {
        return std::isfinite(settings.ceilingDb) && settings.ceilingDb >= -12 && settings.ceilingDb <= 0
            && std::isfinite(settings.releaseMs) && settings.releaseMs >= 10 && settings.releaseMs <= 1000;
    }

    // LMP1: magic and two IEEE binary32 little-endian settings, no history.
    // Both state interfaces validate before publishing; failure preserves output.
    static bool encodeState(const PeakLimiterSettings& settings,
                            std::array<std::uint8_t, stateSize>& bytes) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!validSettings(settings)) return false;
        std::array<std::uint8_t, stateSize> candidate{};
        writeLE(candidate.data(), 0x31504d4cu);
        writeLE(candidate.data() + 4, std::bit_cast<std::uint32_t>(settings.ceilingDb));
        writeLE(candidate.data() + 8, std::bit_cast<std::uint32_t>(settings.releaseMs));
        bytes = candidate;
        return true;
    }
    static bool decodeState(const void* data, std::size_t size, PeakLimiterSettings& settings) noexcept
    {
        if (!data || size != stateSize) return false;
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        if (readLE(bytes) != 0x31504d4cu) return false;
        const PeakLimiterSettings candidate{std::bit_cast<float>(readLE(bytes + 4)),
                                            std::bit_cast<float>(readLE(bytes + 8))};
        if (!validSettings(candidate)) return false;
        settings = candidate;
        return true;
    }

    bool prepare(const PeakLimiterSettings& settings,double sampleRate,std::size_t channelCount=2) noexcept
    {
        release();
        if(!validSettings(settings)||!supportedInternalProcessingSampleRate(sampleRate)
            ||channelCount<1||channelCount>MaximumChannels) return false;
        try
        {
            latency=(static_cast<std::uint32_t>(sampleRate)*3u+999u)/1000u;
            // Keep each delayed frame contiguous. A resident allocator can
            // lock one audio buffer without page-rounding every channel.
            delay.assign(std::size_t(latency)*channelCount,0.f);
            minima.resize(std::size_t(latency)+1);
            average.resize(std::size_t(latency)+1);
            rate=sampleRate;channels=channelCount;prepared=true;setSettings(settings);reset();return true;
        }
        catch(...) { release();return false; }
    }
    bool setSettings(const PeakLimiterSettings& settings) noexcept
    {
        if(!prepared||!validSettings(settings)) return false;
        ceiling=std::pow(10.,double(settings.ceilingDb)/20.);
        releasePole=std::exp(-1000./(double(settings.releaseMs)*rate));return true;
    }
    void release() noexcept
    {
        prepared=false;delay.clear();minima.clear();average.clear();
        latency=0;rate=0;channels=0;ceiling=1;releasePole=0;reset();
    }
    // Stopped owner only. Native resident-memory adapters must return locked
    // capacity after Unlock/failed preparation; desktop release keeps its cache.
    void releaseStorage() noexcept
    {
        release();
        decltype(delay){}.swap(delay);
        decltype(minima){}.swap(minima);
        decltype(average){}.swap(average);
    }
    void reset() noexcept { clearHistory();lastReduction=0; }
    bool isPrepared() const noexcept { return prepared; }
    std::uint32_t latencyFrames() const noexcept { return prepared?latency:0; }
    float gainReductionDb() const noexcept { return lastReduction; }

    void process(float* left,float* right,std::size_t frames) noexcept
    { processStereo<true>(left,right,frames); }

    // Fixed native adapters with no meter consumer avoid readout-only log10.
    // Audio/state updates are shared; gainReductionDb is cleared, not measured.
    void processWithoutMeter(float* left,float* right,std::size_t frames) noexcept
    { processStereo<false>(left,right,frames); }

    // The interleaved buffer uses the channel count admitted at prepare.
    void processInterleaved(float* samples, std::size_t frames) noexcept
    {
        processBlock<false>([samples, count=channels](std::size_t frame, std::size_t channel) -> float&
            { return samples[frame*count+channel]; },frames,channels);
    }

private:
    template<bool Meter>
    void processStereo(float* left,float* right,std::size_t frames) noexcept
    {
        if(channels!=2) { std::fill_n(left,frames,0.f);std::fill_n(right,frames,0.f);lastReduction=0;return; }
        processBlock<Meter>([left,right](std::size_t frame,std::size_t channel) -> float&
            { return channel==0?left[frame]:right[frame]; },frames,2);
    }
    template<bool Meter,class Sample>
    void processBlock(Sample sample,std::size_t frames,std::size_t channelCount) noexcept
    {
        lastReduction=0;
        if(!prepared) return;
        [[maybe_unused]] double minimumGain=1;
        const float ceilingFloat=static_cast<float>(ceiling);
        const auto windowSize=minima.size();
        // The head and count can span the backing array at most once.
        const auto wrap=[windowSize](std::size_t index) noexcept
        { return index<windowSize ? index : index-windowSize; };
        for(std::size_t frame=0;frame<frames;++frame)
        {
            bool finite=true;
            for(std::size_t c=0;c<channelCount;++c) finite &= std::isfinite(sample(frame,c));
            if(!finite) clearHistory();
            if(time>=std::numeric_limits<std::uint64_t>::max()-latency) clearHistory();
            const bool filled=time>=latency;
            auto* delayed=delay.data()+position*channelCount;
            std::array<float,MaximumChannels> out;
            double peak=0,emittingPeak=0;
            for(std::size_t c=0;c<channelCount;++c)
            {
                const float input=finite?sample(frame,c):0.f;
                const float dry=filled?delayed[c]:0.f;
                delayed[c]=input;
                out[c]=dry;
                peak=std::max(peak,std::abs(double(input)));
                emittingPeak=std::max(emittingPeak,std::abs(double(dry)));
            }
            if(++position==latency) position=0;

            const std::uint64_t oldest=time>=latency?time-latency:0;
            while(count&&minima[head].time<oldest) { head=wrap(head+1);--count; }
            const double requirement=peak>ceiling?ceiling/peak:1;
            // An equal newer entry expires later and covers every remaining
            // window that could use the older entry. Quiet spans keep one unity.
            while(count&&minima[wrap(head+count-1)].value>=requirement) --count;
            minima[wrap(head+count)]={time,requirement};++count;
            const double target=minima[head].value;
            if(target<releaseGain) releaseGain=target;
            else releaseGain=std::min(target,target+(releaseGain-target)*releasePole);

            // In a fully initialized unity window with an exact accumulator,
            // replacing 1 with 1 would change neither the ring nor the sum.
            if(releaseGain!=1 || active || averageFill<windowSize || sum!=double(windowSize) || compensation!=0)
            {
                const double old=averageFill<windowSize?1:average[averagePosition];
                if(old<1) --active;
                addToSum(-old);addToSum(releaseGain);
                average[averagePosition]=releaseGain;
                if(releaseGain<1) ++active;
                if(averageFill<windowSize) ++averageFill;
                // Tiny valid gains (e.g. C/FLT_MAX) can be erased while replacing
                // unity history. A compensated subtraction alone does not solve
                // that dynamic range. Detect loss against the cancellation scale,
                // then sum the positive current ring, never force valid audio zero.
                const double cancellationScale=std::numeric_limits<double>::epsilon()
                    *double(windowSize)*(std::abs(old)+std::abs(releaseGain));
                if(sum<0||(old>releaseGain&&sum<=cancellationScale))
                {
                    sum=double(windowSize-averageFill);compensation=0;
                    for(std::size_t i=0;i<averageFill;++i) addToSum(average[i]);
                }
            }
            if(++averagePosition==windowSize) averagePosition=0;
            double gain=active==0?1:std::clamp(sum/double(windowSize),0.,1.);

            const double currentRequirement=emittingPeak>ceiling?ceiling/emittingPeak:1;
            gain=std::min(gain,currentRequirement);
            double roundedPeak=0;
            for(std::size_t c=0;c<channelCount;++c)
            {
                auto& output=out[c];
                if(gain!=1) output=static_cast<float>(double(output)*gain);
                roundedPeak=std::max(roundedPeak,std::abs(double(output)));
            }
            if(roundedPeak>ceilingFloat)
            {
                // Valid settings make this positive, finite, normal binary32.
                // Keep its conversion on this thread (host rounding may vary),
                // then take the exact predecessor without a math-library call.
                const auto belowCeiling=std::bit_cast<float>(std::bit_cast<std::uint32_t>(ceilingFloat)-1u);
                const double guard=double(belowCeiling)/roundedPeak;
                for(std::size_t c=0;c<channelCount;++c)
                    out[c]=static_cast<float>(double(out[c])*guard);
                gain*=guard;
            }
            for(std::size_t c=0;c<channelCount;++c) sample(frame,c)=out[c];
            if constexpr (Meter) minimumGain=std::min(minimumGain,gain);
            ++time;
        }
        if constexpr (Meter)
            if(minimumGain<1)
                lastReduction=static_cast<float>(-20*std::log10(std::max(minimumGain,std::numeric_limits<double>::min())));
    }
private:
    struct Requirement { std::uint64_t time=0;double value=1; };
    void addToSum(double value) noexcept
    {
        const double adjusted=value-compensation;
        const double next=sum+adjusted;
        compensation=(next-sum)-adjusted;sum=next;
    }
    void clearHistory() noexcept
    {
        position=head=count=averagePosition=averageFill=active=0;time=0;releaseGain=1;
        sum=double(average.size());compensation=0;
    }
    static void writeLE(std::uint8_t* bytes, std::uint32_t value) noexcept
    {
        for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
    static std::uint32_t readLE(const std::uint8_t* bytes) noexcept
    {
        return std::uint32_t{bytes[0]} | (std::uint32_t{bytes[1]} << 8)
            | (std::uint32_t{bytes[2]} << 16) | (std::uint32_t{bytes[3]} << 24);
    }
    std::vector<float, Allocator<float>> delay;
    std::vector<Requirement, Allocator<Requirement>> minima;
    std::vector<double, Allocator<double>> average;
    std::size_t position=0,head=0,count=0,averagePosition=0,averageFill=0,active=0,channels=0;
    std::uint64_t time=0;
    double rate=0,ceiling=1,releasePole=0,releaseGain=1,sum=0,compensation=0;
    std::uint32_t latency=0;
    float lastReduction=0;
    bool prepared=false;
};
using PeakLimiterKernel = BasicPeakLimiterKernel<std::allocator>;
}
