#pragma once

#include "ParametricEqKernel.h"
#include "SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>

namespace aura
{
struct QShelfSettings
{
    bool high = false;
    float frequencyHz = 1000, gainDb = 0, q = .707f;
    bool operator==(const QShelfSettings&) const = default;
};

// Real RBJ Q shelf (alpha=sin(w)/(2Q)), separate from the fixed-S=1 EQP1
// shelves. Effective Fc follows AURA's existing min(Fc,0.45*Fs) policy.
// No latency, headroom fitting or limiter. Boost/resonance can exceed full scale.
// One processing owner sets targets and processes; reset/prepare/release require
// quiescence. Live edits crossfade fixed-coefficient stereo banks for 20 ms,
// adopting the latest queued target after a current fade. A new bank starts with
// zero histories: edit transients are not a transparency guarantee. No allocation,
// lock or pole interpolation occurs. Nonfinite input or an unrepresentable output
// resets BOTH banks for the affected channel and emits zero for that frame.
class QShelfKernel
{
public:
    static constexpr std::size_t stateSize = 20;
    static bool validSettings(const QShelfSettings& settings) noexcept
    {
        return std::isfinite(settings.frequencyHz) && settings.frequencyHz >= 20 && settings.frequencyHz <= 20000
            && std::isfinite(settings.gainDb) && settings.gainDb >= -12 && settings.gainDb <= 12
            && std::isfinite(settings.q) && settings.q >= .3f && settings.q <= 8;
    }
    static EqCoefficients coefficients(const QShelfSettings& settings, double rate) noexcept
    {
        if (!validSettings(settings) || !supportedInternalProcessingSampleRate(rate))
        {
            const auto nan = std::numeric_limits<double>::quiet_NaN();
            return {nan,nan,nan,nan,nan};
        }
        if (settings.gainDb == 0) return {};
        // W3C Audio EQ Cookbook: low/high shelf formula with the Q alpha
        // branch, not its slope S alpha branch.
        // https://www.w3.org/TR/audio-eq-cookbook/
        const double w = 2 * std::numbers::pi_v<double> * std::min(double(settings.frequencyHz), .45 * rate) / rate;
        const double c = std::cos(w), alpha = std::sin(w) / (2 * double(settings.q));
        const double A = std::pow(10., double(settings.gainDb) / 40.);
        const double p = A + 1, m = A - 1, t = 2 * std::sqrt(A) * alpha;
        double b0, b1, b2, a0, a1, a2;
        if (settings.high)
        {
            b0 = A * (p + m * c + t); b1 = -2 * A * (m + p * c); b2 = A * (p + m * c - t);
            a0 = p - m * c + t; a1 = 2 * (m - p * c); a2 = p - m * c - t;
        }
        else
        {
            b0 = A * (p - m * c + t); b1 = 2 * A * (m - p * c); b2 = A * (p - m * c - t);
            a0 = p + m * c + t; a1 = -2 * (m + p * c); a2 = p + m * c - t;
        }
        return {b0/a0,b1/a0,b2/a0,a1/a0,a2/a0};
    }
    // QSH1, uint32 high=0/1 followed by three binary32 LE fields Hz/gain/Q.
    // History and transition phase are excluded; malformed state fails atomically.
    static bool encodeState(const QShelfSettings& settings,
                            std::array<std::uint8_t,stateSize>& bytes) noexcept
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        if (!validSettings(settings)) return false;
        std::array<std::uint8_t,stateSize> candidate{};
        writeLE(candidate.data(),0x31485351u);
        writeLE(candidate.data()+4,settings.high ? 1u : 0u);
        writeLE(candidate.data()+8,std::bit_cast<std::uint32_t>(settings.frequencyHz));
        writeLE(candidate.data()+12,std::bit_cast<std::uint32_t>(settings.gainDb));
        writeLE(candidate.data()+16,std::bit_cast<std::uint32_t>(settings.q));
        bytes=candidate; return true;
    }
    static bool decodeState(const void* data, std::size_t size, QShelfSettings& settings) noexcept
    {
        if (!data || size!=stateSize) return false;
        const auto* bytes=static_cast<const std::uint8_t*>(data);
        if (readLE(bytes)!=0x31485351u || readLE(bytes+4)>1) return false;
        const QShelfSettings candidate{readLE(bytes+4)==1,std::bit_cast<float>(readLE(bytes+8)),
            std::bit_cast<float>(readLE(bytes+12)),std::bit_cast<float>(readLE(bytes+16))};
        if (!validSettings(candidate)) return false;
        settings=candidate; return true;
    }

