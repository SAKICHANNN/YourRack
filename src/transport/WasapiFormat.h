#pragma once
#include "PcmCodec.h"
#include "OutputSampleFormat.h"
#include "audio/SampleRates.h"
#include <mmreg.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>

namespace aura
{
inline bool readOutputMixSampleRate(const WAVEFORMATEX* wave, uint32_t& rate) noexcept
{
    // GetMixFormat describes the shared engine, not the requested output PCM.
    // Its channels/sample representation must not gate a stereo exclusive client.
    if (!wave || !supportedAudioSampleRate(wave->nSamplesPerSec)) return false;
    rate = wave->nSamplesPerSec; return true;
}
inline bool decodeWaveFormat(const WAVEFORMATEX* wave, PcmCodec::Format& result,
    PcmCodec::DecodePolicy policy = PcmCodec::DecodePolicy::stereoOnly) noexcept
{
    if (!wave || wave->nAvgBytesPerSec != uint64_t(wave->nSamplesPerSec) * wave->nBlockAlign)
        return false;
    PcmCodec::Format candidate{wave->nSamplesPerSec,wave->nChannels,wave->wBitsPerSample,wave->wBitsPerSample,wave->nBlockAlign,PcmCodec::Type::signedInteger};
    if (wave->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        if (wave->cbSize != 22) return false;
        const auto& extended = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wave);
        candidate.channelMask = extended.dwChannelMask;
        candidate.validBits = extended.Samples.wValidBitsPerSample;
        if (IsEqualGUID(extended.SubFormat,KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) candidate.type=PcmCodec::Type::float32;
        else if (!IsEqualGUID(extended.SubFormat,KSDATAFORMAT_SUBTYPE_PCM)) return false;
    }
    else
    {
        if (wave->nChannels != 2 || wave->cbSize != 0) return false;
        if (wave->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) candidate.type=PcmCodec::Type::float32;
        else if (wave->wFormatTag != WAVE_FORMAT_PCM) return false;
    }
    PcmCodec validator;
    if (!validator.prepare(candidate, PcmCodec::Dither::off, 1, 65536, policy)) return false;
    result=candidate; return true;
}
inline WAVEFORMATEXTENSIBLE encodeWaveFormat(PcmCodec::Format format) noexcept
{
    WAVEFORMATEXTENSIBLE result{};
    result.Format={WAVE_FORMAT_EXTENSIBLE,format.channels,format.sampleRate,uint32_t(format.sampleRate*format.blockAlign),format.blockAlign,format.containerBits,22};
    result.Samples.wValidBitsPerSample=format.validBits;
    result.dwChannelMask=SPEAKER_FRONT_LEFT|SPEAKER_FRONT_RIGHT;
    result.SubFormat=format.type==PcmCodec::Type::float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
    return result;
}
// The shared engine's mix rate is only a legacy default. An explicit exclusive
// capture request is independent of that engine, with one exact representation
// and no closest-match/rate/container fallback. Query and startup share this.
template <typename Probe>
HRESULT selectExclusiveCaptureWaveFormat(uint32_t requestedRate, const WAVEFORMATEX* legacyMix,
    bool pcm24In32, WAVEFORMATEXTENSIBLE& selectedWave, PcmCodec::Format& selectedPcm, Probe&& probe)
{
    if (requestedRate && !supportedAudioSampleRate(requestedRate)) return E_INVALIDARG;
    const auto rate = requestedRate ? requestedRate : legacyMix ? legacyMix->nSamplesPerSec : 0;
    if (!supportedAudioSampleRate(rate)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    const PcmCodec::Format pcm{rate, 2, uint16_t(pcm24In32 ? 32 : 24), 24,
        uint16_t(pcm24In32 ? 8 : 6), PcmCodec::Type::signedInteger};
    const auto wave = encodeWaveFormat(pcm);
    const auto hr = probe(&wave.Format);
    if (hr != S_OK) return FAILED(hr) ? hr : AUDCLNT_E_UNSUPPORTED_FORMAT;
    selectedWave = wave; selectedPcm = pcm;
    return S_OK;
}
inline constexpr unsigned outputCandidateCount = 7;
inline constexpr PcmCodec::Format outputCandidates(uint32_t rate, unsigned index) noexcept
{
    using Type=PcmCodec::Type;
    switch(index)
    {
        case 0: return {rate,2,32,32,8,Type::float32};
        case 1: return {rate,2,32,32,8,Type::signedInteger};
        case 2: return {rate,2,32,24,8,Type::signedInteger};
        case 3: return {rate,2,24,24,6,Type::signedInteger};
        case 4: return {rate,2,32,20,8,Type::signedInteger};
        case 5: return {rate,2,24,20,6,Type::signedInteger};
        default:return {rate,2,16,16,4,Type::signedInteger};
    }
}
// Queries and real startup use the same exact admission policy. Closest shared
// formats are never accepted by the callback: only S_OK admits a candidate.
// Stand-alone EX cannot represent padding/valid bits. Try it only for equivalent
// exclusive stereo layouts (Microsoft Core Audio "Device Formats").
template <typename Probe>
HRESULT selectOutputWaveFormat(uint32_t rate, OutputSampleFormat requested, bool exclusive,
    WAVEFORMATEXTENSIBLE& selectedWave, PcmCodec::Format& selectedPcm, Probe&& probe)
{
    if (!validOutputSampleFormat(requested)) return E_INVALIDARG;
    for (unsigned index = 0; index < outputCandidateCount; ++index)
    {
        const auto pcm = outputCandidates(rate, index);
        if (!outputSampleFormatCandidateMatches(requested, pcm)) continue;
        auto wave = encodeWaveFormat(pcm);
        auto hr = probe(&wave.Format);
        if (hr == S_OK) { selectedWave = wave; selectedPcm = pcm; return S_OK; }
        if (FAILED(hr) && hr != AUDCLNT_E_UNSUPPORTED_FORMAT) return hr;
        if (exclusive && requested != OutputSampleFormat::automatic && pcm.containerBits == pcm.validBits)
        {
            wave.Format.wFormatTag = pcm.type == PcmCodec::Type::float32 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
            wave.Format.cbSize = 0;
            hr = probe(&wave.Format);
            if (hr == S_OK) { selectedWave = wave; selectedPcm = pcm; return S_OK; }
            if (FAILED(hr) && hr != AUDCLNT_E_UNSUPPORTED_FORMAT) return hr;
        }
    }
    // Auto must retain every historically accepted EXTENSIBLE choice. Only
    // after that entire pass fails may an equivalent plain EX layout be chosen.
    if (exclusive && requested == OutputSampleFormat::automatic)
    {
        for (unsigned index = 0; index < outputCandidateCount; ++index)
        {
            const auto pcm = outputCandidates(rate, index);
            if (pcm.containerBits != pcm.validBits) continue;
            auto wave = encodeWaveFormat(pcm);
            wave.Format.wFormatTag = pcm.type == PcmCodec::Type::float32 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
            wave.Format.cbSize = 0;
            const auto hr = probe(&wave.Format);
            if (hr == S_OK) { selectedWave = wave; selectedPcm = pcm; return S_OK; }
            if (FAILED(hr) && hr != AUDCLNT_E_UNSUPPORTED_FORMAT) return hr;
        }
    }
    return AUDCLNT_E_UNSUPPORTED_FORMAT;
}
}
