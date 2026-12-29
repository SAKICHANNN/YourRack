#pragma once
#include "PcmCodec.h"
#include <initializer_list>
#include <string_view>

namespace aura
{
// The exact client PCM representation, independent of rate/mode and engine mix.
enum class OutputSampleFormat { automatic, float32, pcm32, pcm24In32, pcm24, pcm20In32, pcm20, pcm16 };
inline constexpr const char* outputSampleFormatToken(OutputSampleFormat format) noexcept
{
    switch (format)
    {
        case OutputSampleFormat::automatic: return "auto";
        case OutputSampleFormat::float32: return "float32";
        case OutputSampleFormat::pcm32: return "pcm32";
        case OutputSampleFormat::pcm24In32: return "pcm24-in32";
        case OutputSampleFormat::pcm24: return "pcm24";
        case OutputSampleFormat::pcm20In32: return "pcm20-in32";
        case OutputSampleFormat::pcm20: return "pcm20";
        case OutputSampleFormat::pcm16: return "pcm16";
    }
    return "";
}
inline constexpr bool validOutputSampleFormat(OutputSampleFormat format) noexcept
{ return *outputSampleFormatToken(format) != '\0'; }
inline constexpr bool parseOutputSampleFormatToken(std::string_view token, OutputSampleFormat& result) noexcept
{
    for (auto format : {OutputSampleFormat::automatic, OutputSampleFormat::float32, OutputSampleFormat::pcm32,
        OutputSampleFormat::pcm24In32, OutputSampleFormat::pcm24, OutputSampleFormat::pcm20In32,
        OutputSampleFormat::pcm20, OutputSampleFormat::pcm16})
    {
        if (token == outputSampleFormatToken(format)) { result = format; return true; }
    }
    return false;
}
inline constexpr bool outputSampleFormatCandidateMatches(OutputSampleFormat requested, const PcmCodec::Format& candidate) noexcept
{
    if (requested == OutputSampleFormat::automatic) return true;
    if (requested == OutputSampleFormat::float32)
        return candidate.type == PcmCodec::Type::float32 && candidate.containerBits == 32 && candidate.validBits == 32;
    if (candidate.type != PcmCodec::Type::signedInteger) return false;
    switch (requested)
    {
        case OutputSampleFormat::pcm32: return candidate.containerBits == 32 && candidate.validBits == 32;
        case OutputSampleFormat::pcm24In32: return candidate.containerBits == 32 && candidate.validBits == 24;
        case OutputSampleFormat::pcm24: return candidate.containerBits == 24 && candidate.validBits == 24;
        case OutputSampleFormat::pcm20In32: return candidate.containerBits == 32 && candidate.validBits == 20;
        case OutputSampleFormat::pcm20: return candidate.containerBits == 24 && candidate.validBits == 20;
        case OutputSampleFormat::pcm16: return candidate.containerBits == 16 && candidate.validBits == 16;
        default: return false;
    }
}
}