    bool prepare(const QShelfSettings& settings, double sampleRate) noexcept
    {
        release();
        if (!validSettings(settings) || !supportedInternalProcessingSampleRate(sampleRate)) return false;
        rate=sampleRate; fadeFrames=static_cast<std::uint32_t>(sampleRate)/50u;
        requested=settings; prepared=true; reset(); return true;
    }
    bool setSettings(const QShelfSettings& settings) noexcept
    {
        if (!prepared || !validSettings(settings)) return false;
        requested=settings; return true;
    }
    void release() noexcept
    {
        prepared=false; rate=0; requested={}; banks={}; active=0;
        fading=false; fadePosition=0; fadeFrames=1;
    }
    void reset() noexcept
    {
        if (prepared)
        { initialise(banks[0],requested); initialise(banks[1],requested); }
        else banks={};
        active=0; fading=false; fadePosition=0;
    }
    bool isPrepared() const noexcept { return prepared; }
    void process(float* left, float* right, std::size_t frames) noexcept
    {
        if (!prepared)
        { std::fill_n(left,frames,0.f); std::fill_n(right,frames,0.f); return; }
        if (!fading && requested!=banks[active].settings) beginFade();
        for (std::size_t frame=0; frame<frames; ++frame)
        {
            const double weight=fading ? double(fadePosition+1)/fadeFrames : 0;
            for (std::size_t channel=0; channel<2; ++channel)
            {
                auto& sample=(channel==0 ? left : right)[frame];
                if (!std::isfinite(sample)) { clearChannel(channel); sample=0; continue; }
                const double input=sample;
                const double first=tick(banks[active],channel,input);
                const double second=fading ? tick(banks[1-active],channel,input) : first;
                const double limit=double(std::numeric_limits<float>::max());
                if (!std::isfinite(first) || !std::isfinite(second) || std::abs(first)>limit || std::abs(second)>limit)
                { clearChannel(channel); sample=0; continue; }
                const double output=fading ? (1-weight)*first+weight*second : first;
                if (!std::isfinite(output) || std::abs(output)>limit)
                { clearChannel(channel); sample=0; }
                else sample=static_cast<float>(output);
            }
            if (fading && ++fadePosition==fadeFrames)
            {
                active=1-active; fading=false;
                if (requested!=banks[active].settings) beginFade(true);
            }
        }
    }

private:
    struct History { double z1=0,z2=0; };
    struct Bank
    {
        QShelfSettings settings;
        EqCoefficients coefficients;
        std::array<History,2> history{};
    };
    void initialise(Bank& bank,const QShelfSettings& settings) noexcept
    {
        bank={}; bank.settings=settings; bank.coefficients=coefficients(settings,rate);
    }
    void beginFade(bool sourceJustProcessed=false) noexcept
    {
        if (!sourceJustProcessed || banks[1-active].settings!=requested)
            initialise(banks[1-active],requested);
        fadePosition=0; fading=true;
    }
    void clearChannel(std::size_t channel) noexcept
    {
        banks[0].history[channel]={}; banks[1].history[channel]={};
    }
    static double tick(Bank& bank,std::size_t channel,double input) noexcept
    {
        if (bank.settings.gainDb==0) return input; // Includes signed-zero unity.
        const auto& c=bank.coefficients; auto& h=bank.history[channel];
        const double output=c.b0*input+h.z1;
        h.z1=c.b1*input-c.a1*output+h.z2;
        h.z2=c.b2*input-c.a2*output;
        return output;
    }
    static void writeLE(std::uint8_t* bytes,std::uint32_t word) noexcept
    { for(unsigned i=0;i<4;++i) bytes[i]=static_cast<std::uint8_t>(word>>(8*i)); }
    static std::uint32_t readLE(const std::uint8_t* bytes) noexcept
    {
        return std::uint32_t{bytes[0]}|(std::uint32_t{bytes[1]}<<8)
            |(std::uint32_t{bytes[2]}<<16)|(std::uint32_t{bytes[3]}<<24);
    }
    std::array<Bank,2> banks{};
    QShelfSettings requested;
    double rate=0;
    std::uint32_t fadeFrames=1,fadePosition=0;
    std::size_t active=0;
    bool prepared=false,fading=false;
};
}
