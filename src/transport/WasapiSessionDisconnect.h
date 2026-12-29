#pragma once
#include "WasapiSessionError.h"
#include <audioclient.h>
#include <audiopolicy.h>
#include <wrl/client.h>
#include <atomic>
#include <new>

namespace aura::transport
{
// Event-driven exclusive streams have no session notifications. After a wait
// timeout only, ask the same initialized client for a real endpoint error. The
// padding count is intentionally ignored: it is not authorization to read/write
// an exclusive buffer and a successful query does not prove PCM progress.
template<typename Client> HRESULT classifyWasapiWaitTimeout(Client& client) noexcept
{
    UINT32 ignored = 0;
    const auto hr = client.GetCurrentPadding(&ignored);
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED
        || hr == AUDCLNT_E_SERVICE_NOT_RUNNING
        ? hr : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}
// Created and destroyed on the audio client's owning COM thread. A notification
// owns its wake handle, so an in-flight callback never borrows an expired stack
// event or transport state. Shared-mode only; optional failure preserves waits.
class WasapiSessionDisconnect
{
    class Notification final : public IAudioSessionEvents
    {
    public:
        explicit Notification(HANDLE event) noexcept : wake(event) {}
        ~Notification() { CloseHandle(wake); }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
        {
            if (!object) return E_POINTER;
            *object = nullptr;
            if (iid != __uuidof(IUnknown) && iid != __uuidof(IAudioSessionEvents)) return E_NOINTERFACE;
            *object = static_cast<IAudioSessionEvents*>(this); AddRef(); return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&references)); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const auto remaining = InterlockedDecrement(&references);
            if (!remaining) delete this;
            return ULONG(remaining);
        }
        HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float[], DWORD, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason reason) override
        {
            if (!accepting.load(std::memory_order_acquire)) return S_OK;
            // A known exclusive takeover is occupation, not device loss. Do not
            // let a later generic invalidation authorize device-return recovery.
            // WTS closures also close streams. Map those notifications to
            // internal cancellation, not device loss; the first fault still wins.
            const HRESULT disconnected = reason == DisconnectReasonServerShutdown ? AUDCLNT_E_SERVICE_NOT_RUNNING
                : reason == DisconnectReasonExclusiveModeOverride ? AUDCLNT_E_DEVICE_IN_USE
                : (reason == DisconnectReasonSessionLogoff || reason == DisconnectReasonSessionDisconnected) ? E_ABORT
                : reason == DisconnectReasonDeviceRemoval ? AUDCLNT_E_DEVICE_INVALIDATED
                : reason == DisconnectReasonFormatChanged ? HRESULT(wasapiSessionFormatChanged) : S_OK;
            if (SUCCEEDED(disconnected)) return S_OK;
            HRESULT expected = S_OK;
            fault.compare_exchange_strong(expected, disconnected, std::memory_order_release);
            SetEvent(wake);
            return S_OK;
        }
        std::atomic<HRESULT> fault{S_OK};
        std::atomic<bool> accepting{true};
    private:
        LONG references = 1;
        HANDLE wake;
    };
public:
    WasapiSessionDisconnect() = default;
    WasapiSessionDisconnect(const WasapiSessionDisconnect&) = delete;
    WasapiSessionDisconnect& operator=(const WasapiSessionDisconnect&) = delete;
    ~WasapiSessionDisconnect()
    {
        if (!notification) return;
        notification->accepting.store(false, std::memory_order_release);
        // Do not release the control before unregistering its callback. If the
        // invalidated session refuses unregister, retain an inert registration
        // for process lifetime, rather than risking a late callback use-after-free.
        if (FAILED(session->UnregisterAudioSessionNotification(notification))) (void)session.Detach();
        else session.Reset();
        notification->Release();
    }
    HRESULT attach(IAudioSessionControl* control, HANDLE event) noexcept
    {
        if (notification) return E_UNEXPECTED;
        if (!control || !event) return E_POINTER;
        HANDLE owned = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &owned, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return HRESULT_FROM_WIN32(GetLastError());
        auto* candidate = new (std::nothrow) Notification(owned);
        if (!candidate) { CloseHandle(owned); return E_OUTOFMEMORY; }
        const auto hr = control->RegisterAudioSessionNotification(candidate);
        if (FAILED(hr)) { candidate->Release(); return hr; }
        session = control; notification = candidate;
        return S_OK;
    }
    template<typename Client> HRESULT attachClient(Client& client, HANDLE event) noexcept
    {
        Microsoft::WRL::ComPtr<IAudioSessionControl> control;
        const auto hr = client.GetService(IID_PPV_ARGS(&control));
        return FAILED(hr) ? hr : attach(control.Get(), event);
    }
    HRESULT error() const noexcept
    { return notification ? notification->fault.load(std::memory_order_acquire) : S_OK; }
private:
    Microsoft::WRL::ComPtr<IAudioSessionControl> session;
    Notification* notification = nullptr;
};
}
