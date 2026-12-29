#include "EndpointNotifications.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <atomic>

namespace aura
{
namespace
{
class Notifications final : public IMMNotificationClient
{
public:
    std::atomic<uint32_t> changed{0};
    std::atomic<bool> defaultsChanged{false}, accepting{true};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMNotificationClient)) return E_NOINTERFACE;
        *object = static_cast<IMMNotificationClient*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&references)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = InterlockedDecrement(&references);
        if (!remaining) delete this;
        return ULONG(remaining);
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return signal(EndpointNotifications::deviceListChanged); }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return signal(EndpointNotifications::deviceListChanged); }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return signal(EndpointNotifications::deviceListChanged); }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override
    {
        if ((flow == eRender || flow == eAll) && accepting.load(std::memory_order_relaxed))
            defaultsChanged.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override
    {
        const bool streamConfiguration = IsEqualPropertyKey(key, PKEY_AudioEngine_DeviceFormat)
            || IsEqualPropertyKey(key, PKEY_AudioEngine_OEMFormat)
            || IsEqualPropertyKey(key, PKEY_AudioEndpoint_PhysicalSpeakers)
            || IsEqualPropertyKey(key, PKEY_AudioEndpoint_Disable_SysFx)
            || IsEqualPropertyKey(key, PKEY_AudioEndpoint_Supports_EventDriven_Mode);
        return signal(EndpointNotifications::propertiesChanged
            | (streamConfiguration ? EndpointNotifications::streamConfigurationChanged : 0u));
    }
private:
    LONG references = 1;
    HRESULT signal(uint32_t reason) noexcept
    {
        if (accepting.load(std::memory_order_relaxed)) changed.fetch_or(reason, std::memory_order_release);
        return S_OK;
    }
};
static_assert(std::atomic<bool>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
}
struct EndpointNotifications::Impl
{
    HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT status = E_FAIL;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    Notifications* callback = nullptr;
    bool watching = false;
    explicit Impl(Subscription subscription)
    {
        // A simulated device list receives only its explicitly supplied events.
        if (subscription == Subscription::manual) { status = S_FALSE; return; }
        // An already initialized different apartment is usable; do not uninitialize it.
        if (FAILED(apartment) && apartment != RPC_E_CHANGED_MODE) { status = apartment; return; }
        status = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (FAILED(status)) return;
        callback = new Notifications;
        status = enumerator->RegisterEndpointNotificationCallback(callback);
        watching = SUCCEEDED(status);
        // Register does not AddRef. Our initial reference lives through unregister.
    }
    ~Impl()
    {
        if (callback)
        {
            callback->accepting.store(false, std::memory_order_release);
            const HRESULT stopped = watching ? enumerator->UnregisterEndpointNotificationCallback(callback) : S_OK;
            if (SUCCEEDED(stopped))
            {
                enumerator.Reset(); callback->Release();
            }
            else
            {
                // A failed unregister cannot prove callbacks stopped. Retain the
                // tiny inert callback and enumerator until process exit, never a
                // dangling pointer into the control view. No callbacks own UI.
                (void) enumerator.Detach();
            }
        }
        enumerator.Reset();
        if (SUCCEEDED(apartment)) CoUninitialize();
    }
};
EndpointNotifications::EndpointNotifications(Subscription subscription) : impl(std::make_unique<Impl>(subscription)) {}
EndpointNotifications::~EndpointNotifications() = default;
bool EndpointNotifications::registered() const noexcept { return impl->watching; }
int32_t EndpointNotifications::error() const noexcept { return impl->status; }
uint32_t EndpointNotifications::consumeChanges() noexcept
{
    return impl->callback ? impl->callback->changed.exchange(0, std::memory_order_acq_rel) : 0;
}
bool EndpointNotifications::consumeDefaultChanges() noexcept
{
    return impl->callback && impl->callback->defaultsChanged.exchange(false, std::memory_order_acq_rel);
}
}
