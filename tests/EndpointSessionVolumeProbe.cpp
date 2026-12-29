#include "transport/EndpointCatalog.h"
#include <juce_core/juce_core.h>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <array>

// Explicit local probe, not product startup: only these two fresh GUID sessions
// receive setters. NOPERSIST, no Start/GetBuffer, no endpoint/foreign setters.
int wmain(int argc, wchar_t** argv)
{
    if (argc != 3 || !*argv[1]) return 2;
    const juce::File output{juce::String(argv[2])};
    if (!juce::File::isAbsolutePath(juce::String(argv[2])) || output.exists() || !output.getParentDirectory().isDirectory()) return 2;
    using Microsoft::WRL::ComPtr;
    struct Apartment
    {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } apartment;
    juce::Array<juce::var> cases, rows;
    int failed = 0, initialized = 0, ownedWrites = 0;
    auto check = [&](const char* name, bool passed)
    {
        auto* entry = new juce::DynamicObject(); entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry)); failed += !passed;
    };
    const auto work = [&]() -> HRESULT
    {
        if (FAILED(apartment.hr)) return apartment.hr;
        ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
        auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(hr) || FAILED(hr = enumerator->GetDevice(argv[1], &device))) return hr;
        ComPtr<IMMEndpoint> endpoint; EDataFlow flow = eAll; DWORD state = 0;
        if (FAILED(hr = device.As(&endpoint)) || FAILED(hr = endpoint->GetDataFlow(&flow))
            || FAILED(hr = device->GetState(&state))) return hr;
        // Capture session controls can be tied to endpoint master controls:
        // a fresh GUID/NOPERSIST is NOT isolation on a recording endpoint.
        if (flow != eRender) return E_INVALIDARG;
        if (!(state & DEVICE_STATE_ACTIVE)) return AUDCLNT_E_DEVICE_INVALIDATED;
        std::array<GUID, 2> ids{};
        std::array<ComPtr<IAudioClient>, 2> clients;
        std::array<ComPtr<ISimpleAudioVolume>, 2> volumes;
        constexpr float levels[]{.25f, .75f}; constexpr BOOL mutes[]{TRUE, FALSE};
        for (size_t i = 0; i < clients.size(); ++i)
        {
            if (FAILED(hr = CoCreateGuid(&ids[i])) || FAILED(hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
                nullptr, reinterpret_cast<void**>(clients[i].GetAddressOf())))) return hr;
            struct Wave { WAVEFORMATEX* value = nullptr; ~Wave() { CoTaskMemFree(value); } } mix;
            if (FAILED(hr = clients[i]->GetMixFormat(&mix.value))) return hr;
            if (FAILED(hr = clients[i]->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST,
                1000000, 0, mix.value, &ids[i]))) return hr;
            ++initialized;
            if (FAILED(hr = clients[i]->GetService(IID_PPV_ARGS(&volumes[i])))) return hr;
            if (FAILED(hr = volumes[i]->SetMasterVolume(levels[i], nullptr))) return hr;
            ++ownedWrites;
            if (FAILED(hr = volumes[i]->SetMute(mutes[i], nullptr))) return hr;
            ++ownedWrites;
        }
        check("two distinct nonpersistent session identifiers", !IsEqualGUID(ids[0], ids[1]));
        const auto snapshot = aura::queryEndpointAudioSessions(argv[1]);
        check("production enumerator retains exact selected endpoint", snapshot.endpointId == argv[1] && snapshot.available && !snapshot.error);
        check("production enumeration not truncated", !snapshot.truncated);
        unsigned matched = 0; int ownedRows = 0;
        for (const auto& item : snapshot.sessions)
        {
            if (item.processId != GetCurrentProcessId()) continue;
            ++ownedRows;
            auto* row = new juce::DynamicObject(); row->setProperty("pid", int(item.processId)); row->setProperty("state", item.state);
            row->setProperty("stateError", item.error); row->setProperty("processError", item.processError);
            row->setProperty("volumeAvailable", item.volumeAvailable); row->setProperty("volumeError", item.volumeError);
            row->setProperty("volumeScalar", item.volumeScalar); row->setProperty("muteAvailable", item.muteAvailable);
            row->setProperty("muteError", item.muteError); row->setProperty("muted", item.muted); rows.add(juce::var(row));
            check("stopped owned session remains inactive", !item.error && item.state == 0 && !item.multipleProcesses);
            check("both session getters succeed independently", item.volumeAvailable && item.muteAvailable && !item.volumeError && !item.muteError);
            if (item.volumeAvailable && item.muteAvailable)
                for (size_t i = 0; i < volumes.size(); ++i)
                    if (item.volumeScalar == levels[i] && item.muted == (mutes[i] != FALSE)) matched |= 1u << i;
        }
        check("same PID sessions remain two rows with distinct volume and mute", ownedRows == 2 && matched == 3);
        for (size_t i = 0; i < volumes.size(); ++i)
        {
            float scalar = 0; BOOL muted = FALSE;
            const auto volumeHr = volumes[i]->GetMasterVolume(&scalar), muteHr = volumes[i]->GetMute(&muted);
            check("production query leaves owned controls unchanged", volumeHr == S_OK && muteHr == S_OK && scalar == levels[i] && muted == mutes[i]);
        }
        return S_OK;
    }();
    check("native metadata probe completed", work == S_OK);
    auto* result = new juce::DynamicObject(); result->setProperty("cases", juce::var(cases));
    result->setProperty("failed", failed); result->setProperty("hresult", int(work)); result->setProperty("ownedRows", juce::var(rows));
    result->setProperty("endpoint", juce::String(argv[1])); result->setProperty("initializedStoppedSessions", initialized);
    result->setProperty("ownedNonpersistentSetters", ownedWrites); result->setProperty("audioStreamsStarted", false);
    result->setProperty("scope", "Production getter readback from two new stopped sessions; no existing session/endpoint volume writes, no PCM, defaults or device formats changed.");
    const bool saved = output.replaceWithText(juce::JSON::toString(juce::var(result)));
    return saved ? (failed ? 1 : 0) : 3;
}
