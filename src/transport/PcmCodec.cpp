#include "PcmCodec.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace aura
{
namespace
{
uint32_t readLittle(const std::byte* p,unsigned count) noexcept
{
    uint32_t value=0;for(unsigned i=0;i<count;++i)value|=(uint32_t)std::to_integer<unsigned char>(p[i])<<(8*i);return value;
}
template <unsigned width>
uint32_t readLittle(const std::byte* p) noexcept
{
    if constexpr (std::endian::native == std::endian::little && width == 4)
    {
        uint32_t value;
        std::memcpy(&value, p, sizeof(value));
        return value;
    }
    else if constexpr (std::endian::native == std::endian::little && width == 2)
    {
        uint16_t value;
        std::memcpy(&value, p, sizeof(value));
        return value;
    }
    else return readLittle(p, width);
}
template <unsigned width>
void writeLittle(std::byte* p,uint32_t value) noexcept
{
    if constexpr (std::endian::native == std::endian::little && width == 4)
        std::memcpy(p,&value,4);
    else if constexpr (std::endian::native == std::endian::little && width == 2)
    {
        const auto word = static_cast<uint16_t>(value);
        std::memcpy(p,&word,2);
    }
    else
        for(unsigned i=0;i<width;++i)p[i]=static_cast<std::byte>((value>>(8*i))&255u);
}
}
uint64_t PcmCodec::mixSeed(uint64_t& x) noexcept
{
    x+=0x9e3779b97f4a7c15ULL;uint64_t z=x;z=(z^(z>>30))*0xbf58476d1ce4e5b9ULL;z=(z^(z>>27))*0x94d049bb133111ebULL;return z^(z>>31);
}
const PcmCodec::DownmixLayout* PcmCodec::downmixLayout(uint32_t channels, uint32_t mask) noexcept
{
    static constexpr DownmixLayout twoOne{"2.1", 0, 0.0}, threeZero{"3.0", 1, 4.65}, quad{"4.0", 1, 4.65};
    static constexpr DownmixLayout surroundFour{"4.0", 2, 7.66}, quadWithLfe{"4.1", 1, 4.65};
    static constexpr DownmixLayout fiveZero{"5.0", 2, 7.66}, fiveOne{"5.1", 2, 7.66};
    static constexpr DownmixLayout sixOne{"6.1", 3, 9.89}, sevenOne{"7.1", 3, 9.89};
    switch (mask)
    {
        case 0x0b: return channels == 3 ? &twoOne : nullptr;
        case 0x07: return channels == 3 ? &threeZero : nullptr;
        case 0x33: return channels == 4 ? &quad : nullptr;
        case 0x107: return channels == 4 ? &surroundFour : nullptr;
        case 0x3b: return channels == 5 ? &quadWithLfe : nullptr;
        case 0x37: case 0x607: return channels == 5 ? &fiveZero : nullptr;
        case 0x3f: case 0x60f: return channels == 6 ? &fiveOne : nullptr;
        case 0x70f: return channels == 7 ? &sixOne : nullptr;
        case 0x63f: return channels == 8 ? &sevenOne : nullptr;
        default: return nullptr;
    }
}
bool PcmCodec::prepare(Format f,Dither d,uint64_t seed,size_t maxFrames,DecodePolicy policy) noexcept
{
    prepared=false;stats={};error=Error::invalidFormat;
    if(policy!=DecodePolicy::stereoOnly&&policy!=DecodePolicy::surroundToStereo)return false;
    const bool stereo=f.channels==2&&(f.channelMask==0||f.channelMask==3);
    const auto* surround = policy == DecodePolicy::surroundToStereo ? downmixLayout(f.channels, f.channelMask) : nullptr;
    if(f.sampleRate<8000||f.sampleRate>384000||(!stereo&&!surround)||f.blockAlign!=f.channels*(f.containerBits/8)
       ||(surround&&d!=Dither::off)
       ||maxFrames==0||maxFrames>1048576||seed==0||(d!=Dither::off&&d!=Dither::tpdf))return false;
    if(f.type==Type::float32)
    {if(f.containerBits!=32||f.validBits!=32||d!=Dither::off)return false;}
    else if(f.type==Type::signedInteger)
    {if(!((f.containerBits==16&&f.validBits==16)||(f.containerBits==24&&(f.validBits==20||f.validBits==24))||(f.containerBits==32&&(f.validBits==20||f.validBits==24||f.validBits==32))))return false;}
    else return false;
    if(surround)
    {
        // WAVEFORMATEXTENSIBLE interleaves channels in ascending speaker-bit order.
        constexpr double side=0.707106781186547524400844362104849039;
        const double gain=1.0/(1.0+surround->summedSpeakers*side);
        for(auto& row:downmix)for(auto& coefficient:row)coefficient=0;
        unsigned channel = 0;
        for (auto remaining = f.channelMask; remaining; remaining &= remaining - 1, ++channel)
        {
            const auto speaker = uint32_t(1) << std::countr_zero(remaining);
            switch (speaker)
            {
                case 0x01: downmix[0][channel] = gain; break;
                case 0x02: downmix[1][channel] = gain; break;
                case 0x04: case 0x100: downmix[0][channel] = downmix[1][channel] = side * gain; break;
                case 0x10: case 0x200: downmix[0][channel] = side * gain; break;
                case 0x20: case 0x400: downmix[1][channel] = side * gain; break;
            }
        }
    }
    layout=f;mode=d;maximum=maxFrames;random[0]=mixSeed(seed);random[1]=mixSeed(seed);
    if(!random[0])random[0]=1;if(!random[1])random[1]=2;
    prepared=true;error=Error::none;return true;
}
bool PcmCodec::overlaps(const void* a,size_t an,const void* b,size_t bn) noexcept
{
    if(!an||!bn)return false;
    const auto aa=reinterpret_cast<uintptr_t>(a),bb=reinterpret_cast<uintptr_t>(b);
    if(an>std::numeric_limits<uintptr_t>::max()-aa||bn>std::numeric_limits<uintptr_t>::max()-bb)return true;
    return aa<bb+bn&&bb<aa+an;
}
bool PcmCodec::buffers(const void* packed,size_t bytes,const void* l,size_t ln,const void* r,size_t rn) noexcept
{
    if(!prepared)return fail(Error::invalidFormat);
    if(ln!=rn||ln>maximum||bytes<ln*layout.blockAlign||(!packed&&ln)||(!l&&ln)||(!r&&ln))return fail(Error::invalidBuffer);
    if(ln && (reinterpret_cast<uintptr_t>(l)%alignof(float) || reinterpret_cast<uintptr_t>(r)%alignof(float)))return fail(Error::invalidBuffer);
    const auto planarBytes=ln*sizeof(float),packedBytes=ln*layout.blockAlign;
    if(overlaps(packed,packedBytes,l,planarBytes)||overlaps(packed,packedBytes,r,planarBytes)||overlaps(l,planarBytes,r,planarBytes))return fail(Error::overlappingBuffers);
    error=Error::none;return true;
}
double PcmCodec::uniform(int channel) noexcept
{
    auto x=random[channel];x^=x>>12;x^=x<<25;x^=x>>27;random[channel]=x;
    return (double)((x*2685821657736338717ULL)>>11)*(1.0/9007199254740992.0);
}
bool PcmCodec::decode(std::span<const std::byte> bytes,std::span<float> l,std::span<float> r) noexcept
{
    if(!buffers(bytes.data(),bytes.size(),l.data(),l.size(),r.data(),r.size()))return false;
    if (layout.channels == 2)
    {
        uint64_t invalid = 0;
        if (layout.type == Type::float32)
        {
            constexpr uint32_t exponent = 0x7f800000;
            const auto* packed = bytes.data();
            for (size_t frame = 0; frame < l.size(); ++frame, packed += 8)
            {
                const auto left = readLittle<4>(packed), right = readLittle<4>(packed + 4);
                invalid += (left & exponent) == exponent;
                invalid += (right & exponent) == exponent;
                l[frame] = std::bit_cast<float>(left);
                r[frame] = std::bit_cast<float>(right);
            }
            if (!invalid) return true;
            stats.nonFiniteSamples += invalid;
        }
        else
        {
            const int paddingBits = layout.containerBits - layout.validBits;
            const uint32_t paddingMask = (uint32_t(1) << paddingBits) - 1;
            const uint32_t sign = uint32_t(1) << (layout.validBits - 1);
            const double unit = 1.0 / double(sign);
            const auto sample = [=](uint32_t bits)
            {
                const auto signExtended = ((bits >> paddingBits) ^ sign) - sign;
                return static_cast<float>(std::bit_cast<int32_t>(signExtended) * unit);
            };
            const auto decodeInteger = [&]<unsigned width>()
            {
                const auto* packed = bytes.data();
                for (size_t frame = 0; frame < l.size(); ++frame, packed += 2 * width)
                {
                    const auto left = readLittle<width>(packed), right = readLittle<width>(packed + width);
                    invalid += (left & paddingMask) != 0;
                    invalid += (right & paddingMask) != 0;
                    l[frame] = sample(left);
                    r[frame] = sample(right);
                }
            };
            switch (layout.containerBits)
            {
                case 16: decodeInteger.operator()<2>(); break;
                case 24: decodeInteger.operator()<3>(); break;
                default: decodeInteger.operator()<4>(); break;
            }
            if (!invalid) return true;
            stats.invalidPaddingSamples += invalid;
        }
        std::fill(l.begin(), l.end(), 0.f);
        std::fill(r.begin(), r.end(), 0.f);
        return fail(layout.type == Type::float32 ? Error::nonFinite : Error::invalidPadding);
    }
    const auto decodeSurround = [&]<unsigned width, bool floating>()
    {
        constexpr uint32_t exponent = 0x7f800000u;
        const unsigned paddingBits = layout.containerBits - layout.validBits;
        const auto paddingMask = (uint32_t{1} << paddingBits) - 1;
        const auto sign = uint32_t{1} << (layout.validBits - 1);
        const auto modulus = int64_t{1} << layout.validBits;
        const double reciprocal = std::ldexp(1.0, 1 - int(layout.validBits));
        uint64_t invalid = 0;
        for (size_t frame = 0; frame < l.size(); ++frame)
        {
            double left = 0, right = 0;
            const auto* packed = bytes.data() + frame * layout.blockAlign;
            for (unsigned channel = 0; channel < layout.channels; ++channel, packed += width)
            {
                const auto bits = readLittle<width>(packed);
                const bool malformed = floating ? (bits & exponent) == exponent : (bits & paddingMask) != 0;
                // Validate every channel, even LFE, before using its mix coefficients.
                if (malformed) { ++invalid; continue; }
                const auto leftGain = downmix[0][channel], rightGain = downmix[1][channel];
                if (leftGain == 0 && rightGain == 0) continue;
                double value;
                if constexpr (floating)
                    value = std::bit_cast<float>(bits);
                else
                {
                    const auto code = bits >> paddingBits;
                    value = (int64_t(code) - ((code & sign) ? modulus : 0)) * reciprocal;
                }
                left += leftGain * value;
                right += rightGain * value;
            }
            l[frame] = static_cast<float>(left);
            r[frame] = static_cast<float>(right);
        }
        if (!invalid) return true;
        std::fill(l.begin(), l.end(), 0.f);
        std::fill(r.begin(), r.end(), 0.f);
        if constexpr (floating) stats.nonFiniteSamples += invalid;
        else stats.invalidPaddingSamples += invalid;
        return fail(floating ? Error::nonFinite : Error::invalidPadding);
    };
    if (layout.type == Type::float32) return decodeSurround.operator()<4, true>();
    switch (layout.containerBits)
    {
        case 16: return decodeSurround.operator()<2, false>();
        case 24: return decodeSurround.operator()<3, false>();
        default: return decodeSurround.operator()<4, false>();
    }
}
bool PcmCodec::encode(std::span<const float> l,std::span<const float> r,std::span<std::byte> bytes, uint32_t* programmeFrames) noexcept
{
    if (programmeFrames) *programmeFrames = 0;
    if(layout.channels!=2)return fail(Error::invalidFormat);
    if(!buffers(bytes.data(),bytes.size(),l.data(),l.size(),r.data(),r.size()))return false;
    constexpr uint32_t absoluteMask = 0x7fffffffu, infinity = 0x7f800000u;
    constexpr auto activityFloor = std::bit_cast<uint32_t>(1e-7f);
    const auto rejectNonFinite = [&](uint64_t count)
    {
        stats.nonFiniteSamples += count;
        std::fill_n(bytes.data(), l.size() * layout.blockAlign, std::byte(0));
        return fail(Error::nonFinite);
    };
    uint32_t activity = 0;
    if(layout.type==Type::float32)
    {
        uint64_t nonfinite = 0;
        auto* packed = bytes.data();
        for (size_t n = 0; n < l.size(); ++n, packed += 8)
        {
            const auto left = std::bit_cast<uint32_t>(l[n]), right = std::bit_cast<uint32_t>(r[n]);
            const auto leftMagnitude = left & absoluteMask, rightMagnitude = right & absoluteMask;
            nonfinite += leftMagnitude >= infinity;
            nonfinite += rightMagnitude >= infinity;
            writeLittle<4>(packed, left);
            writeLittle<4>(packed + 4, right);
            if (programmeFrames && (leftMagnitude > activityFloor || rightMagnitude > activityFloor)) ++activity;
        }
        if (nonfinite) return rejectNonFinite(nonfinite);
        if (programmeFrames) *programmeFrames = activity;
        return true;
    }
    const int64_t scale=int64_t(1)<<(layout.validBits-1);
    const auto paddingBits = layout.containerBits - layout.validBits;
    const bool dither = mode == Dither::tpdf;
    const auto leftRandomAtStart = random[0], rightRandomAtStart = random[1];
    uint64_t clippedSamples = 0;
    const auto quantize = [&](double value, int channel)
    {
        bool clipped=value< -1||value>=1;
        int64_t quantized;
        if(value< -1)quantized=-scale;
        else if(value>=1)quantized=scale-1;
        else
        {
            double noise=0;
            if(dither) { const double first=uniform(channel); const double second=uniform(channel); noise=first-second; }
            // Round nearest, exact half-way ties away from zero. TPDF is optional
            // +/-1 LSB triangular noise, not a change in nominal signal gain.
            const double scaled = value * static_cast<double>(scale) + noise;
            // The magnitude is at most 2^31 + 1. Truncation is safe, and
            // subtracting its integer result gives the exact fractional part.
            quantized = static_cast<int64_t>(scaled);
            const double fraction = scaled - static_cast<double>(quantized);
            quantized += (fraction >= 0.5) - (fraction <= -0.5);
            if(quantized< -scale){quantized=-scale;clipped=true;}
            if(quantized>scale-1){quantized=scale-1;clipped=true;}
        }
        if(clipped)++clippedSamples;
        return static_cast<uint32_t>(quantized) << paddingBits;
    };
    // A block has a single container width. Write one stereo frame at a time
    // and retain the left/right dither advancement order.
    const auto encodeInteger = [&]<unsigned width>()
    {
        auto* packed = bytes.data();
        for (size_t n = 0; n < l.size(); ++n, packed += 2 * width)
        {
            const float leftInput = l[n], rightInput = r[n];
            const auto leftMagnitude = std::bit_cast<uint32_t>(leftInput) & absoluteMask;
            const auto rightMagnitude = std::bit_cast<uint32_t>(rightInput) & absoluteMask;
            if (leftMagnitude >= infinity || rightMagnitude >= infinity)
            {
                // The prefix is finite. Count the rejected frame and the rest
                // before silencing the block and restoring its dither state.
                uint64_t nonfinite = 0;
                for (size_t bad = n; bad < l.size(); ++bad)
                {
                    nonfinite += !std::isfinite(l[bad]);
                    nonfinite += !std::isfinite(r[bad]);
                }
                random[0] = leftRandomAtStart;
                random[1] = rightRandomAtStart;
                return rejectNonFinite(nonfinite);
            }
            const auto left = quantize(leftInput, 0), right = quantize(rightInput, 1);
            writeLittle<width>(packed, left);
            writeLittle<width>(packed + width, right);
            if (programmeFrames && ((left && leftMagnitude > activityFloor) || (right && rightMagnitude > activityFloor)))
                ++activity;
        }
        return true;
    };
    bool ok;
    switch (layout.containerBits)
    {
        case 16: ok = encodeInteger.operator()<2>(); break;
        case 24: ok = encodeInteger.operator()<3>(); break;
        default: ok = encodeInteger.operator()<4>(); break;
    }
    if (!ok) return false;
    stats.clippedSamples += clippedSamples;
    if (programmeFrames) *programmeFrames = activity;
    return true;
}
}
