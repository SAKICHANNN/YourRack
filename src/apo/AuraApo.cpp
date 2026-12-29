#include "AuraApo.h"
#include "LockedMemory.h"
#include "audio/ParametricEqKernel.h"
#include "audio/CrossfeedKernel.h"
#include "audio/StereoFieldProfile.h"
#include "audio/PeakLimiterKernel.h"
#include "audio/ChannelAlignmentKernel.h"
#include <xmmintrin.h>
#include <emmintrin.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <iterator>
#include <cwchar>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>

namespace aura::apo
{
namespace
{
std::atomic<ULONG> objects{0}, serverLocks{0};

enum class Stage : std::uint8_t { eq, crossfeed, stereoField, alignment, limiter };
using StageOrder = std::array<Stage, 5>;
constexpr StageOrder legacyStageOrder{Stage::eq, Stage::crossfeed, Stage::stereoField, Stage::alignment, Stage::limiter};

// CAPX DWORD. Each of the five three-bit fields must contain a different
// stage ID. Absent effects still have a slot so overlays cannot reorder them.
bool decodeStageOrder(std::uint32_t packed, StageOrder& order) noexcept
{
    if ((packed & ~0x7fffu) != 0xA7010000u) return false;
    StageOrder decoded{};
    unsigned seen = 0;
    for (size_t index = 0; index < decoded.size(); ++index)
    {
        const auto stage = (packed >> (3 * index)) & 7u;
        if (stage >= decoded.size() || (seen & (1u << stage))) return false;
        seen |= 1u << stage;
        decoded[index] = static_cast<Stage>(stage);
    }
    order = decoded;
    return true;
}

bool stereoFieldActive(const StereoFieldSettings& settings) noexcept
{
    return settings.widthPercent != 100 || settings.gainDb != 0 || settings.swapChannels;
}

bool finite(float x) noexcept
{
    return (std::bit_cast<std::uint32_t>(x) & 0x7f800000u) != 0x7f800000u;
}
template <bool applyGain>
void processPlainGain(const float* source, float* destination, size_t samples, float gain) noexcept
{
    // Classify by exponent without doing arithmetic on subnormals or NaNs.
    const auto exponentMask = _mm_set1_epi32(0x7f800000);
    const auto multiplier = _mm_set1_ps(gain);
    size_t i = 0;
    for (; i + 4 <= samples; i += 4)
    {
        const auto input = _mm_loadu_ps(source + i);
        const auto exponent = _mm_and_si128(_mm_castps_si128(input), exponentMask);
        const auto invalid = _mm_castsi128_ps(_mm_cmpeq_epi32(exponent, exponentMask));
        auto output = _mm_andnot_ps(invalid, input);
        if constexpr (applyGain) output = _mm_mul_ps(output, multiplier);
        _mm_storeu_ps(destination + i, output);
    }
    for (; i < samples; ++i)
    {
        const float sample = finite(source[i]) ? source[i] : 0.f;
        if constexpr (applyGain) destination[i] = sample * gain;
        else destination[i] = sample;
    }
}
bool propertySignature(UINT32 value) noexcept
{
    return value == APO_CONNECTION_PROPERTY_SIGNATURE || value == APO_CONNECTION_PROPERTY_V2_SIGNATURE;
}
bool bufferRange(UINT_PTR pointer, UINT32 frames, UINT32 channels) noexcept
{
    const auto bytes = static_cast<UINT_PTR>(frames) * channels * sizeof(float);
    return pointer != 0 && (pointer % (channels * sizeof(float)) == 0 || pointer % 16 == 0) &&
           pointer <= std::numeric_limits<UINT_PTR>::max() - bytes;
}
bool partialOverlap(UINT_PTR a, UINT_PTR aBytes, UINT_PTR b, UINT_PTR bBytes) noexcept
{
    return a != b && a < b + bBytes && b < a + aBytes;
}
bool supportedChannelMask(DWORD channels, DWORD mask) noexcept
{
    switch (channels)
    {
        case 1: return mask == 0 || mask == KSAUDIO_SPEAKER_MONO;
        case 2: return mask == 0 || mask == KSAUDIO_SPEAKER_STEREO;
        case 3: return mask == KSAUDIO_SPEAKER_2POINT1 || mask == KSAUDIO_SPEAKER_3POINT0;
        case 4: return mask == KSAUDIO_SPEAKER_3POINT1 || mask == KSAUDIO_SPEAKER_QUAD || mask == KSAUDIO_SPEAKER_SURROUND;
        case 5: return mask == KSAUDIO_SPEAKER_5POINT0
            || mask == (KSAUDIO_SPEAKER_QUAD | SPEAKER_LOW_FREQUENCY)
            || mask == (KSAUDIO_SPEAKER_5POINT1_SURROUND & ~SPEAKER_LOW_FREQUENCY);
        case 6: return mask == KSAUDIO_SPEAKER_5POINT1 || mask == KSAUDIO_SPEAKER_5POINT1_SURROUND;
        case 7: return mask == KSAUDIO_SPEAKER_7POINT0
            || mask == (KSAUDIO_SPEAKER_5POINT1_SURROUND | SPEAKER_BACK_CENTER);
        case 8: return mask == KSAUDIO_SPEAKER_7POINT1_WIDE || mask == KSAUDIO_SPEAKER_7POINT1_SURROUND;
        default: return false;
    }
}
struct EndpointFormat
{
    UNCOMPRESSEDAUDIOFORMAT samples{};
    bool implicitLayout = false;
};
HRESULT readFormat(IAudioMediaType* type, EndpointFormat& result)
{
    if (!type)
        return E_POINTER;
    auto& f = result.samples;
    BOOL compressed = TRUE;
    if (FAILED(type->IsCompressedFormat(&compressed)) || compressed ||
        FAILED(type->GetUncompressedAudioFormat(&f)))
        return APOERR_FORMAT_NOT_SUPPORTED;
    if (f.guidFormatType != floatFormat || !supportedChannelMask(f.dwSamplesPerFrame, f.dwChannelMask) ||
        f.dwBytesPerSampleContainer != 4 || f.dwValidBitsPerSample != 32 ||
        !finite(f.fFramesPerSecond) || f.fFramesPerSecond < 8000 || f.fFramesPerSecond > 384000 ||
        std::floor(f.fFramesPerSecond) != f.fFramesPerSecond)
        return APOERR_FORMAT_NOT_SUPPORTED;
    const auto* wave = type->GetAudioFormat();
    if (!wave || wave->nChannels != f.dwSamplesPerFrame || wave->nSamplesPerSec != f.fFramesPerSecond ||
        wave->wBitsPerSample != 32 || wave->nBlockAlign != f.dwSamplesPerFrame * 4 ||
        wave->nAvgBytesPerSec != wave->nSamplesPerSec * wave->nBlockAlign)
        return APOERR_FORMAT_NOT_SUPPORTED;
    if (wave->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
    {
        if (wave->cbSize != 0 || f.dwSamplesPerFrame > 2) return APOERR_FORMAT_NOT_SUPPORTED;
        result.implicitLayout = f.dwChannelMask == 0;
        return S_OK;
    }
    if (wave->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
        wave->cbSize != sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
        return APOERR_FORMAT_NOT_SUPPORTED;
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wave);
    return ext->SubFormat == floatFormat && ext->Samples.wValidBitsPerSample == 32 &&
                   ext->dwChannelMask == f.dwChannelMask
               ? S_OK : APOERR_FORMAT_NOT_SUPPORTED;
}
bool sameFormat(const EndpointFormat& input, const EndpointFormat& output) noexcept
{
    const auto& a = input.samples;
    const auto& b = output.samples;
    if (a.dwSamplesPerFrame != b.dwSamplesPerFrame || a.fFramesPerSecond != b.fFramesPerSecond) return false;
    if (a.dwChannelMask == b.dwChannelMask) return true;
    const DWORD canonical = a.dwSamplesPerFrame == 1 ? KSAUDIO_SPEAKER_MONO : KSAUDIO_SPEAKER_STEREO;
    return (input.implicitLayout && b.dwChannelMask == canonical)
        || (output.implicitLayout && a.dwChannelMask == canonical);
}
bool alignmentActive(const ChannelAlignmentSettings& settings) noexcept
{
    return settings != ChannelAlignmentSettings{};
}
HNSTIME traversalLatency(const ChannelAlignmentSettings& settings, bool limiterEnabled, UINT32 rate) noexcept
{
    const auto tap = alignmentActive(settings) ? static_cast<UINT32>(std::max(
        ChannelAlignmentKernel::delaySamples(settings.leftDelayMs, rate),
        ChannelAlignmentKernel::delaySamples(settings.rightDelayMs, rate))) : 0u;
    const auto delay = tap + (limiterEnabled ? (rate * 3u + 999u) / 1000u : 0u);
    return static_cast<HNSTIME>((std::uint64_t(delay) * 10000000u + rate - 1u) / rate);
}

// Initialization-only ownership. No device/store reference survives Initialize.
template<class T> struct LocalCom
{
    T* p = nullptr;
    ~LocalCom() { if (p) p->Release(); }
};
struct LocalValue
{
    PROPVARIANT value{};
    ~LocalValue() { PropVariantClear(&value); }
};
HRESULT readLayeredValue(IPropertyStore* const* stores, REFPROPERTYKEY key, PROPVARIANT* value)
{
    for (UINT i = 0; i < 3; ++i)
    {
        const HRESULT status = stores[i]->GetValue(key, value);
        if (FAILED(status) || value->vt != VT_EMPTY) return status;
        PropVariantClear(value);
    }
    return S_OK;
}
HRESULT readCapxSettings(IMMDeviceCollection* collection, float& gain, float& outputGain,
                         EqSettings& eq, CrossfeedSettings& crossfeed, StereoFieldSettings& stereoField,
                         PeakLimiterSettings& limiter, bool& limiterEnabled,
                         ChannelAlignmentSettings& alignment, StageOrder& stages)
{
    if (!collection) return E_POINTER;
    UINT count = 0;
    HRESULT status = collection->GetCount(&count);
    if (FAILED(status)) return status;
    if (!count) return E_INVALIDARG;
    LocalCom<IMMDevice> endpoint;
    status = collection->Item(count - 1, &endpoint.p);
    if (FAILED(status)) return status;
    if (!endpoint.p) return E_POINTER;
    LocalValue activation;
    status = InitPropVariantFromCLSID(propertyStoreContext, &activation.value);
    if (FAILED(status)) return status;
    LocalCom<IAudioSystemEffectsPropertyStore> effects;
    status = endpoint.p->Activate(__uuidof(IAudioSystemEffectsPropertyStore), CLSCTX_INPROC_SERVER,
                                 &activation.value, reinterpret_cast<void**>(&effects.p));
    if (FAILED(status)) return status;
    if (!effects.p) return E_POINTER;
    LocalCom<IPropertyStore> defaults, user, volatileSettings;
    status = effects.p->OpenDefaultPropertyStore(STGM_READ, &defaults.p);
    if (FAILED(status)) return status;
    if (!defaults.p) return E_POINTER;
    status = effects.p->OpenUserPropertyStore(STGM_READ, &user.p);
    if (FAILED(status)) return status;
    if (!user.p) return E_POINTER;
    status = effects.p->OpenVolatilePropertyStore(STGM_READ, &volatileSettings.p);
    if (FAILED(status)) return status;
    if (!volatileSettings.p) return E_POINTER;
    IPropertyStore* const stores[]{volatileSettings.p, user.p, defaults.p};
    LocalValue attenuation, eqValue, crossfeedValue, stereoFieldValue, limiterValue, alignmentValue;
    status = readLayeredValue(stores, attenuationProperty, &attenuation.value);
    if (FAILED(status)) return status;
    if (attenuation.value.vt != VT_EMPTY)
    {
        if (attenuation.value.vt == VT_UI4)
        {
            const auto inputGain = std::bit_cast<float>(static_cast<std::uint32_t>(attenuation.value.ulVal));
            if (!finite(inputGain) || inputGain < 0.001f || inputGain >= 1.f) return E_INVALIDARG;
            gain = inputGain;
        }
        else
        {
            if (attenuation.value.vt != VT_R4 || !finite(attenuation.value.fltVal) ||
                attenuation.value.fltVal < 0 || attenuation.value.fltVal > 1) return E_INVALIDARG;
            gain = attenuation.value.fltVal;
        }
    }
    status = readLayeredValue(stores, eqProperty, &eqValue.value);
    if (FAILED(status)) return status;
    if (eqValue.value.vt != VT_EMPTY && (eqValue.value.vt != VT_BLOB ||
        !ParametricEqKernel::decodeState(eqValue.value.blob.pBlobData, eqValue.value.blob.cbSize, eq)))
        return E_INVALIDARG;
    status = readLayeredValue(stores, crossfeedProperty, &crossfeedValue.value);
    if (FAILED(status)) return status;
    if (crossfeedValue.value.vt != VT_EMPTY && (crossfeedValue.value.vt != VT_BLOB ||
        !CrossfeedKernel::decodeState(crossfeedValue.value.blob.pBlobData, crossfeedValue.value.blob.cbSize, crossfeed)))
        return E_INVALIDARG;
    status = readLayeredValue(stores, stereoFieldProperty, &stereoFieldValue.value);
    if (FAILED(status)) return status;
    if (stereoFieldValue.value.vt != VT_EMPTY && (stereoFieldValue.value.vt != VT_BLOB ||
        !decodeStereoFieldProfile(stereoFieldValue.value.blob.pBlobData, stereoFieldValue.value.blob.cbSize, stereoField)))
        return E_INVALIDARG;
    status = readLayeredValue(stores, limiterProperty, &limiterValue.value);
    if (FAILED(status)) return status;
    if (limiterValue.value.vt != VT_EMPTY)
    {
        if (limiterValue.value.vt != VT_BLOB || !PeakLimiterKernel::decodeState(
            limiterValue.value.blob.pBlobData, limiterValue.value.blob.cbSize, limiter)) return E_INVALIDARG;
        limiterEnabled = true;
    }
    status = readLayeredValue(stores, channelAlignmentProperty, &alignmentValue.value);
    if (FAILED(status)) return status;
    if (alignmentValue.value.vt != VT_EMPTY && (alignmentValue.value.vt != VT_BLOB ||
        !ChannelAlignmentKernel::decodeState(alignmentValue.value.blob.pBlobData,
                                             alignmentValue.value.blob.cbSize, alignment))) return E_INVALIDARG;
    LocalValue order;
    status = readLayeredValue(stores, stageOrderProperty, &order.value);
    if (FAILED(status)) return status;
    if (order.value.vt != VT_EMPTY && (order.value.vt != VT_UI4 || !decodeStageOrder(order.value.ulVal, stages)))
        return E_INVALIDARG;
    LocalValue output;
    status = readLayeredValue(stores, outputAttenuationProperty, &output.value);
    if (FAILED(status)) return status;
    if (output.value.vt == VT_EMPTY) return S_OK;
    if (output.value.vt != VT_UI4) return E_INVALIDARG;
    const auto trim = std::bit_cast<float>(static_cast<std::uint32_t>(output.value.ulVal));
    if (!finite(trim) || trim < 0.001f || trim >= 1.f) return E_INVALIDARG;
    outputGain = trim;
    return S_OK;
}

class GainApo final : public IAudioProcessingObject,
                      public IAudioProcessingObjectRT,
                      public IAudioProcessingObjectConfiguration,
                      public IAudioSystemEffects3
{
public:
    // Includes inline filter histories and ring descriptors. Optional large
    // histories get their own locked pages only during processing preparation.
    static void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept
    { return allocateLockedMemory(bytes); }
    static void operator delete(void* memory) noexcept { freeLockedMemory(memory); }
    static void operator delete(void* memory, const std::nothrow_t&) noexcept
    { freeLockedMemory(memory); }
    GainApo() { ++objects; }
    ~GainApo() { --objects; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id == __uuidof(IUnknown) || id == __uuidof(IAudioProcessingObject))
            *result = static_cast<IAudioProcessingObject*>(this);
        else if (id == __uuidof(IAudioProcessingObjectRT))
            *result = static_cast<IAudioProcessingObjectRT*>(this);
        else if (id == __uuidof(IAudioProcessingObjectConfiguration))
            *result = static_cast<IAudioProcessingObjectConfiguration*>(this);
        else if (id == __uuidof(IAudioSystemEffects))
            *result = static_cast<IAudioSystemEffects2*>(this);
        else if (id == __uuidof(IAudioSystemEffects2))
            *result = static_cast<IAudioSystemEffects2*>(this);
        else if (id == __uuidof(IAudioSystemEffects3))
            *result = static_cast<IAudioSystemEffects3*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --references;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE Reset() override
    {
        // Host serializes Reset with processing; connections/configuration survive.
        if (!initialized) return APOERR_NOT_INITIALIZED;
        eq.reset(); crossfeed.reset(); stereoField.reset(); alignment.reset(); limiter.reset();
        filterHasInputHistory = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLatency(HNSTIME* value) override
    {
        if (!value) return E_POINTER;
        // Before first Lock: conservative supported-rate maximum. Thereafter:
        // actual last successfully locked format, including after Unlock.
        *value = latency.load(std::memory_order_relaxed);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRegistrationProperties(APO_REG_PROPERTIES** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        constexpr IID ids[] = {__uuidof(IAudioProcessingObject), __uuidof(IAudioProcessingObjectRT),
                              __uuidof(IAudioProcessingObjectConfiguration), __uuidof(IAudioSystemEffects),
                              __uuidof(IAudioSystemEffects2), __uuidof(IAudioSystemEffects3)};
        constexpr size_t bytes = sizeof(APO_REG_PROPERTIES) + sizeof(IID) * (std::size(ids) - 1);
        auto* p = static_cast<APO_REG_PROPERTIES*>(CoTaskMemAlloc(bytes));
        if (!p) return E_OUTOFMEMORY;
        std::memset(p, 0, bytes);
        p->clsid = classId;
        p->Flags = static_cast<APO_FLAG>(APO_FLAG_DEFAULT | APO_FLAG_INPLACE);
        wcscpy_s(p->szFriendlyName, L"AURA EQ/crossfeed/field/alignment/limiter APO prototype");
        wcscpy_s(p->szCopyrightInfo, L"AURA Rack contributors");
        p->u32MajorVersion = 0;
        p->u32MinorVersion = 7;
        p->u32MinInputConnections = p->u32MaxInputConnections = 1;
        p->u32MinOutputConnections = p->u32MaxOutputConnections = 1;
        p->u32MaxInstances = UINT32_MAX;
        p->u32NumAPOInterfaces = static_cast<UINT32>(std::size(ids));
        std::memcpy(p->iidAPOInterfaceList, ids, sizeof(ids));
        *result = p;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Initialize(UINT32 size, BYTE* data) override
    {
        if (initialized) return APOERR_ALREADY_INITIALIZED;
        float requestedGain = 1;
        float requestedOutputGain = 1;
        EqSettings requestedEq;
        CrossfeedSettings requestedCrossfeed;
        StereoFieldSettings requestedStereoField;
        PeakLimiterSettings requestedLimiter;
        ChannelAlignmentSettings requestedAlignment;
        StageOrder requestedStages = legacyStageOrder;
        bool requestedLimiterEnabled = false;
        bool requestedDiscovery = false;
        if (size == 0)
        {
            if (data) return E_INVALIDARG;
        }
        else
        {
            if (!data) return E_POINTER;
            if (size != sizeof(APOInitBaseStruct) && size != sizeof(APOInitSystemEffects) &&
                size != sizeof(APOInitSystemEffects2) && size != sizeof(APOInitSystemEffects3) &&
                size != sizeof(GainInitialization))
                return E_INVALIDARG;
            APOInitBaseStruct base{};
            std::memcpy(&base, data, sizeof(base));
            if (base.cbSize != size) return E_INVALIDARG;
            if (base.clsid != classId) return APOERR_INVALID_APO_CLSID;
            if (size == sizeof(GainInitialization))
            {
                GainInitialization config{};
                std::memcpy(&config, data, sizeof(config));
                if (config.version != 1 || !finite(config.gain) || config.gain < 0 || config.gain > 1)
                    return E_INVALIDARG;
                requestedGain = config.gain;
            }
            else if (size == sizeof(APOInitSystemEffects3))
            {
                APOInitSystemEffects3 config{}; std::memcpy(&config, data, sizeof(config));
                requestedDiscovery = config.InitializeForDiscoveryOnly != FALSE;
                // RAW must remain unity without touching collection, stores or services.
                if (config.AudioProcessingMode != AUDIO_SIGNALPROCESSINGMODE_RAW)
                {
                    const HRESULT status = readCapxSettings(config.pDeviceCollection, requestedGain, requestedOutputGain,
                                                           requestedEq, requestedCrossfeed, requestedStereoField,
                                                           requestedLimiter, requestedLimiterEnabled, requestedAlignment, requestedStages);
                    if (FAILED(status)) return status;
                }
            }
            else if (size == sizeof(APOInitSystemEffects) || size == sizeof(APOInitSystemEffects2))
            {
                IPropertyStore* store = nullptr; bool raw = false;
                if (size == sizeof(APOInitSystemEffects2))
                {
                    APOInitSystemEffects2 config{}; std::memcpy(&config, data, sizeof(config));
                    store = config.pAPOSystemEffectsProperties;
                    raw = config.AudioProcessingMode == AUDIO_SIGNALPROCESSINGMODE_RAW;
                    requestedDiscovery = config.InitializeForDiscoveryOnly != FALSE;
                }
                else
                {
                    APOInitSystemEffects config{}; std::memcpy(&config, data, sizeof(config));
                    store = config.pAPOSystemEffectsProperties;
                }
                if (store && !raw)
                {
                    PROPVARIANT value{}; PropVariantInit(&value);
                    const HRESULT status = store->GetValue(attenuationProperty, &value);
                    const bool valid = value.vt == VT_EMPTY || (value.vt == VT_R4 && finite(value.fltVal)
                        && value.fltVal >= 0 && value.fltVal <= 1);
                    if (SUCCEEDED(status) && value.vt == VT_R4 && valid) requestedGain = value.fltVal;
                    PropVariantClear(&value);
                    if (FAILED(status)) return status;
                    if (!valid) return E_INVALIDARG;
                    PropVariantInit(&value);
                    const HRESULT eqStatus = store->GetValue(eqProperty, &value);
                    const bool eqValid = value.vt == VT_EMPTY || (value.vt == VT_BLOB
                        && ParametricEqKernel::decodeState(value.blob.pBlobData, value.blob.cbSize, requestedEq));
                    PropVariantClear(&value);
                    if (FAILED(eqStatus)) return eqStatus;
                    if (!eqValid) return E_INVALIDARG;
                    PropVariantInit(&value);
                    const HRESULT crossfeedStatus = store->GetValue(crossfeedProperty, &value);
                    const bool crossfeedValid = value.vt == VT_EMPTY || (value.vt == VT_BLOB
                        && CrossfeedKernel::decodeState(value.blob.pBlobData, value.blob.cbSize, requestedCrossfeed));
                    PropVariantClear(&value);
                    if (FAILED(crossfeedStatus)) return crossfeedStatus;
                    if (!crossfeedValid) return E_INVALIDARG;
                    PropVariantInit(&value);
                    const HRESULT stereoFieldStatus = store->GetValue(stereoFieldProperty, &value);
                    const bool stereoFieldValid = value.vt == VT_EMPTY || (value.vt == VT_BLOB
                        && decodeStereoFieldProfile(value.blob.pBlobData, value.blob.cbSize, requestedStereoField));
                    PropVariantClear(&value);
                    if (FAILED(stereoFieldStatus)) return stereoFieldStatus;
                    if (!stereoFieldValid) return E_INVALIDARG;
                    PropVariantInit(&value);
                    const HRESULT limiterStatus = store->GetValue(limiterProperty, &value);
                    const bool limiterValid = value.vt == VT_EMPTY || (value.vt == VT_BLOB
                        && PeakLimiterKernel::decodeState(value.blob.pBlobData, value.blob.cbSize, requestedLimiter));
                    requestedLimiterEnabled = value.vt != VT_EMPTY;
                    PropVariantClear(&value);
                    if (FAILED(limiterStatus)) return limiterStatus;
                    if (!limiterValid) return E_INVALIDARG;
                    PropVariantInit(&value);
                    const HRESULT alignmentStatus = store->GetValue(channelAlignmentProperty, &value);
                    const bool alignmentValid = value.vt == VT_EMPTY || (value.vt == VT_BLOB &&
                        ChannelAlignmentKernel::decodeState(value.blob.pBlobData, value.blob.cbSize, requestedAlignment));
                    PropVariantClear(&value);
                    if (FAILED(alignmentStatus)) return alignmentStatus;
                    if (!alignmentValid) return E_INVALIDARG;
                }
            }
        }
        if (!finite(requestedGain) || requestedGain < 0 || requestedGain > 1 ||
            !ParametricEqKernel::validSettings(requestedEq) || !CrossfeedKernel::validSettings(requestedCrossfeed) ||
            !StereoFieldKernel::valid(requestedStereoField) ||
            (requestedLimiterEnabled && !PeakLimiterKernel::validSettings(requestedLimiter)) ||
            !ChannelAlignmentKernel::validSettings(requestedAlignment))
            return E_INVALIDARG;
        gain = requestedGain; eqSettings = requestedEq; crossfeedSettings = requestedCrossfeed;
        outputGain = requestedOutputGain;
        stereoFieldSettings = requestedStereoField;
        limiterSettings = requestedLimiter; limiterEnabled = requestedLimiterEnabled;
        alignmentSettings = requestedAlignment;
        stages = requestedStages;
        ordered = stages != legacyStageOrder;
        if (limiterEnabled || alignmentActive(alignmentSettings))
        {
            for (const auto rate : internalProcessingSampleRates)
            {
                latency = std::max(latency.load(std::memory_order_relaxed),
                                   traversalLatency(alignmentSettings, limiterEnabled, rate));
            }
        }
        discoveryOnly = requestedDiscovery;
        initialized = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEffectsList(LPGUID* ids, UINT* count, HANDLE) override
    {
        if (ids) *ids = nullptr;
        if (count) *count = 0;
        if (!ids || !count) return E_POINTER;
        if (!initialized) return APOERR_NOT_INITIALIZED;
        const bool hasEq = eqSettings.preampDb != 0 || std::any_of(eqSettings.bands.begin(), eqSettings.bands.end(), [](const auto& b) { return b.gainDb != 0; });
        const bool hasCrossfeed = crossfeedSettings.feed != 0 || crossfeedSettings.trimDb != 0;
        const bool hasStereoField = stereoFieldActive(stereoFieldSettings);
        const bool hasAttenuation = gain != 1 || outputGain != 1;
        const UINT effects = UINT(hasAttenuation) + UINT(hasEq) + UINT(hasCrossfeed) + UINT(hasStereoField)
            + UINT(alignmentActive(alignmentSettings)) + UINT(limiterEnabled);
        if (!effects) return S_OK;
        auto* effect = static_cast<GUID*>(CoTaskMemAlloc(sizeof(GUID) * effects));
        if (!effect) return E_OUTOFMEMORY;
        UINT at = 0;
        if (hasAttenuation) effect[at++] = attenuationEffect;
        if (hasEq) effect[at++] = eqEffect;
        if (hasCrossfeed) effect[at++] = crossfeedEffect;
        if (hasStereoField) effect[at++] = stereoFieldEffect;
        if (alignmentActive(alignmentSettings)) effect[at++] = channelAlignmentEffect;
        if (limiterEnabled) effect[at++] = limiterEffect;
        *ids = effect; *count = effects;
        // Configuration/list is immutable, so there is no change event to signal.
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetControllableSystemEffectsList(AUDIO_SYSTEMEFFECT** effects, UINT* count, HANDLE) override
    {
        if (effects) *effects = nullptr;
        if (count) *count = 0;
        if (!effects || !count) return E_POINTER;
        // Use the same actual configuration as legacy discovery.
        GUID* ids = nullptr; UINT number = 0;
        const HRESULT status = GetEffectsList(&ids, &number, nullptr);
        if (FAILED(status) || !number) return status;
        auto* result = static_cast<AUDIO_SYSTEMEFFECT*>(CoTaskMemAlloc(number * sizeof(AUDIO_SYSTEMEFFECT)));
        if (!result) { CoTaskMemFree(ids); return E_OUTOFMEMORY; }
        for (UINT i = 0; i < number; ++i)
            result[i] = {ids[i], FALSE, AUDIO_SYSTEMEFFECT_STATE_ON};
        CoTaskMemFree(ids);
        *effects = result; *count = number;
        // The list/state is immutable, so no event handle is retained or signaled.
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetAudioSystemEffectState(GUID id, AUDIO_SYSTEMEFFECT_STATE state) override
    {
        if (!initialized) return APOERR_NOT_INITIALIZED;
        if (state != AUDIO_SYSTEMEFFECT_STATE_ON && state != AUDIO_SYSTEMEFFECT_STATE_OFF) return E_INVALIDARG;
        const bool active = (id == attenuationEffect && (gain != 1 || outputGain != 1)) ||
            (id == eqEffect && (eqSettings.preampDb != 0 || std::any_of(eqSettings.bands.begin(), eqSettings.bands.end(),
                [](const auto& band) { return band.gainDb != 0; }))) ||
            (id == crossfeedEffect && (crossfeedSettings.feed != 0 || crossfeedSettings.trimDb != 0)) ||
            (id == stereoFieldEffect && stereoFieldActive(stereoFieldSettings)) ||
            (id == limiterEffect && limiterEnabled) ||
            (id == channelAlignmentEffect && alignmentActive(alignmentSettings));
        if (!active) return E_NOTFOUND;
        // canSetState is FALSE. ON already holds; an OFF request cannot be applied.
        return state == AUDIO_SYSTEMEFFECT_STATE_ON ? S_OK : E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE IsInputFormatSupported(IAudioMediaType* opposite, IAudioMediaType* requested,
                                                      IAudioMediaType** result) override
    {
        return supported(opposite, requested, result);
    }
    HRESULT STDMETHODCALLTYPE IsOutputFormatSupported(IAudioMediaType* opposite, IAudioMediaType* requested,
                                                       IAudioMediaType** result) override
    {
        return supported(opposite, requested, result);
    }
    HRESULT STDMETHODCALLTYPE GetInputChannelCount(UINT32* count) override
    {
        if (!count) return E_POINTER;
        if (!locked) return APOERR_NOT_INITIALIZED;
        *count = channels;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE LockForProcess(UINT32 ni, APO_CONNECTION_DESCRIPTOR** inputs,
                                               UINT32 no, APO_CONNECTION_DESCRIPTOR** outputs) override
    {
        // The host must serialize configuration and never call it concurrently with APOProcess.
        if (!initialized || discoveryOnly) return APOERR_NOT_INITIALIZED;
        if (locked) return APOERR_APO_LOCKED;
        if (ni != 1 || no != 1) return APOERR_NUM_CONNECTIONS_INVALID;
        if (!inputs || !outputs || !inputs[0] || !outputs[0]) return E_POINTER;
        const auto& in = *inputs[0];
        const auto& out = *outputs[0];
        auto descriptorValid = [](const APO_CONNECTION_DESCRIPTOR& d)
        {
            return d.u32Signature == APO_CONNECTION_DESCRIPTOR_SIGNATURE &&
                   (d.Type == APO_CONNECTION_BUFFER_TYPE_ALLOCATED ||
                    d.Type == APO_CONNECTION_BUFFER_TYPE_EXTERNAL ||
                    d.Type == APO_CONNECTION_BUFFER_TYPE_DEPENDANT);
        };
        if (!descriptorValid(in) || !descriptorValid(out)) return E_INVALIDARG;
        EndpointFormat inputFormat, outputFormat;
        if (FAILED(readFormat(in.pFormat, inputFormat)) || FAILED(readFormat(out.pFormat, outputFormat))
            || !sameFormat(inputFormat, outputFormat))
            return APOERR_INVALID_CONNECTION_FORMAT;
        const auto& inf = inputFormat.samples;
        if (!profileSupports(inf)) return APOERR_INVALID_CONNECTION_FORMAT;
        if (in.u32MaxFrameCount == 0 || in.u32MaxFrameCount > maxFrames) return E_INVALIDARG;
        if (out.u32MaxFrameCount < in.u32MaxFrameCount || out.u32MaxFrameCount > maxFrames)
            return APOERR_INVALID_OUTPUT_MAXFRAMECOUNT;
        // External connection addresses may only become available during processing.
        // Validate supplied addresses now, and every actual address again on the RT path.
        if ((in.pBuffer && !bufferRange(in.pBuffer, in.u32MaxFrameCount, inf.dwSamplesPerFrame)) ||
            (out.pBuffer && !bufferRange(out.pBuffer, out.u32MaxFrameCount, inf.dwSamplesPerFrame)))
            return E_INVALIDARG;
        if (in.pBuffer && out.pBuffer &&
            partialOverlap(in.pBuffer, static_cast<UINT_PTR>(in.u32MaxFrameCount) * inf.dwSamplesPerFrame * 4,
                           out.pBuffer, static_cast<UINT_PTR>(out.u32MaxFrameCount) * inf.dwSamplesPerFrame * 4))
            return APOERR_BUFFERS_OVERLAP;
        if (!eq.prepare(eqSettings, inf.fFramesPerSecond) ||
            !crossfeed.prepare(crossfeedSettings, inf.fFramesPerSecond) ||
            (stereoFieldActive(stereoFieldSettings) &&
             !stereoField.prepare(stereoFieldSettings, inf.fFramesPerSecond)))
        {
            releaseEffects();
            return E_INVALIDARG;
        }
        // Fixed profiles have already been validated for this format. A
        // short fixed tap owns only its negotiated, resident delay history.
        if (alignmentActive(alignmentSettings) && !alignment.prepare(alignmentSettings, inf.fFramesPerSecond))
        {
            releaseEffects();
            return E_OUTOFMEMORY;
        }
        // Settings/rate were validated before preparation; only storage can
        // fail here. Keep a resource failure distinct from an invalid profile.
        if (limiterEnabled && !limiter.prepare(limiterSettings, inf.fFramesPerSecond, inf.dwSamplesPerFrame))
        {
            releaseEffects();
            return E_OUTOFMEMORY;
        }
        // Round up the integer-frame delay without understating traversal time.
        const auto rate = static_cast<UINT32>(inf.fFramesPerSecond);
        latency = traversalLatency(alignmentSettings, limiterEnabled, rate);
        channels = inf.dwSamplesPerFrame;
        if (channels > 2)
        {
            crossfeedTrim = CrossfeedKernel::directMagnitude(crossfeedSettings);
            stereoFieldTrim = StereoFieldKernel::linearTrim(stereoFieldSettings.gainDb);
        }
        maxInput = in.u32MaxFrameCount;
        maxOutput = out.u32MaxFrameCount;
        filterHasInputHistory = false;
        locked = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnlockForProcess() override
    {
        if (!locked) return APOERR_ALREADY_UNLOCKED;
        locked = false;
        releaseEffects();
        channels = maxInput = maxOutput = 0;
        return S_OK;
    }
    void STDMETHODCALLTYPE APOProcess(UINT32 ni, APO_CONNECTION_PROPERTY** inputs,
                                       UINT32 no, APO_CONNECTION_PROPERTY** outputs) override
    {
        // No allocation, COM calls, locks, waits, logging or I/O below.
        // Host-owned pointers must reference the capacities supplied at LockForProcess.
        if (no != 1 || !outputs || !outputs[0] || !propertySignature(outputs[0]->u32Signature)) return;
        auto& output = *outputs[0];
        // Capture input metadata before touching output, including metadata-alias case.
        APO_CONNECTION_PROPERTY input{};
        const bool hasInput = ni == 1 && inputs && inputs[0];
        if (hasInput) input = *inputs[0];
        output.u32ValidFrameCount = 0;
        output.u32BufferFlags = BUFFER_INVALID;
        if (!locked || !hasInput || !propertySignature(input.u32Signature) ||
            input.u32ValidFrameCount > maxInput || input.u32ValidFrameCount > maxOutput ||
            (input.u32BufferFlags != BUFFER_VALID && input.u32BufferFlags != BUFFER_SILENT)) return;
        const UINT32 n = input.u32ValidFrameCount;
        if (n == 0)
        {
            // An empty pass consumes no storage and advances no effect state.
            output.u32BufferFlags = BUFFER_SILENT;
            return;
        }
        if (!bufferRange(output.pBuffer, n, channels)) return;
        const bool aligned = alignment.isPrepared();
        if (!limiterEnabled && !aligned &&
            ((input.u32BufferFlags == BUFFER_SILENT && eq.isNeutral() && crossfeed.isNeutral()) || gain == 0))
        {
            // Silent buffers need not contain zeros; do not read input storage.
            output.u32ValidFrameCount = n;
            output.u32BufferFlags = BUFFER_SILENT;
            return;
        }
        const bool silentInput = input.u32BufferFlags == BUFFER_SILENT;
        if (!silentInput && !bufferRange(input.pBuffer, n, channels)) return;
        const auto bytes = static_cast<UINT_PTR>(n) * channels * sizeof(float);
        if (!silentInput && partialOverlap(input.pBuffer, bytes, output.pBuffer, bytes)) return;
        auto* destination = reinterpret_cast<float*>(output.pBuffer);
        const auto* source = reinterpret_cast<const float*>(input.pBuffer);
        // Scope FTZ/DAZ to this pass, restoring the host floating-point mode.
        const bool filtered = !eq.isNeutral();
        const bool crossed = !crossfeed.isNeutral();
        const bool fielded = stereoFieldActive(stereoFieldSettings);
        const bool multichannel = channels > 2;
        const bool crossfeedHasHistory = crossed && !multichannel;
        if (silentInput && !limiterEnabled && !aligned && !filterHasInputHistory)
        {
            // The fixed EQ and crossfeed start at zero; the stereo matrix
            // cannot produce a tail. Channel calibration and limiting still
            // run their delay lines.
            std::fill_n(destination, static_cast<size_t>(n) * channels, 0.f);
            output.u32ValidFrameCount = n;
            output.u32BufferFlags = BUFFER_SILENT;
            return;
        }
        if ((filtered || crossfeedHasHistory) && !silentInput) filterHasInputHistory = true;
        const auto samples = static_cast<size_t>(n) * channels;
        if (!ordered && !silentInput && !filtered && !crossed && !fielded && (!aligned || gain != 0))
        {
            if (gain == 1 && !limiterEnabled && !aligned)
                processPlainGain<false>(source, destination, samples, gain);
            else
            {
                // Sanitize/copy the interleaved buffer in SIMD. A unity
                // calibration path preserves finite float bits before tapping.
                const auto previousCsr = _mm_getcsr();
                if (aligned && gain == 1) processPlainGain<false>(source, destination, samples, gain);
                else processPlainGain<true>(source, destination, samples, gain);
                if (aligned)
                    for (UINT32 frame = 0; frame < n; ++frame)
                    {
                        auto* front = destination + frame * channels;
                        alignment.process(front, front + 1, 1);
                    }
                if (limiterEnabled) limiter.processInterleaved(destination, n);
                _mm_setcsr(previousCsr);
            }
            if (outputGain != 1) processPlainGain<true>(destination, destination, samples, outputGain);
            output.u32ValidFrameCount = n;
            output.u32BufferFlags = BUFFER_VALID;
            return;
        }
        const auto previousCsr = _mm_getcsr();
        if (filtered || crossed || fielded) _mm_setcsr(previousCsr | 0x8040u);
        if (ordered)
            processOrderedStereo(source, destination, n, silentInput, filtered, crossed, fielded, aligned);
        else for (UINT32 frame = 0; frame < n; ++frame)
        {
            if (!crossed || multichannel)
            {
                // Preserve the original EQ/scalar float path when crossfeed is neutral.
                for (UINT32 channel = 0; channel < channels; ++channel)
                {
                    const auto index = frame * channels + channel;
                    const float sample = silentInput ? 0.f : source[index];
                    float value = !filtered ? (finite(sample) ? (gain == 1 ? sample : sample * gain) : 0.0f)
                        : static_cast<float>(eq.tick(channel, double(sample) * gain));
                    if (!finite(value)) value = 0.f;
                    if (multichannel)
                    {
                        // Feed and width are neutral on these layouts. Keep
                        // their scalar trims and the original float stages.
                        if (crossed) value = static_cast<float>(double(value) * crossfeedTrim);
                        if (fielded) value = static_cast<float>(double(value) * stereoFieldTrim);
                    }
                    destination[index] = value;
                }
            }
            else
            {
                // The preceding APO stage rounds to float before the stereo crossfeed.
                // Mono has no second input and is admitted only for feed-zero trim.
                float preceding[2]{};
                for (UINT32 channel = 0; channel < channels; ++channel)
                {
                    const float sample = silentInput ? 0.f : source[frame * channels + channel];
                    const float value = !filtered ? (finite(sample) ? sample * gain : 0.0f)
                        : static_cast<float>(eq.tick(channel, double(sample) * gain));
                    preceding[channel] = finite(value) ? value : 0.0f;
                }
                const auto values = crossfeed.tick(double(preceding[0]), double(preceding[1]));
                for (UINT32 channel = 0; channel < channels; ++channel)
                {
                    const float value = static_cast<float>(values[channel]);
                    destination[frame * channels + channel] = finite(value) ? value : 0.0f;
                }
            }
            if (fielded && !multichannel)
            {
                // All earlier stages round to float first. No matrix math is forked
                // here; mono width=100 trim uses duplicated mono in the same kernel.
                float left = destination[frame * channels];
                float right = channels == 2 ? destination[frame * channels + 1] : left;
                stereoField.process(&left, &right, 1);
                destination[frame * channels] = left;
                if (channels == 2) destination[frame * channels + 1] = right;
            }
            if (aligned)
            {
                // WAVEFORMATEXTENSIBLE orders these two front speakers first.
                auto* front = destination + frame * channels;
                alignment.process(front, front + 1, 1);
            }
        }
        if (!ordered && limiterEnabled) limiter.processInterleaved(destination, n);
        if (outputGain != 1) processPlainGain<true>(destination, destination, samples, outputGain);
        const bool hasTail = silentInput && std::any_of(destination, destination + samples,
            [](float sample) { return sample != 0; });
        constexpr double settledHistoryLimit = 1.0e-300;
        if (silentInput && !hasTail && !aligned && !limiterEnabled
            && (!filtered || !eq.hasHistoryAbove(settledHistoryLimit))
            && (!crossfeedHasHistory || !crossfeed.hasHistoryAbove(settledHistoryLimit)))
        {
            // Float zeros alone do not prove that the IIRs and crossfeed delay have drained.
            // Stereo Field has no history. Leave calibrated and limited paths running.
            if (filtered) eq.reset();
            if (crossfeedHasHistory) crossfeed.clearSignalHistory();
            filterHasInputHistory = false;
        }
        _mm_setcsr(previousCsr);
        output.u32ValidFrameCount = n;
        output.u32BufferFlags = silentInput && !hasTail ? BUFFER_SILENT : BUFFER_VALID;
    }
    UINT32 STDMETHODCALLTYPE CalcInputFrames(UINT32 n) override { return n; }
    UINT32 STDMETHODCALLTYPE CalcOutputFrames(UINT32 n) override { return n; }

private:
    void processOrderedStereo(const float* source, float* destination, UINT32 frames,
                              bool silent, bool filtered, bool crossed, bool fielded, bool aligned) noexcept
    {
        if (silent) std::fill_n(destination, size_t(frames) * 2, 0.f);
        else if (gain == 1) processPlainGain<false>(source, destination, size_t(frames) * 2, gain);
        else processPlainGain<true>(source, destination, size_t(frames) * 2, gain);

        // Each stage sees the float PCM actually produced by its predecessor,
        // including when a delay or limiter is followed by another effect.
        for (const auto stage : stages)
        {
            switch (stage)
            {
                case Stage::eq:
                    if (filtered)
                        for (UINT32 i = 0; i < frames * 2; ++i)
                        {
                            const float sample = static_cast<float>(eq.tick(i % 2, destination[i]));
                            destination[i] = finite(sample) ? sample : 0.f;
                        }
                    break;
                case Stage::crossfeed:
                    if (crossed)
                        for (UINT32 i = 0; i < frames * 2; i += 2)
                        {
                            const auto pair = crossfeed.tick(destination[i], destination[i + 1]);
                            for (UINT32 channel = 0; channel < 2; ++channel)
                            {
                                const float sample = static_cast<float>(pair[channel]);
                                destination[i + channel] = finite(sample) ? sample : 0.f;
                            }
                        }
                    break;
                case Stage::stereoField:
                    if (fielded)
                        for (UINT32 i = 0; i < frames * 2; i += 2)
                            stereoField.process(destination + i, destination + i + 1, 1);
                    break;
                case Stage::alignment:
                    if (aligned)
                        for (UINT32 i = 0; i < frames * 2; i += 2)
                            alignment.process(destination + i, destination + i + 1, 1);
                    break;
                case Stage::limiter:
                    if (limiterEnabled) limiter.processInterleaved(destination, frames);
                    break;
            }
        }
    }

    void releaseEffects() noexcept
    {
        eq.release();
        crossfeed.release();
        stereoField.release();
        alignment.release();
        limiter.releaseStorage();
    }

    bool profileSupports(const UNCOMPRESSEDAUDIOFORMAT& format) const noexcept
    {
        const bool aligned = alignmentActive(alignmentSettings);
        const bool stereoFieldRequiresStereo = stereoFieldSettings.widthPercent != 100 || stereoFieldSettings.swapChannels;
        const bool crossed = crossfeedSettings.feed != 0;
        if (format.dwSamplesPerFrame != 2 && (ordered || crossed || stereoFieldRequiresStereo))
            return false;
        constexpr DWORD frontPair = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        if (aligned && format.dwSamplesPerFrame != 2 && (format.dwChannelMask & frontPair) != frontPair)
            return false;
        return !(stereoFieldActive(stereoFieldSettings) || limiterEnabled || aligned)
            || supportedInternalProcessingSampleRate(format.fFramesPerSecond);
    }

    HRESULT supported(IAudioMediaType* opposite, IAudioMediaType* requested, IAudioMediaType** result)
    {
        EndpointFormat format, other;
        const auto status = readFormat(requested, format);
        if (FAILED(status)) return status;
        if (initialized && !profileSupports(format.samples)) return APOERR_FORMAT_NOT_SUPPORTED;
        if (opposite && (FAILED(readFormat(opposite, other)) || !sameFormat(format, other)))
            return APOERR_FORMAT_NOT_SUPPORTED;
        if (result)
        {
            requested->AddRef();
            *result = requested;
        }
        return S_OK;
    }
    std::atomic<ULONG> references{1};
    // Configuration is immutable while locked. No synchronization occurs in APOProcess.
    bool initialized = false, locked = false, discoveryOnly = false;
    bool ordered = false;
    StageOrder stages = legacyStageOrder;
    float gain = 1;
    float outputGain = 1;
    EqSettings eqSettings;
    BasicParametricEqKernel<8> eq;
    CrossfeedSettings crossfeedSettings;
    CrossfeedKernel crossfeed;
    double crossfeedTrim = 1, stereoFieldTrim = 1;
    StereoFieldSettings stereoFieldSettings;
    StereoFieldKernel stereoField;
    ChannelAlignmentSettings alignmentSettings;
    FixedChannelAlignmentKernel<LockedAllocator> alignment;
    PeakLimiterSettings limiterSettings;
    BasicPeakLimiterKernel<LockedAllocator, 8> limiter;
    bool limiterEnabled = false;
    std::atomic<HNSTIME> latency{0};
    UINT32 channels = 0, maxInput = 0, maxOutput = 0;
    bool filterHasInputHistory = false;
};

class Factory final : public IClassFactory
{
public:
    Factory() { ++objects; }
    ~Factory() { --objects; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IClassFactory)) return E_NOINTERFACE;
        *result = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --references;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID id, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* instance = new (std::nothrow) GainApo;
        if (!instance) return E_OUTOFMEMORY;
        const auto status = instance->QueryInterface(id, result);
        instance->Release();
        return status;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override
    {
        if (lock) { ++serverLocks; return S_OK; }
        auto value = serverLocks.load();
        do { if (value == 0) return E_UNEXPECTED; }
        while (!serverLocks.compare_exchange_weak(value, value - 1));
        return S_OK;
    }
private:
    std::atomic<ULONG> references{1};
};
} // namespace
} // namespace aura::apo

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID id, REFIID interfaceId, void** result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (id != aura::apo::classId) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new (std::nothrow) aura::apo::Factory;
    if (!factory) return E_OUTOFMEMORY;
    const auto status = factory->QueryInterface(interfaceId, result);
    factory->Release();
    return status;
}
extern "C" HRESULT __stdcall DllCanUnloadNow()
{
    return aura::apo::objects.load() == 0 && aura::apo::serverLocks.load() == 0 ? S_OK : S_FALSE;
}
