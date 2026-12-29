#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <new>
#include <string>
#include <thread>

namespace aura
{
// A read-only subscription to the render end of the selected Windows entry.
// Each subscription has its own state. A delayed callback after replacing an
// entry can never supply a reading for its successor.
class PlaybackVolumeWatch final
{
public:
    enum class Level : unsigned { pending, unavailable, normal, muted, zero };
    static Level classify(BOOL mute, float scalar) noexcept
    {
        if (mute) return Level::muted;
        if (!(scalar >= 0.f && scalar <= 1.f)) return Level::unavailable;
        return scalar == 0.f ? Level::zero : Level::normal;
    }

    explicit PlaybackVolumeWatch(std::wstring id) : endpoint(std::move(id))
    {
        try
        {
            std::thread([slot = state, key = endpoint]
            {
                const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (SUCCEEDED(hr))
                {
                    if (!slot->stop.load()) subscribe(key, slot);
                    CoUninitialize();
                }
                slot->level.store(Level::unavailable);
            }).detach();
        }
        catch (...) { state->level.store(Level::unavailable); }
    }
    ~PlaybackVolumeWatch()
    {
        // The worker owns the entire COM lifetime, including unregister.
        state->stop.store(true);
        state->stop.notify_one();
    }
    PlaybackVolumeWatch(const PlaybackVolumeWatch&) = delete;
    PlaybackVolumeWatch& operator=(const PlaybackVolumeWatch&) = delete;
    Level level() const noexcept { return state->level.load(); }
    const std::wstring endpoint;

private:
    struct State
    {
        std::atomic<Level> level{Level::pending};
        std::atomic<bool> stop{false};
    };
    static_assert(std::atomic<Level>::is_always_lock_free);
    std::shared_ptr<State> state = std::make_shared<State>();

    struct Listener final : IAudioEndpointVolumeCallback
    {
        explicit Listener(const std::shared_ptr<State>& slot) noexcept : reading(slot) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioEndpointVolumeCallback)) return E_NOINTERFACE;
            *out = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef(); return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const auto left = InterlockedDecrement(&refs);
            if (!left) delete this;
            return ULONG(left);
        }
        HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA data) override
        {
            if (!data) return E_POINTER;
            reading->level.store(classify(data->bMuted, data->fMasterVolume));
            return S_OK;
        }
        LONG refs = 1;
        const std::shared_ptr<State> reading;
    };

    static void subscribe(const std::wstring& id, const std::shared_ptr<State>& slot) noexcept
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> catalog;
        ComPtr<IMMDevice> device;
        ComPtr<IMMEndpoint> pin;
        ComPtr<IAudioEndpointVolume> volume;
        EDataFlow flow = eAll;
        DWORD flags = 0;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&catalog)))
            || FAILED(catalog->GetDevice(id.c_str(), &device)) || FAILED(device.As(&pin))
            || FAILED(pin->GetDataFlow(&flow)) || flow != eRender
            || FAILED(device->GetState(&flags)) || !(flags & DEVICE_STATE_ACTIVE)
            || FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(volume.GetAddressOf()))) || slot->stop.load()) return;

        ComPtr<IAudioEndpointVolumeCallback> listener;
        listener.Attach(new (std::nothrow) Listener(slot));
        if (!listener || FAILED(volume->RegisterControlChangeNotify(listener.Get()))) return;
        BOOL mute = FALSE;
        float scalar = -1.f;
        const bool valid = SUCCEEDED(volume->GetMute(&mute))
            && (mute || SUCCEEDED(volume->GetMasterVolumeLevelScalar(&scalar)));
        // A notification during either getter is newer than the initial read.
        auto pending = Level::pending;
        slot->level.compare_exchange_strong(pending, valid ? classify(mute, scalar) : Level::unavailable);
        slot->stop.wait(false);
        volume->UnregisterControlChangeNotify(listener.Get());
    }
};
}
