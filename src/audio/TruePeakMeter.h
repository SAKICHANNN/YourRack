#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
namespace aura
{
// Eightfold,64-input-tap cardinal-sinc/Kaiser beta8.6 peak ESTIMATOR, not a limiter.
// All storage/coefficients are fixed; process never modifies input or audio latency.
// Zero prehistory;32-frame delayed interpolated observations plus immediate raw floor.
// Feed64 analysis-only zeros to finish an isolated record; never flush host packets.
// clearHold preserves history/fault latch. Nonfinite input clears its channel and
// invalidates readings until reset. Approximate finite reconstruction: no universal
// all-frequency, EBU-conformance, downstream/DAC or peak-ceiling guarantee.
class TruePeakMeter
{
public:
    static constexpr std::size_t historyFrames=64, observationDelayFrames=32, oversamplingFactor=8;
    TruePeakMeter() noexcept;
    double process(const float* left,const float* right,std::size_t frames) noexcept
    { return (this->*processBlock)(left, right, frames); }
    double maximum() const noexcept { return held; }
    bool valid() const noexcept { return healthy; }
    void clearHold() noexcept { held=0; }
    void reset() noexcept { history={};silentFrames={historyFrames,historyFrames};position=0;held=0;healthy=true; }
private:
    template<class Interpolator>
    double processWith(const float* left,const float* right,std::size_t frames, Interpolator interpolate) noexcept
    {
        // WASAPI keeps sending silence while the rack waits for a player.
        // Only skip a block once both FIR tails have already been processed.
        if (silentFrames[0] == historyFrames && silentFrames[1] == historyFrames && frames != 0)
        {
            std::size_t frame = 0;
            while (frame < frames && left[frame] == 0.0f && right[frame] == 0.0f)
                ++frame;
            position = (position + frame % historyFrames) % historyFrames;
            if (frame == frames) return 0.0;
            left += frame;
            right += frame;
            frames -= frame;
        }

        double maximum=0;
        for(std::size_t i=0;i<frames;++i)
        {
            const std::array<double,2> input{left[i],right[i]};
            for(std::size_t channel=0;channel<2;++channel)
            {
                double sample=input[channel];
                if(!std::isfinite(sample)) { healthy=false;history[channel].fill(0);sample=0;silentFrames[channel]=historyFrames; }
                history[channel][position]=history[channel][position+64]=sample;
                maximum=std::max(maximum,std::abs(sample));
                // Integer interpolation phase is delayed, unlike the immediate raw floor.
                maximum=std::max(maximum,std::abs(history[channel][position+32]));
                // After a complete zero history every finite FIR product is zero.
                // Keep writing/advancing history so the next onset has identical state.
                auto& quiet=silentFrames[channel];
                quiet=sample==0 ? std::min(historyFrames,quiet+1) : 0;
                if(quiet==historyFrames) continue;
                maximum=std::max(maximum,interpolate(history[channel].data() + position + historyFrames));
            }
            position=(position+1)%64;
        }
        held=std::max(held,maximum);return maximum;
    }
    double processBaseline(const float*,const float*,std::size_t) noexcept;
    double processAvx(const float*,const float*,std::size_t) noexcept;
    double (TruePeakMeter::*processBlock)(const float*,const float*,std::size_t) noexcept = &TruePeakMeter::processBaseline;
    std::array<std::array<double,128>,2> history{};
    std::array<std::size_t,2> silentFrames{historyFrames,historyFrames};
    std::size_t position=0;
    double held=0;
    bool healthy=true;
};
}
