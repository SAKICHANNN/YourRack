#include "transport/EndpointCatalog.h"
#include "transport/EndpointPeriods.h"
#include "transport/WasapiBackend.h"
#include "transport/WasapiRenderBuffer.h"
#include "transport/WasapiRaw.h"
#include "transport/WasapiFormat.h"
#include "transport/OutputStartupFade.h"
#include <juce_core/juce_core.h>
#include <string>

namespace
{
// Object-local COM producer for the actual startup helper. No endpoint is
// activated and simulated initialization/Start never creates a Windows stream.
struct DuckingSession final : IAudioSessionControl2
{
    std::string calls;
    ULONG references = 1;
    unsigned releases = 0, preferences = 0, unexpected = 0;
    DWORD owningThread = GetCurrentThreadId();
    bool sameThread = true, initialized = false, started = false, contract = true;
    bool nullQuery = false;
    BOOL preference = FALSE;
    HRESULT queryError = S_OK, preferenceError = S_OK;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        calls += 'Q'; *out = nullptr;
        sameThread &= GetCurrentThreadId() == owningThread;
        contract &= initialized && !started && id == __uuidof(IAudioSessionControl2);
        if (FAILED(queryError)) return queryError;
        if (!nullQuery) { *out = static_cast<IAudioSessionControl2*>(this); AddRef(); }
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        calls += 'R'; ++releases; sameThread &= GetCurrentThreadId() == owningThread;
        return --references; // Fixture lifetime is owned by this test.
    }
    HRESULT STDMETHODCALLTYPE SetDuckingPreference(BOOL value) override
    {
        calls += 'P'; ++preferences; preference = value;
        sameThread &= GetCurrentThreadId() == owningThread;
        contract &= initialized && !started && value == TRUE;
        return preferenceError;
    }
    HRESULT unused() { ++unexpected; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetState(AudioSessionState*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetDisplayName(LPWSTR*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE SetDisplayName(LPCWSTR,LPCGUID) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetIconPath(LPWSTR*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE SetIconPath(LPCWSTR,LPCGUID) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetGroupingParam(GUID*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE SetGroupingParam(LPCGUID,LPCGUID) override { return unused(); }
    HRESULT STDMETHODCALLTYPE RegisterAudioSessionNotification(IAudioSessionEvents*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE UnregisterAudioSessionNotification(IAudioSessionEvents*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetSessionIdentifier(LPWSTR*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetSessionInstanceIdentifier(LPWSTR*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE GetProcessId(DWORD*) override { return unused(); }
    HRESULT STDMETHODCALLTYPE IsSystemSoundsSession() override { return unused(); }
};
struct DuckingClient
{
    DuckingSession session;
    unsigned services = 0;
    HRESULT serviceError = S_OK;
    bool nullService = false, raw = false;
    HRESULT SetClientProperties(const AudioClientProperties* properties)
    {
        session.calls += 'B'; raw = properties->Options == AUDCLNT_STREAMOPTIONS_RAW;
        session.contract &= !session.initialized && !session.started; return S_OK;
    }
    void simulateInitialize() { session.calls += 'I'; session.initialized = true; }
    HRESULT GetService(REFIID id, void** out)
    {
        session.calls += 'G'; ++services; *out = nullptr;
        session.sameThread &= GetCurrentThreadId() == session.owningThread;
        session.contract &= session.initialized && !session.started && id == __uuidof(IAudioSessionControl);
        if (FAILED(serviceError)) return serviceError;
        if (!nullService) { session.AddRef(); *out = static_cast<IAudioSessionControl*>(&session); }
        return S_OK;
    }
    void simulateStart()
    {
        session.calls += 'T'; session.started = true;
        session.contract &= session.initialized && session.references == 1;
    }
};
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const char* name, bool passed)
    { auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed); cases.add(juce::var(item)); failed += !passed; };
    {
        using Codec = aura::PcmCodec;
        constexpr auto downmix = Codec::DecodePolicy::surroundToStereo;
        auto waveFor = [](uint16_t channels, uint32_t mask, Codec::Format pcm)
        {
            WAVEFORMATEXTENSIBLE wave{};
            const auto align = uint16_t(channels * (pcm.containerBits / 8));
            wave.Format = {WAVE_FORMAT_EXTENSIBLE, channels, pcm.sampleRate,
                uint32_t(pcm.sampleRate * align), align, pcm.containerBits, 22};
            wave.Samples.wValidBitsPerSample = pcm.validBits;
            wave.dwChannelMask = mask;
            wave.SubFormat = pcm.type == Codec::Type::float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
            return wave;
        };
        for (unsigned representation = 0; representation < aura::outputCandidateCount; ++representation)
            for (unsigned layout = 0; layout < 3; ++layout)
            {
                const uint16_t channels = layout == 2 ? 8 : 6;
                const uint32_t mask = layout == 0 ? 0x3f : layout == 1 ? 0x60f : 0x63f;
                const auto pcm = aura::outputCandidates(48000, representation);
                const auto wave = waveFor(channels, mask, pcm);
                Codec::Format decoded{44100, 2, 16, 16, 4, Codec::Type::signedInteger, 3};
                check("surround shared mix requires opt-in and default failure preserves caller format",
                    !aura::decodeWaveFormat(&wave.Format, decoded) && decoded.sampleRate == 44100
                    && decoded.channels == 2 && decoded.channelMask == 3 && decoded.validBits == 16);
                check("explicit surround parser retains exact mask and every supported PCM representation",
                    aura::decodeWaveFormat(&wave.Format, decoded, downmix) && decoded.channels == channels
                    && decoded.channelMask == mask && decoded.sampleRate == pcm.sampleRate
                    && decoded.containerBits == pcm.containerBits && decoded.validBits == pcm.validBits
                    && decoded.blockAlign == channels * (pcm.containerBits / 8) && decoded.type == pcm.type);
            }
        const auto floating = aura::outputCandidates(48000, 0);
        auto wave = waveFor(6, 0x3f, floating);
        auto refuses = [&](const WAVEFORMATEXTENSIBLE& candidate)
        {
            Codec::Format decoded{44100, 2, 16, 16, 4, Codec::Type::signedInteger, 3};
            return !aura::decodeWaveFormat(&candidate.Format, decoded, downmix)
                && decoded.sampleRate == 44100 && decoded.channels == 2 && decoded.channelMask == 3;
        };
        for (const uint32_t mask : {0u, 3u, 0x33u, 0xffu, 0x63fu})
            check("six-channel unknown missing or mismatched mask is never inferred", refuses(waveFor(6, mask, floating)));
        for (const uint32_t mask : {0u, 0x3fu, 0x60fu, 0xffu})
            check("eight-channel unknown missing or wide mask is never inferred", refuses(waveFor(8, mask, floating)));
        for (const auto channels : {1, 4, 7, 10})
            check("surround policy does not admit other channel counts", refuses(waveFor(uint16_t(channels), 0x63f, floating)));
        auto bad = wave; bad.Format.cbSize = 24;
        check("surround requires the exact extensible descriptor size", refuses(bad));
        bad = wave; ++bad.Format.nAvgBytesPerSec;
        check("surround parser rejects inconsistent average byte rate", refuses(bad));
        bad = wave; bad.Format.nBlockAlign = 8; bad.Format.nAvgBytesPerSec = 48000 * 8;
        check("surround parser rejects a stereo-sized block alignment", refuses(bad));
        bad = wave; bad.Samples.wValidBitsPerSample = 24;
        check("surround parser rejects padded float", refuses(bad));
        bad = wave; bad.SubFormat = GUID{};
        check("surround parser rejects unknown sample subtype", refuses(bad));
        bad = wave; bad.Format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; bad.Format.cbSize = 0;
        check("plain multichannel float cannot supply a speaker layout", refuses(bad));
        bad.Format.wFormatTag = WAVE_FORMAT_PCM;
        check("plain multichannel PCM cannot supply a speaker layout", refuses(bad));
        for (const uint32_t mask : {0u, 3u})
        {
            const auto stereo = waveFor(2, mask, floating); Codec::Format legacy, optional;
            check("both policies preserve existing accepted stereo masks",
                aura::decodeWaveFormat(&stereo.Format, legacy) && aura::decodeWaveFormat(&stereo.Format, optional, downmix)
                && legacy.channels == 2 && optional.channels == 2 && legacy.channelMask == mask && optional.channelMask == mask);
        }
        check("surround policy still rejects a conflicting stereo mask", refuses(waveFor(2, 0x30, floating)));
    }
    {
        WAVEFORMATEX mix{}; mix.nSamplesPerSec = 48000;
        // Deliberately unusable shared channels/container: an explicit request
        // must be admitted from its own exact stereo PCM24 descriptor only.
        mix.nChannels = 8; mix.wBitsPerSample = 64;
        for (uint32_t rate : aura::audioSampleRates) for (bool padded : {false, true})
        {
            WAVEFORMATEXTENSIBLE wave{}; aura::PcmCodec::Format pcm;
            unsigned probes = 0;
            const auto result = aura::selectExclusiveCaptureWaveFormat(rate, &mix, padded, wave, pcm,
                [&](const WAVEFORMATEX* candidate)
                {
                    ++probes; aura::PcmCodec::Format decoded;
                    return aura::decodeWaveFormat(candidate, decoded) && decoded.sampleRate == rate
                        && decoded.channels == 2 && decoded.containerBits == (padded ? 32 : 24)
                        && decoded.validBits == 24 && decoded.blockAlign == (padded ? 8 : 6)
                        && decoded.type == aura::PcmCodec::Type::signedInteger ? S_OK : E_UNEXPECTED;
                });
            check("explicit capture rate probes exactly the selected PCM24 request despite different engine format",
                result == S_OK && probes == 1 && pcm.sampleRate == rate && wave.Format.nSamplesPerSec == rate);
            check("explicit capture rate needs no mix descriptor",
                aura::selectExclusiveCaptureWaveFormat(rate, nullptr, padded, wave, pcm,
                    [](const WAVEFORMATEX*) { return S_OK; }) == S_OK && pcm.sampleRate == rate);
        }
        WAVEFORMATEXTENSIBLE wave{}; aura::PcmCodec::Format pcm;
        check("zero exclusive capture rate retains legacy mix rate and packed representation",
            aura::selectExclusiveCaptureWaveFormat(0, &mix, false, wave, pcm,
                [](const WAVEFORMATEX*) { return S_OK; }) == S_OK
            && pcm.sampleRate == 48000 && pcm.containerBits == 24 && pcm.validBits == 24);
        for (const auto error : {S_FALSE, AUDCLNT_E_UNSUPPORTED_FORMAT, E_ACCESSDENIED})
        {
            unsigned probes = 0; pcm.sampleRate = 44100; wave.Format.nSamplesPerSec = 44100;
            const auto result = aura::selectExclusiveCaptureWaveFormat(192000, &mix, true, wave, pcm,
                [&](const WAVEFORMATEX*) { ++probes; return error; });
            check("exclusive input refusal has no closest match, rate/container retry or selected-format mutation",
                result == (error == S_FALSE ? AUDCLNT_E_UNSUPPORTED_FORMAT : error)
                && probes == 1 && pcm.sampleRate == 44100 && wave.Format.nSamplesPerSec == 44100);
        }
        unsigned probes = 0;
        auto unexpectedProbe = [&](const WAVEFORMATEX*) { ++probes; return S_OK; };
        mix.nSamplesPerSec = 12345;
        check("invalid explicit or legacy input rate rejects before probing",
            aura::selectExclusiveCaptureWaveFormat(12345, &mix, false, wave, pcm, unexpectedProbe) == E_INVALIDARG
            && aura::selectExclusiveCaptureWaveFormat(0, &mix, false, wave, pcm, unexpectedProbe) == AUDCLNT_E_UNSUPPORTED_FORMAT
            && aura::selectExclusiveCaptureWaveFormat(0, nullptr, false, wave, pcm, unexpectedProbe) == AUDCLNT_E_UNSUPPORTED_FORMAT
            && probes == 0);
        check("valid explicit rate ignores an unsupported legacy mix rate",
            aura::selectExclusiveCaptureWaveFormat(192000, &mix, false, wave, pcm,
                [](const WAVEFORMATEX*) { return S_OK; }) == S_OK && pcm.sampleRate == 192000);
    }
    {
        const auto invalid = aura::queryExclusiveInputOptions(L"aura-input-missing-endpoint", 12345, true);
        check("exclusive input query rejects a nonnominal request without substituting mix rate",
            !invalid.supported && invalid.error == E_INVALIDARG && invalid.sampleRate == 12345);
        for (uint32_t rate : aura::audioSampleRates)
        {
            const auto missing = aura::queryExclusiveInputOptions(L"aura-input-missing-endpoint", rate);
            check("exclusive input query preserves each requested rate on missing endpoint failure",
                !missing.supported && FAILED(missing.error) && missing.sampleRate == rate);
        }
        // Bounded read-only live query: no Initialize, Start, PCM or settings
        // mutation. Missing devices and unsupported driver requests are valid.
        std::vector<aura::AudioEndpoint> inputs;
        const auto enumerated = aura::listCaptureEndpoints(inputs);
        check("capture endpoints enumerate for read-only exclusive input rate queries", SUCCEEDED(enumerated));
        if (SUCCEEDED(enumerated) && !inputs.empty())
        {
            for (uint32_t rate : aura::audioSampleRates) for (bool padded : {false, true})
            {
                const auto query = aura::queryExclusiveInputOptions(inputs.front().id, rate, padded);
                check("per-rate exclusive input query returns exact representation or explicit failure",
                    query.sampleRate == rate && (query.supported
                        ? query.error == S_OK && query.channels == 2 && !query.floatingPoint
                            && query.validBits == 24 && query.containerBits == (padded ? 32u : 24u)
                        : FAILED(query.error)));
            }
            std::vector<aura::RenderEndpoint> outputs;
            if (SUCCEEDED(aura::listRenderEndpoints(outputs)) && !outputs.empty())
            {
                const auto wrongFlow = aura::queryExclusiveInputOptions(outputs.front().id, 192000);
                check("exclusive capture query refuses a render endpoint", !wrongFlow.supported && FAILED(wrongFlow.error));
            }
        }
    }
    {
        using Sample = aura::OutputSampleFormat;
        constexpr Sample formats[]{Sample::float32, Sample::pcm32, Sample::pcm24In32, Sample::pcm24,
            Sample::pcm20In32, Sample::pcm20, Sample::pcm16};
        bool exact = true;
        for (unsigned requested = 0; requested < aura::outputCandidateCount; ++requested)
        {
            Sample parsed = Sample::automatic;
            exact &= aura::parseOutputSampleFormatToken(aura::outputSampleFormatToken(formats[requested]), parsed)
                && parsed == formats[requested];
            for (unsigned candidate = 0; candidate < aura::outputCandidateCount; ++candidate)
            {
                const auto pcm = aura::outputCandidates(48000, candidate);
                exact &= aura::outputSampleFormatCandidateMatches(formats[requested], pcm) == (requested == candidate)
                    && aura::outputSampleFormatCandidateMatches(Sample::automatic, pcm);
            }
        }
        check("all output tokens preserve exact float/integer valid/container identity", exact);
        Sample parsed = Sample::pcm16;
        check("Auto token recognized", aura::parseOutputSampleFormatToken("auto", parsed) && parsed == Sample::automatic);
        for (const char* token : {"", "AUTO", "PCM16", "24", "pcm24-in-32", " pcm16", "pcm16 "})
        {
            parsed = Sample::pcm20;
            check("unknown output token rejects without changing request", !aura::parseOutputSampleFormatToken(token, parsed)
                && parsed == Sample::pcm20);
        }
        WAVEFORMATEXTENSIBLE wave{}; aura::PcmCodec::Format pcm;
        unsigned calls = 0;
        auto status = aura::selectOutputWaveFormat(48000, Sample::pcm24In32, true, wave, pcm,
            [&](const WAVEFORMATEX* attempted)
            {
                ++calls;
                return attempted->wFormatTag == WAVE_FORMAT_EXTENSIBLE && attempted->wBitsPerSample == 32
                    && reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(attempted)->Samples.wValidBitsPerSample == 24
                    ? AUDCLNT_E_UNSUPPORTED_FORMAT : S_OK;
            });
        check("unsupported padded exact format never falls back to another layout or plain EX",
            status == AUDCLNT_E_UNSUPPORTED_FORMAT && calls == 1);
        for (auto requested : formats)
        {
            calls = 0;
            status = aura::selectOutputWaveFormat(48000, requested, true, wave, pcm,
                [&](const WAVEFORMATEX* attempted)
                { ++calls; return attempted->wFormatTag == WAVE_FORMAT_EXTENSIBLE ? AUDCLNT_E_UNSUPPORTED_FORMAT : S_OK; });
            const bool fullWidth = requested == Sample::float32 || requested == Sample::pcm32
                || requested == Sample::pcm24 || requested == Sample::pcm16;
            aura::PcmCodec::Format decoded;
            check("exclusive plain EX retry preserves exact full-width representation only",
                fullWidth ? status == S_OK && calls == 2 && wave.Format.cbSize == 0
                    && aura::decodeWaveFormat(&wave.Format, decoded) && aura::outputSampleFormatCandidateMatches(requested, decoded)
                    : status == AUDCLNT_E_UNSUPPORTED_FORMAT && calls == 1);
        }
        calls = 0; bool ordered = true;
        status = aura::selectOutputWaveFormat(48000, Sample::automatic, false, wave, pcm,
            [&](const WAVEFORMATEX* attempted)
            {
                aura::PcmCodec::Format decoded;
                ordered &= aura::decodeWaveFormat(attempted, decoded)
                    && aura::outputSampleFormatCandidateMatches(formats[calls], decoded);
                return ++calls == aura::outputCandidateCount ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
            });
        check("Auto shared keeps historical candidate order", status == S_OK && calls == 7 && ordered
            && aura::outputSampleFormatCandidateMatches(Sample::pcm16, pcm));
        calls = 0; ordered = true;
        constexpr unsigned plainIndices[]{0, 1, 3, 6};
        status = aura::selectOutputWaveFormat(48000, Sample::automatic, true, wave, pcm,
            [&](const WAVEFORMATEX* attempted)
            {
                aura::PcmCodec::Format decoded;
                const bool ordinary = calls >= aura::outputCandidateCount;
                const auto candidateIndex = ordinary ? plainIndices[calls - aura::outputCandidateCount] : calls;
                ordered &= aura::decodeWaveFormat(attempted, decoded)
                    && aura::outputSampleFormatCandidateMatches(formats[candidateIndex], decoded)
                    && (attempted->wFormatTag != WAVE_FORMAT_EXTENSIBLE) == ordinary;
                ++calls; return AUDCLNT_E_UNSUPPORTED_FORMAT;
            });
        check("Auto exclusive completes historical EXT pass before full-width plain EX pass",
            status == AUDCLNT_E_UNSUPPORTED_FORMAT && calls == 11 && ordered);
        calls = 0;
        status = aura::selectOutputWaveFormat(48000, Sample::automatic, true, wave, pcm,
            [&](const WAVEFORMATEX* attempted)
            {
                ++calls;
                return attempted->wFormatTag == WAVE_FORMAT_IEEE_FLOAT
                    || (attempted->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                        && IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(attempted)->SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
                    ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
            });
        check("Auto retains historically accepted later EXT layout over earlier plain EX",
            status == S_OK && calls == 2 && wave.Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE
                && aura::outputSampleFormatCandidateMatches(Sample::pcm32, pcm));
        calls = 0;
        status = aura::selectOutputWaveFormat(48000, Sample::automatic, true, wave, pcm,
            [&](const WAVEFORMATEX* attempted)
            {
                ++calls;
                return attempted->wFormatTag == WAVE_FORMAT_PCM && attempted->wBitsPerSample == 16
                    ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
            });
        check("Auto admits exact full-width plain EX after every EXT candidate is unsupported",
            status == S_OK && calls == 11 && wave.Format.wFormatTag == WAVE_FORMAT_PCM && wave.Format.cbSize == 0
                && aura::outputSampleFormatCandidateMatches(Sample::pcm16, pcm));
        calls = 0;
        status = aura::selectOutputWaveFormat(48000, Sample::pcm16, false, wave, pcm,
            [&](const WAVEFORMATEX*) { ++calls; return S_FALSE; });
        check("closest shared format is never accepted or retried as plain EX", status == AUDCLNT_E_UNSUPPORTED_FORMAT && calls == 1);
        calls = 0;
        status = aura::selectOutputWaveFormat(48000, Sample::automatic, true, wave, pcm,
            [&](const WAVEFORMATEX*) { ++calls; return AUDCLNT_E_DEVICE_INVALIDATED; });
        check("non-format failure preserves HRESULT without retry", status == AUDCLNT_E_DEVICE_INVALIDATED && calls == 1);
        calls = 0;
        status = aura::selectOutputWaveFormat(48000, static_cast<Sample>(999), true, wave, pcm,
            [&](const WAVEFORMATEX*) { ++calls; return S_OK; });
        check("invalid typed output request rejects before querying", status == E_INVALIDARG && calls == 0);
        const auto options = aura::queryOutputOptions(L"", false, 48000, false, Sample::pcm24);
        const auto capacity = aura::queryOutputCapacity(L"", true, false, 48000, 256, Sample::pcm20In32);
        const auto rates = aura::queryOutputRates(L"", false, false, Sample::pcm16);
        bool boundRates = rates.size() == aura::audioSampleRates.size();
        for (const auto& rate : rates) boundRates &= !rate.supported && rate.requestedFormat == Sample::pcm16;
        check("failed format capacity and rate queries retain requested representation",
            !options.supported && options.error == E_INVALIDARG && options.requestedFormat == Sample::pcm24
                && !capacity.supported && capacity.error == E_INVALIDARG && capacity.requestedFormat == Sample::pcm20In32 && boundRates);
        const std::atomic<bool> cancelled{true};
        check("cancelled rate scan yields no partial formats",
            aura::queryOutputRates(L"", true, false, Sample::pcm24, &cancelled).empty());
    }
    {
        const aura::OutputDuckingResult initial;
        check("output ducking default records no unperformed API success",
            initial.state == aura::OutputDuckingState::notAttempted && initial.error == 0);
        for (bool raw : {false,true})
        {
            DuckingClient client;
            if (raw) aura::requestSharedRawProperties(client);
            client.simulateInitialize();
            const auto result = aura::configureOutputDucking(client,false);
            client.simulateStart();
            check(raw ? "shared RAW output sets TRUE once after Initialize and releases before Start"
                      : "ordinary shared output sets TRUE once after Initialize and releases before Start",
                result.state == aura::OutputDuckingState::applied && result.error == S_OK && client.services == 1 &&
                client.session.preferences == 1 && client.session.preference == TRUE && client.session.references == 1 &&
                client.session.releases == 2 && client.session.sameThread && client.session.contract &&
                client.session.unexpected == 0 && client.session.calls == (raw ? "BIGQPRRT" : "IGQPRRT") && client.raw == raw);
        }
        DuckingClient exclusive; exclusive.simulateInitialize();
        const auto skipped = aura::configureOutputDucking(exclusive,true); exclusive.simulateStart();
        check("exclusive output skips all session services with explicit not-applicable state",
            skipped.state == aura::OutputDuckingState::exclusiveNotApplicable && skipped.error == 0 &&
            exclusive.services == 0 && exclusive.session.calls == "IT" && exclusive.session.contract && exclusive.session.references == 1);
        for (unsigned stage = 0; stage < 5; ++stage)
        {
            DuckingClient client;
            const HRESULT error = stage == 0 ? AUDCLNT_E_DEVICE_INVALIDATED : stage == 1 ? E_NOINTERFACE
                : stage == 2 ? E_ACCESSDENIED : E_POINTER;
            if (stage == 0) client.serviceError = error;
            if (stage == 1) client.session.queryError = error;
            if (stage == 2) client.session.preferenceError = error;
            if (stage == 3) client.nullService = true;
            if (stage == 4) client.session.nullQuery = true;
            client.simulateInitialize();
            const auto result = aura::configureOutputDucking(client,false);
            client.simulateStart(); // Optional preference failure never owns Start.
            const auto expected = stage == 0 || stage == 3 ? aura::OutputDuckingState::getServiceFailed
                : stage == 1 || stage == 4 ? aura::OutputDuckingState::queryFailed : aura::OutputDuckingState::setPreferenceFailed;
            const char* order = stage == 0 || stage == 3 ? "IGT" : stage == 1 || stage == 4 ? "IGQRT" : "IGQPRRT";
            check("optional ducking failure preserves stage HRESULT, releases references and allows subsequent Start",
                result.state == expected && result.error == error && client.session.calls == order && client.services == 1 &&
                client.session.preferences == unsigned(stage == 2) && client.session.references == 1 &&
                client.session.sameThread && client.session.contract && client.session.unexpected == 0);
        }
    }
    uint32_t frames = 0;
    for (uint32_t rate : aura::audioSampleRates)
    {
        aura::transport::OutputStartupFade fade;
        bool exact = fade.prepare(rate) && fade.durationFrames() == rate / 100;
        for (int n = 0; n < 8192; ++n)
        { float left = 0, right = 0; fade.apply(left, right, true); exact &= left == 0 && right == 0 && fade.progressedFrames() == 0; }
        float previous = 0;
        for (uint32_t n = 0; n < fade.durationFrames(); ++n)
        {
            float left = .75f, right = -.25f; fade.apply(left, right, true);
            const float gain = float(n) / float(fade.durationFrames() - 1);
            exact &= left == .75f * gain && right == -.25f * gain && gain >= previous;
            previous = gain;
        }
        float left = -.1234567f, right = .7654321f; fade.apply(left, right, true);
        exact &= left == -.1234567f && right == .7654321f && fade.gain() == 1;
        check((juce::String("one-shot 10ms stereo fade preserves long PDC silence and exact steady samples at ") + juce::String(rate)).toRawUTF8(), exact);
    }
    aura::transport::OutputStartupFade stoppedFade; stoppedFade.prepare(48000);
    for (int n = 0; n < 120; ++n) { float left = 1, right = -1; stoppedFade.apply(left, right, true); }
    const float lastGain = stoppedFade.gain(); bool held = true;
    for (int n = 0; n < 64; ++n)
    {
        const float ramp = 1 - float(n + 1) / 64;
        float left = ramp, right = -ramp; stoppedFade.apply(left, right, false);
        held &= left == ramp * lastGain && right == -ramp * lastGain && stoppedFade.progressedFrames() == 120;
    }
    check("unfinished startup holds last gain through existing fault drain ramp", held);
    stoppedFade.prepare(48000); float unacceptedLeft = 1, unacceptedRight = -1;
    stoppedFade.apply(unacceptedLeft, unacceptedRight, false);
    check("no accepted DSP output cannot start or pass startup audio", unacceptedLeft == 0 && unacceptedRight == 0 && stoppedFade.progressedFrames() == 0);
    float quietLeft = 0, firstRight = .4f; stoppedFade.apply(quietLeft, firstRight, true);
    check("right-only first signal starts both channels at zero", firstRight == 0 && stoppedFade.progressedFrames() == 1);
    for (int n = 1; n < 480; ++n) { float left = .2f, right = .4f; stoppedFade.apply(left, right, true); }
    for (int n = 0; n < 8192; ++n) { float left = 0, right = 0; stoppedFade.apply(left, right, true); }
    float resumedLeft = .25f, resumedRight = -.75f; stoppedFade.apply(resumedLeft, resumedRight, true);
    check("silence and resumed music cannot rearm a completed startup fade", resumedLeft == .25f && resumedRight == -.75f);
    check("unsupported output rate resets fade and refuses preparation", !stoppedFade.prepare(12345) && stoppedFade.durationFrames() == 0 && stoppedFade.progressedFrames() == 0);
    struct PropertyProbe
    {
        AudioClientProperties received{}; int calls = 0; HRESULT result = S_OK;
        HRESULT SetClientProperties(const AudioClientProperties* value) { received = *value; ++calls; return result; }
    } probe;
    check("RAW requests exact non-offloaded media properties", aura::requestSharedRawProperties(probe) == S_OK
        && probe.calls == 1 && probe.received.cbSize == sizeof(AudioClientProperties)
        && probe.received.bIsOffload == FALSE && probe.received.eCategory == AudioCategory_Media
        && probe.received.Options == AUDCLNT_STREAMOPTIONS_RAW);
    probe.result = AUDCLNT_E_RAW_MODE_UNSUPPORTED;
    check("RAW rejection preserves original HRESULT without fallback", aura::requestSharedRawProperties(probe) == AUDCLNT_E_RAW_MODE_UNSUPPORTED && probe.calls == 2);
    const auto conflicting = aura::queryOutputOptions(L"aura-missing", true, 48000, true);
    check("exclusive RAW conflict refuses before endpoint activation", !conflicting.supported && conflicting.error == E_INVALIDARG && conflicting.raw && conflicting.exclusive);
    check("10ms device period is 441 source-format frames at44.1k", aura::deviceTimeFrames(100000, 44100, frames) && frames == 441);
    check("10ms device period is 480 source-format frames at48k", aura::deviceTimeFrames(100000, 48000, frames) && frames == 480);
    check("10ms device period is 960 source-format frames at96k", aura::deviceTimeFrames(100000, 96000, frames) && frames == 960);
    for (uint32_t rate : aura::audioSampleRates)
        check((juce::String("10ms period scales at nominal rate ") + juce::String(rate)).toRawUTF8(),
            aura::deviceTimeFrames(100000, rate, frames) && frames == rate / 100);
    check("192k source prefill translates to44.1k output with exact frame ceiling", aura::WasapiBackend::requiredPrefill(768, 192000, 44100) == 3602);
    check("fractional device frame rounds upward", aura::deviceTimeFrames(10001, 44100, frames) && frames == 45);
    check("invalid times and overflowing product are rejected", !aura::deviceTimeFrames(0, 44100, frames)
        && !aura::deviceTimeFrames(-1, 44100, frames) && !aura::deviceTimeFrames(INT64_MAX, 96000, frames));
    check("shared exact format fundamentals bound periods", aura::sharedPeriods(4, 48, 448).size() == 101
        && aura::sharedPeriods(4, 49, 52) == std::vector<uint32_t>{52});
    check("shared empty or invalid ranges cannot offer a period", aura::sharedPeriods(0, 48, 448).empty()
        && aura::sharedPeriods(4, 449, 448).empty() && aura::sharedPeriods(32, 1, 31).empty());
    check("shared resource cap does not round unsupported period", aura::sharedPeriods(8191, 1, UINT32_MAX) == std::vector<uint32_t>{8191});
    const auto large = aura::planWasapiRenderBuffer(false, 3840, 8448);
    bool bounded = large.queue == 8192 && large.burst == 4096;
    for (uint32_t queued = 0; queued <= 8448; ++queued)
        bounded &= large.writable(queued) <= 8448 - queued && large.writable(queued) <= 4096
            && (queued >= large.queue ? !large.writable(queued) : large.writable(queued) > 0);
    check("384 kHz shared writes fit both the available device space and one worker reserve", bounded);
    check("the suggested shared reserve covers a catch-up write and the next endpoint period",
        aura::sharedCatchUpReserveQuanta(3840, 8448) == 31
        && aura::sharedCatchUpReserveQuanta(3840, 8448) * aura::transport::frames == large.burst + 3840
        && aura::sharedCatchUpReserveQuanta(4096, 8704) == aura::transport::maximumReservedQuanta);
    check("a single-write queue or invalid request has no extra catch-up recommendation",
        !aura::sharedCatchUpReserveQuanta(480, 1056)
        && !aura::sharedCatchUpReserveQuanta(3840, 7936)
        && !aura::sharedCatchUpReserveQuanta(480, 8448)
        && !aura::sharedCatchUpReserveQuanta(0, 0));
    uint32_t occupancy = large.queue;
    for (int wake = 0; wake < 48; ++wake)
    {
        const uint32_t consumed = wake == 1 ? 7680 : 3840;
        if (occupancy < consumed) { occupancy = 0; break; }
        occupancy -= consumed;
        occupancy += large.writable(occupancy);
    }
    check("a double-period wake recovers full padding without over-requesting the worker", occupancy == large.queue);
    check("ordinary shared and aligned exclusive endpoints keep their original geometry",
        aura::planWasapiRenderBuffer(false, 480, 1056).writable(576) == 480
        && aura::planWasapiRenderBuffer(false, 480, 1056).writable(0) == 1056
        && aura::planWasapiRenderBuffer(true, 441, 448).burst == 448
        && !aura::planWasapiRenderBuffer(true, 3840, 8448).burst);
    check("unknown or impossible periods and device allocations remain unavailable",
        !aura::planWasapiRenderBuffer(false, 0, 8448).burst
        && !aura::planWasapiRenderBuffer(false, 3840, 3839).burst
        && !aura::planWasapiRenderBuffer(false, 480, 8192).burst
        && !aura::planWasapiRenderBuffer(false, 3839, 8448).burst
        && !aura::planWasapiRenderBuffer(false, 8192, 8448).burst
        && !aura::planWasapiRenderBuffer(false, 3840, UINT32_MAX).burst
        && !large.writable(UINT32_MAX));
    check("exclusive default outside resource cap is never claimed actual", aura::exclusivePeriods(960, 96000, 48000) == std::vector<uint32_t>({960, 1024, 2048}));
    check("exclusive catalog offers frame and 15 ms requests in increasing order", aura::exclusivePeriods(132, 441, 44100)
        == std::vector<uint32_t>({132, 256, 441, 480, 512, 640, 662, 882, 960, 1024, 2048}));
    const auto periods882 = aura::exclusivePeriods(441, 882, 88200);
    check("88.2 kHz exposes 1323 requested frames, with actual alignment left to the driver",
        std::count(periods882.begin(), periods882.end(), 1323) == 1
        && std::find(periods882.begin(), periods882.end(), 1328) == periods882.end());
    check("exclusive invalid ranges cannot offer request", aura::exclusivePeriods(960, 480, 48000).empty()
        && aura::exclusivePeriods(8193, 96000, 48000).empty());
    check("prefill converts96k input to44.1k client output frames", aura::WasapiBackend::requiredPrefill(768, 96000, 44100) == 1801);
    check("upconversion prefill retains ClockBridge512 target floor", aura::WasapiBackend::requiredPrefill(768, 44100, 96000) == 512);
    check("small burst prefill retains ClockBridge512 target floor", aura::WasapiBackend::requiredPrefill(1, 48000, 48000) == 512);
    check("192k input single output quantum requires1929 tracking input frames", aura::WasapiBackend::requiredPrefill(256,192000,44100) == 1929);
    check("same-rate512 buffer requires641 input frames including history", aura::WasapiBackend::requiredPrefill(512,48000,48000) == 641);
    check("exact512 target prepares actual upconversion bridge while511 rejects", []
    {
        aura::ClockBridge bridge;
        return !bridge.prepare(44100,96000,8192,511) && bridge.prepare(44100,96000,8192,512);
    }());
    check("unqualified rates have no implied prefill", aura::WasapiBackend::requiredPrefill(256, 12345, 48000) == 0);
    check("precise output plans 44.1 kHz and 96 or 192 kHz input to 48 kHz", aura::WasapiBackend::requiredPrefill(256,192000,44100,true)>0
        && aura::WasapiBackend::requiredPrefill(256,192000,48000,true)>0
        && aura::WasapiBackend::requiredPrefill(256,176400,48000,true)==0
        && aura::WasapiBackend::requiredPrefill(256,96000,48000,true)>0
        && aura::WasapiBackend::requiredPrefill(256,88200,48000,true)==0
        && aura::WasapiBackend::requiredPrefill(256,48000,48000,true)==0
        && aura::WasapiBackend::requiredPrefill(256,192000,48000,false)>0);
    {
        aura::WasapiBackend::Config candidate, canonical;
        candidate.captureId=L"aura-candidate-source"; candidate.renderId=L"aura-candidate-output";
        candidate.outputRate=96000; candidate.highQualitySrc=true; canonical.captureId=L"unchanged";
        check("unreleased precise route is refused before endpoint lookup and leaves output untouched",
            aura::WasapiBackend::validateRoute(candidate,canonical)==AUDCLNT_E_UNSUPPORTED_FORMAT && canonical.captureId==L"unchanged");
        candidate.outputRate=44100;
        check("released precise44.1 proceeds to missing endpoint lookup rather than candidate rejection",
            aura::WasapiBackend::validateRoute(candidate,canonical)!=AUDCLNT_E_UNSUPPORTED_FORMAT);
        candidate.outputRate=48000;
        for (const auto modes : {std::pair{false,false},std::pair{true,false},std::pair{false,true}})
        {
            candidate.exclusiveInput=modes.first; candidate.exclusiveOutput=modes.second; canonical.captureId=L"unchanged";
            check("precise48 unsupported modes fail before endpoint lookup and preserve canonical",
                aura::WasapiBackend::validateRoute(candidate,canonical)==AUDCLNT_E_UNSUPPORTED_FORMAT && canonical.captureId==L"unchanged");
        }
        candidate.exclusiveInput=candidate.exclusiveOutput=true;
        check("precise48 output passes output-only gate and still encounters missing endpoint",
            aura::WasapiBackend::validateRoute(candidate,canonical)!=AUDCLNT_E_UNSUPPORTED_FORMAT);
    }
    const auto invalid = aura::queryOutputOptions(L"aura-rate-missing-endpoint", false, 12345);
    check("unqualified endpoint rate explicitly fails", !invalid.supported && invalid.error == E_INVALIDARG && invalid.sampleRate == 12345);
    aura::WasapiBackend::Config config; config.captureId = L"aura-rate-missing-source"; config.renderId = L"aura-rate-missing-dac";
    for (const char* mutation : {"old protocol", "unprepared worker", "different declared rate", "different prepared rate", "unsupported rate", "exclusive RAW conflict", "invalid output format",
             "shared input rate", "loopback input rate", "unsupported input rate"})
    {
        auto shared = std::make_unique<aura::transport::Shared>();
        shared->preparedSampleRate = shared->sampleRate = 48000; shared->historyKind = aura::transport::HistoryKind::finite;
        InterlockedExchange(&shared->ready, 1);
        config.outputRate = 48000;
        config.outputFormat = aura::OutputSampleFormat::automatic;
        config.exclusiveOutput = config.rawOutput = false;
        config.exclusiveInput = config.loopback = false; config.inputSampleRate = 0;
        const juce::String name(mutation);
        if (name == "old protocol") shared->protocol = 3;
        if (name == "unprepared worker") shared->preparedSampleRate = 0;
        if (name == "different declared rate") shared->sampleRate = 44100;
        if (name == "different prepared rate") shared->preparedSampleRate = 96000;
        if (name == "unsupported rate") config.outputRate = shared->sampleRate = shared->preparedSampleRate = 12345;
        if (name == "exclusive RAW conflict") config.exclusiveOutput = config.rawOutput = true;
        if (name == "invalid output format") config.outputFormat = static_cast<aura::OutputSampleFormat>(999);
        if (name == "shared input rate") config.inputSampleRate = 192000;
        if (name == "loopback input rate") { config.inputSampleRate = 192000; config.exclusiveInput = config.loopback = true; }
        if (name == "unsupported input rate") { config.inputSampleRate = 12345; config.exclusiveInput = true; }
        if (name == "shared input rate" || name == "loopback input rate" || name == "unsupported input rate")
        {
            aura::WasapiBackend::Config canonical; canonical.captureId = L"unchanged";
            check((name + " rejected in preflight before endpoint lookup without replacing canonical request").toRawUTF8(),
                aura::WasapiBackend::validateRoute(config, canonical) == E_INVALIDARG && canonical.captureId == L"unchanged");
        }
        aura::WasapiBackend backend; const bool rejected = !backend.start(config, *shared); const auto observed = backend.diagnostics();
        check((name + " rejected before any audio thread starts").toRawUTF8(), rejected
            && observed.capturePhase == aura::WasapiBackend::Phase::idle && observed.renderPhase == aura::WasapiBackend::Phase::idle
            && !observed.captureStarted && !observed.renderStarted && observed.outputClientRate == 0);
    }
    auto* root = new juce::DynamicObject(); root->setProperty("suite", "sample rate and device period contract");
    root->setProperty("count", cases.size()); root->setProperty("failed", failed); root->setProperty("cases", juce::var(cases));
    return juce::File(argv[1]).replaceWithText(juce::JSON::toString(juce::var(root))) ? (failed ? 1 : 0) : 3;
}
