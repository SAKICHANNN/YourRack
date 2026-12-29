#include "apo/AuraApo.h"
#include "apo/LockedMemory.h"
#include "audio/ParametricEqKernel.h"
#include "audio/CrossfeedKernel.h"
#include "audio/StereoFieldProfile.h"
#include "audio/PeakLimiterKernel.h"
#include "audio/ChannelAlignmentKernel.h"
#include <array>
#include <algorithm>
#include <bit>
#include <numbers>
#include <xmmintrin.h>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>
#include <propidl.h>
#include <propvarutil.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <psapi.h>

using namespace aura::apo;
template<class T> struct Com
{
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T* operator->() const { return p; }
};
// Controlled IAudioMediaType test implementation. No registry/COM activation/device access.
class MediaType final : public IAudioMediaType
{
public:
    explicit MediaType(UINT32 channels = 2, UINT32 rate = 48000, DWORD mask = 0)
    {
        format = {floatFormat, channels, 4, 32, static_cast<float>(rate), mask ? mask : channels == 1 ? 4u : 3u};
        wave.Format = {WAVE_FORMAT_EXTENSIBLE, static_cast<WORD>(channels), rate, rate * channels * 4,
                       static_cast<WORD>(channels * 4), 32,
                       static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))};
        wave.Samples.wValidBitsPerSample = 32;
        wave.dwChannelMask = format.dwChannelMask;
        wave.SubFormat = floatFormat;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IAudioMediaType)) return E_NOINTERFACE;
        *result = static_cast<IAudioMediaType*>(this);
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --refs;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE IsCompressedFormat(BOOL* result) override
    {
        if (!result) return E_POINTER;
        *result = compressed; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsEqual(IAudioMediaType* other, DWORD* flags) override
    {
        if (!other || !flags) return E_POINTER;
        UNCOMPRESSEDAUDIOFORMAT f{};
        if (FAILED(other->GetUncompressedAudioFormat(&f))) return E_FAIL;
        const bool equal = f.guidFormatType == format.guidFormatType &&
            f.dwSamplesPerFrame == format.dwSamplesPerFrame &&
            f.dwBytesPerSampleContainer == format.dwBytesPerSampleContainer &&
            f.dwValidBitsPerSample == format.dwValidBitsPerSample &&
            f.fFramesPerSecond == format.fFramesPerSecond && f.dwChannelMask == format.dwChannelMask;
        *flags = equal ? AUDIOMEDIATYPE_EQUAL_FORMAT_TYPES | AUDIOMEDIATYPE_EQUAL_FORMAT_DATA : 0;
        return equal ? S_OK : S_FALSE;
    }
    const WAVEFORMATEX* STDMETHODCALLTYPE GetAudioFormat() override { return &wave.Format; }
    HRESULT STDMETHODCALLTYPE GetUncompressedAudioFormat(UNCOMPRESSEDAUDIOFORMAT* result) override
    {
        if (!result) return E_POINTER;
        if (formatFailure) return E_FAIL;
        *result = format; return S_OK;
    }
    std::atomic<ULONG> refs{1};
    UNCOMPRESSEDAUDIOFORMAT format{};
    WAVEFORMATEXTENSIBLE wave{};
    BOOL compressed = FALSE;
    bool formatFailure = false;
};

// In-memory property producer, independent of registry/device/endpoint ownership.
class Properties final : public IPropertyStore
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IPropertyStore)) return E_NOINTERFACE;
        *out = static_cast<IPropertyStore*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* n) override { if (!n) return E_POINTER; *n = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD index, PROPERTYKEY* key) override
    { if (!key) return E_POINTER; if (index) return E_INVALIDARG; *key = attenuationProperty; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* value) override
    {
        ++reads;
        if (!value) return E_POINTER;
        PropVariantInit(value);
        if (key.fmtid == stageOrderProperty.fmtid && key.pid == stageOrderProperty.pid)
        {
            value->vt = stageOrderType;
            if (stageOrderType == VT_UI4) value->ulVal = stageOrderWord;
            return S_OK;
        }
        if (key.fmtid == outputAttenuationProperty.fmtid && key.pid == outputAttenuationProperty.pid)
        {
            if (FAILED(outputError)) return outputError;
            value->vt = outputType;
            if (outputType == VT_UI4) value->ulVal = outputWord;
            return S_OK;
        }
        if (key.fmtid == channelAlignmentProperty.fmtid && key.pid == channelAlignmentProperty.pid)
        {
            if (FAILED(alignmentError)) return alignmentError;
            value->vt = alignmentType;
            if (alignmentType == VT_BLOB)
            {
                value->blob.cbSize = static_cast<ULONG>(alignmentState.size());
                value->blob.pBlobData = alignmentState.empty() ? nullptr : static_cast<BYTE*>(CoTaskMemAlloc(alignmentState.size()));
                if (!alignmentState.empty() && !value->blob.pBlobData) return E_OUTOFMEMORY;
                if (!alignmentState.empty()) std::copy(alignmentState.begin(),alignmentState.end(),value->blob.pBlobData);
            }
            return S_OK;
        }
        if (key.fmtid == limiterProperty.fmtid && key.pid == limiterProperty.pid)
        {
            if (FAILED(limiterError)) return limiterError;
            value->vt = limiterType;
            if (limiterType == VT_BLOB)
            {
                value->blob.cbSize = static_cast<ULONG>(limiterState.size());
                value->blob.pBlobData = limiterState.empty() ? nullptr : static_cast<BYTE*>(CoTaskMemAlloc(limiterState.size()));
                if (!limiterState.empty() && !value->blob.pBlobData) return E_OUTOFMEMORY;
                if (!limiterState.empty()) std::copy(limiterState.begin(),limiterState.end(),value->blob.pBlobData);
            }
            return S_OK;
        }
        if (key.fmtid == stereoFieldProperty.fmtid && key.pid == stereoFieldProperty.pid)
        {
            if (FAILED(stereoFieldError)) return stereoFieldError;
            value->vt = stereoFieldType;
            if (stereoFieldType == VT_BLOB)
            {
                value->blob.cbSize = static_cast<ULONG>(stereoFieldState.size());
                value->blob.pBlobData = stereoFieldState.empty() ? nullptr : static_cast<BYTE*>(CoTaskMemAlloc(stereoFieldState.size()));
                if (!stereoFieldState.empty() && !value->blob.pBlobData) return E_OUTOFMEMORY;
                if (!stereoFieldState.empty()) std::copy(stereoFieldState.begin(),stereoFieldState.end(),value->blob.pBlobData);
            }
            return S_OK;
        }
        if (key.fmtid == crossfeedProperty.fmtid && key.pid == crossfeedProperty.pid)
        {
            if (FAILED(crossfeedError)) return crossfeedError;
            value->vt = crossfeedType;
            if (crossfeedType == VT_BLOB)
            {
                value->blob.cbSize = static_cast<ULONG>(crossfeedState.size());
                value->blob.pBlobData = crossfeedState.empty() ? nullptr : static_cast<BYTE*>(CoTaskMemAlloc(crossfeedState.size()));
                if (!crossfeedState.empty() && !value->blob.pBlobData) return E_OUTOFMEMORY;
                if (!crossfeedState.empty()) std::copy(crossfeedState.begin(),crossfeedState.end(),value->blob.pBlobData);
            }
            return S_OK;
        }
        if (key.fmtid == eqProperty.fmtid && key.pid == eqProperty.pid)
        {
            if (FAILED(eqError)) return eqError;
            value->vt = eqType;
            if (eqType == VT_BLOB)
            {
                value->blob.cbSize = static_cast<ULONG>(eqState.size());
                value->blob.pBlobData = eqState.empty() ? nullptr : static_cast<BYTE*>(CoTaskMemAlloc(eqState.size()));
                if (!eqState.empty() && !value->blob.pBlobData) return E_OUTOFMEMORY;
                if (!eqState.empty()) std::copy(eqState.begin(),eqState.end(),value->blob.pBlobData);
            }
            return S_OK;
        }
        if (key.fmtid != attenuationProperty.fmtid || key.pid != attenuationProperty.pid) return E_INVALIDARG;
        if (FAILED(error)) return error;
        value->vt = type;
        if (type == VT_R4) value->fltVal = gain;
        if (type == VT_UI4) value->ulVal = attenuationWord;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override { return E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Commit() override { return E_ACCESSDENIED; }
    std::atomic<ULONG> refs{1};
    float gain = 0.25f; VARTYPE type = VT_R4; HRESULT error = S_OK; unsigned reads = 0;
    ULONG attenuationWord = 0;
    VARTYPE stageOrderType = VT_EMPTY;
    ULONG stageOrderWord = 0;
    VARTYPE outputType = VT_EMPTY;
    ULONG outputWord = 0;
    HRESULT outputError = S_OK;
    std::vector<BYTE> eqState; VARTYPE eqType = VT_EMPTY; HRESULT eqError = S_OK;
    std::vector<BYTE> crossfeedState; VARTYPE crossfeedType = VT_EMPTY; HRESULT crossfeedError = S_OK;
    std::vector<BYTE> stereoFieldState; VARTYPE stereoFieldType = VT_EMPTY; HRESULT stereoFieldError = S_OK;
    std::vector<BYTE> limiterState; VARTYPE limiterType = VT_EMPTY; HRESULT limiterError = S_OK;
    std::vector<BYTE> alignmentState; VARTYPE alignmentType = VT_EMPTY; HRESULT alignmentError = S_OK;
};

// Object-local CAPX producer. Activate below never invokes a Windows device API.
class CapxStores final : public IAudioSystemEffectsPropertyStore
{
public:
    CapxStores()
    {
        defaults.p = new Properties; user.p = new Properties; transient.p = new Properties;
        defaults->type = user->type = transient->type = VT_EMPTY;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER; *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IAudioSystemEffectsPropertyStore)) return E_NOINTERFACE;
        *out = static_cast<IAudioSystemEffectsPropertyStore*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; } // Stack-owned fixture.
    HRESULT open(unsigned index, DWORD access, IPropertyStore** out)
    {
        ++opens; readOnly &= access == STGM_READ; *out = nullptr;
        if (index == failedOpen) return E_ACCESSDENIED;
        if (nullStore) return S_OK;
        Properties* store = index == 0 ? defaults.p : index == 1 ? user.p : transient.p;
        store->AddRef(); *out = store; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OpenDefaultPropertyStore(DWORD access, IPropertyStore** out) override { return open(0,access,out); }
    HRESULT STDMETHODCALLTYPE OpenUserPropertyStore(DWORD access, IPropertyStore** out) override { return open(1,access,out); }
    HRESULT STDMETHODCALLTYPE OpenVolatilePropertyStore(DWORD access, IPropertyStore** out) override { return open(2,access,out); }
    HRESULT STDMETHODCALLTYPE ResetUserPropertyStore() override { ++writes; return E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE ResetVolatilePropertyStore() override { ++writes; return E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE RegisterPropertyChangeNotification(IAudioSystemEffectsPropertyChangeNotificationClient*) override { ++writes; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnregisterPropertyChangeNotification(IAudioSystemEffectsPropertyChangeNotificationClient*) override { ++writes; return E_NOTIMPL; }
    Com<Properties> defaults, user, transient;
    ULONG refs = 1; unsigned opens = 0, writes = 0, failedOpen = 99;
    bool readOnly = true, nullStore = false;
    bool released() const { return refs == 1 && defaults->refs == 1 && user->refs == 1 && transient->refs == 1; }
    unsigned reads() const { return defaults->reads + user->reads + transient->reads; }
};
class CapxEndpoint final : public IMMDevice
{
public:
    explicit CapxEndpoint(CapxStores& source) : stores(source) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER; *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMDevice)) return E_NOINTERFACE;
        *out = static_cast<IMMDevice*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE Activate(REFIID id, DWORD context, PROPVARIANT* params, void** out) override
    {
        ++activations; *out = nullptr;
        contract &= id == __uuidof(IAudioSystemEffectsPropertyStore) && context == CLSCTX_INPROC_SERVER &&
            params && params->vt == VT_CLSID && params->puuid && *params->puuid == propertyStoreContext;
        if (FAILED(error)) return error;
        if (!contract) return E_INVALIDARG;
        if (!nullActivation) { stores.AddRef(); *out = static_cast<IAudioSystemEffectsPropertyStore*>(&stores); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore**) override { ++unexpected; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR*) override { ++unexpected; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD*) override { ++unexpected; return E_NOTIMPL; }
    CapxStores& stores; ULONG refs = 1; unsigned activations = 0, unexpected = 0;
    HRESULT error = S_OK; bool contract = true, nullActivation = false;
};
class CapxCollection final : public IMMDeviceCollection
{
public:
    explicit CapxCollection(CapxEndpoint& device) : endpoint(device) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER; *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMDeviceCollection)) return E_NOINTERFACE;
        *out = static_cast<IMMDeviceCollection*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE GetCount(UINT* out) override { ++counts; *out = count; return countError; }
    HRESULT STDMETHODCALLTYPE Item(UINT index, IMMDevice** out) override
    {
        ++items; lastIndex = index; *out = nullptr;
        if (FAILED(itemError)) return itemError;
        if (!nullEndpoint) { endpoint.AddRef(); *out = &endpoint; } return S_OK;
    }
    CapxEndpoint& endpoint; ULONG refs = 1; UINT count = 3, lastIndex = 99;
    unsigned counts = 0, items = 0; HRESULT countError = S_OK, itemError = S_OK; bool nullEndpoint = false;
};

std::vector<BYTE> eqPayload()
{
    // Independent EQP1 producer: frequency/gain order then three bell Q values.
    const std::array<float,14> values{-3,80,0,300,0,1000,-6,3000,0,8000,0,1,2,1};
    std::vector<BYTE> bytes{'E','Q','P','1'};
    for (const auto v:values)
    {
        const auto bits=std::bit_cast<uint32_t>(v);
        for (unsigned n=0;n<4;++n) bytes.push_back(static_cast<BYTE>(bits>>(8*n)));
    }
    return bytes;
}
struct BellOracle
{
    // Independent BLT analog prototype, direct form I; production uses RBJ
    // sin/cos and transposed DFII. Only the middle bell is enabled in fixture.
    double b0,b1,b2,a1,a2,x1=0,x2=0,y1=0,y2=0;
    explicit BellOracle(double rate)
    {
        const double k=std::tan(std::numbers::pi*1000/rate), a=std::pow(10.,-6./40.), q=2;
        const double denominator=1+k/(q*a)+k*k;
        b0=(1+k*a/q+k*k)/denominator; b1=2*(k*k-1)/denominator;
        b2=(1-k*a/q+k*k)/denominator; a1=b1; a2=(1-k/(q*a)+k*k)/denominator;
    }
    double tick(double input)
    {
        const double x=input*std::pow(10.,-3./20.);
        const double y=b0*x+b1*x1+b2*x2-a1*y1-a2*y2;
        x2=x1;x1=x;y2=y1;y1=y;return y;
    }
};
struct ProfileOracle
{
    // Independent direct-form-I RBJ calculation for all five decoded bands.
    // No production coefficient generator or processing kernel is used here.
    struct Section
    {
        double b0=1,b1=0,b2=0,a1=0,a2=0,x1=0,x2=0,y1=0,y2=0;
        double tick(double x)
        {
            const double y=b0*x+b1*x1+b2*x2-a1*y1-a2*y2;
            x2=x1;x1=x;y2=y1;y1=y;return y;
        }
    };
    std::array<Section,5> sections{};
    double preamp;
    ProfileOracle(const aura::EqSettings& settings,double rate):preamp(std::pow(10.,settings.preampDb/20.))
    {
        for(size_t n=0;n<sections.size();++n)
        {
            const auto& band=settings.bands[n];auto& section=sections[n];
            if(band.gainDb==0)continue;
            const double omega=2*std::numbers::pi*std::min(double(band.frequencyHz),.45*rate)/rate;
            const double cosine=std::cos(omega),sine=std::sin(omega),amplitude=std::pow(10.,band.gainDb/40.);
            double denominator;
            if(n>0&&n<4)
            {
                const double alpha=sine/(2*band.q);
                section.b0=1+alpha*amplitude;section.b1=-2*cosine;section.b2=1-alpha*amplitude;
                denominator=1+alpha/amplitude;section.a1=-2*cosine;section.a2=1-alpha/amplitude;
            }
            else
            {
                const double sum=amplitude+1,difference=amplitude-1;
                const double slope=sine*std::sqrt(2*amplitude);
                if(n==0)
                {
                    section.b0=amplitude*(sum-difference*cosine+slope);
                    section.b1=2*amplitude*(difference-sum*cosine);
                    section.b2=amplitude*(sum-difference*cosine-slope);
                    denominator=sum+difference*cosine+slope;
                    section.a1=-2*(difference+sum*cosine);section.a2=sum+difference*cosine-slope;
                }
                else
                {
                    section.b0=amplitude*(sum+difference*cosine+slope);
                    section.b1=-2*amplitude*(difference+sum*cosine);
                    section.b2=amplitude*(sum+difference*cosine-slope);
                    denominator=sum-difference*cosine+slope;
                    section.a1=2*(difference-sum*cosine);section.a2=sum-difference*cosine-slope;
                }
            }
            section.b0/=denominator;section.b1/=denominator;section.b2/=denominator;
            section.a1/=denominator;section.a2/=denominator;
        }
    }
    double tick(double x)
    {
        x*=preamp;for(auto& section:sections)x=section.tick(x);return x;
    }
};
struct Check
{
    std::vector<std::pair<std::string, bool>> cases;
    void operator()(const char* name, bool pass)
    {
        cases.emplace_back(name, pass);
        if (!pass) std::cerr << "FAIL: " << name << '\n';
    }
};
// Standalone test-host resource budget, never part of the loaded APO. Locking can
// legitimately fail under a small default working-set minimum. Do not alter
// audiodg, enable privileges, or silently turn that failure into pageable data.
struct LockedTestHost
{
    SIZE_T beforeMin = 0, beforeMax = 0;
    bool valid = false, changed = false, applied = false;
    LockedTestHost()
    {
        if (!GetProcessWorkingSetSize(GetCurrentProcess(), &beforeMin, &beforeMax)) return;
        constexpr SIZE_T budget = 4 * 1024 * 1024;
        changed = beforeMin < budget;
        applied = changed && SetProcessWorkingSetSize(GetCurrentProcess(), budget, std::max(beforeMax, budget));
        const auto setterError = changed && !applied ? GetLastError() : ERROR_SUCCESS;
        SIZE_T actualMin = 0, actualMax = 0;
        const bool queried = GetProcessWorkingSetSize(GetCurrentProcess(), &actualMin, &actualMax);
        valid = (!changed || applied) && queried && actualMin >= budget;
        std::cout << "Own test-host locked-memory budget: beforeMin=" << beforeMin
                  << " beforeMax=" << beforeMax << " requestedMin=" << budget
                  << " setterError=" << setterError << " actualMin=" << actualMin
                  << " actualMax=" << actualMax << " configured=" << valid << '\n';
    }
    ~LockedTestHost()
    {
        if (applied)
        {
            const bool restored = SetProcessWorkingSetSize(GetCurrentProcess(), beforeMin, beforeMax);
            const auto error = restored ? ERROR_SUCCESS : GetLastError();
            SIZE_T actualMin = 0, actualMax = 0;
            const bool exact = restored && GetProcessWorkingSetSize(GetCurrentProcess(), &actualMin, &actualMax)
                && actualMin == beforeMin && actualMax == beforeMax;
            std::cout << "Own test-host working-set restoration: exact=" << exact << " error=" << error << '\n';
        }
    }
};
bool pagesLocked(const void* address, std::size_t bytes)
{
    if (!address || !bytes) return false;
    SYSTEM_INFO info{}; GetSystemInfo(&info);
    const auto pageSize = static_cast<std::uintptr_t>(info.dwPageSize);
    const auto first = reinterpret_cast<std::uintptr_t>(address) / pageSize * pageSize;
    const auto last = (reinterpret_cast<std::uintptr_t>(address) + bytes - 1) / pageSize * pageSize;
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages;
    for (auto page = first;; page += pageSize)
    {
        pages.push_back({reinterpret_cast<void*>(page), {}});
        if (page == last) break;
    }
    return K32QueryWorkingSetEx(GetCurrentProcess(), pages.data(), static_cast<DWORD>(pages.size() * sizeof(pages[0])))
        && std::all_of(pages.begin(), pages.end(), [](const auto& page)
            { return page.VirtualAttributes.Valid && page.VirtualAttributes.Locked; });
}
std::size_t lockedObjectAllocationBytes(const void* object)
{
    MEMORY_BASIC_INFORMATION region{};
    return VirtualQuery(object, &region, sizeof(region)) == sizeof(region)
        && region.State == MEM_COMMIT && region.Type == MEM_PRIVATE
        && region.BaseAddress == region.AllocationBase && region.RegionSize <= 1024 * 1024
        && pagesLocked(region.BaseAddress, region.RegionSize) ? region.RegionSize : 0;
}
struct LockedRegion
{
    std::uintptr_t address;
    std::size_t bytes;
    bool operator==(const LockedRegion&) const = default;
};
std::vector<LockedRegion> lockedSmallAllocations()
{
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const auto last = reinterpret_cast<std::uintptr_t>(info.lpMaximumApplicationAddress);
    std::vector<LockedRegion> allocations;
    for (auto address = reinterpret_cast<std::uintptr_t>(info.lpMinimumApplicationAddress); address < last;)
    {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) != sizeof(region))
            break;
        const auto begin = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        if (region.State == MEM_COMMIT && region.Type == MEM_PRIVATE
            && region.BaseAddress == region.AllocationBase && region.RegionSize <= 1024 * 1024
            && pagesLocked(region.BaseAddress, region.RegionSize))
            allocations.push_back({begin, region.RegionSize});
        const auto next = begin + region.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return allocations;
}
struct RingAllocationAudit
{
    struct Block { void* address; std::size_t bytes; };
    inline static std::vector<Block> live;
    inline static int calls = 0, failOn = 0;
};
template<class T> struct AuditedLockedAllocator : LockedAllocator<T>
{
    using value_type = T;
    T* allocate(std::size_t count)
    {
        if (++RingAllocationAudit::calls == RingAllocationAudit::failOn) throw std::bad_alloc();
        auto* memory = LockedAllocator<T>::allocate(count);
        try { RingAllocationAudit::live.push_back({memory, count * sizeof(T)}); }
        catch (...) { LockedAllocator<T>::deallocate(memory, count); throw; }
        return memory;
    }
    void deallocate(T* memory, std::size_t count) noexcept
    {
        std::erase_if(RingAllocationAudit::live, [memory](const auto& block) { return block.address == memory; });
        LockedAllocator<T>::deallocate(memory, count);
    }
};
void checkLockedStorage(Check& check)
{
    LockedAllocator<double> allocator;
    bool overflowRejected = false;
    try { auto* ignored = allocator.allocate(std::numeric_limits<std::size_t>::max() / sizeof(double) + 1); allocator.deallocate(ignored, 0); }
    catch (const std::bad_array_new_length&) { overflowRejected = true; }
    check("locked allocator rejects overflowing byte count before allocation", overflowRejected);
    check("zero-sized locked allocation owns no storage", allocator.allocate(0) == nullptr);
    for (int failure = 1; failure <= 3; ++failure)
    {
        RingAllocationAudit::calls = 0; RingAllocationAudit::failOn = failure;
        {
            aura::BasicPeakLimiterKernel<AuditedLockedAllocator> kernel;
            check("locked ring allocation failure rejects preparation without fallback", !kernel.prepare({}, 48000) && !kernel.isPrepared()
                  && RingAllocationAudit::calls == failure);
            kernel.releaseStorage();
            check("failed native preparation can return all locked capacity immediately", RingAllocationAudit::live.empty());
        }
        check("failed locked ring preparation frees every successful allocation at destruction", RingAllocationAudit::live.empty());
    }
    RingAllocationAudit::calls = 0; RingAllocationAudit::failOn = 0;
    {
        aura::BasicPeakLimiterKernel<AuditedLockedAllocator> kernel;
        aura::PeakLimiterKernel desktop;
        const bool prepared = kernel.prepare({}, 384000) && desktop.prepare({}, 384000);
        check("maximum-rate limiter prepares one audio buffer and two history rings",
            prepared && RingAllocationAudit::calls == 3 && RingAllocationAudit::live.size() == 3);
        check("every page of every actual limiter ring is physically locked", prepared && std::all_of(RingAllocationAudit::live.begin(), RingAllocationAudit::live.end(),
              [](const auto& block) { return pagesLocked(block.address, block.bytes); }));
        if (prepared)
        {
            std::array<float, 5000> left{}, right{};
            for (std::size_t i = 0; i < left.size(); ++i) { left[i] = float(2 * std::sin(i * .071)); right[i] = float(1.5 * std::cos(i * .031)); }
            auto refLeft = left, refRight = right;
            const auto allocations = RingAllocationAudit::calls;
            kernel.process(left.data(), right.data(), left.size());
            desktop.process(refLeft.data(), refRight.data(), refLeft.size());
            check("locked allocator preserves desktop limiter sample bits", std::equal(left.begin(), left.end(), refLeft.begin(),
                  [](float a, float b) { return std::bit_cast<UINT32>(a) == std::bit_cast<UINT32>(b); })
                  && std::equal(right.begin(), right.end(), refRight.begin(),
                  [](float a, float b) { return std::bit_cast<UINT32>(a) == std::bit_cast<UINT32>(b); }));
            check("processing retains the three resident allocations without allocating",
                allocations == RingAllocationAudit::calls && RingAllocationAudit::live.size() == 3);
            kernel.release();
            check("released kernel is unprepared while owned vector capacity stays locked", !kernel.isPrepared() && std::all_of(RingAllocationAudit::live.begin(), RingAllocationAudit::live.end(),
                  [](const auto& block) { return pagesLocked(block.address, block.bytes); }));
            kernel.releaseStorage();
            check("native storage release returns locked rings before owner destruction", RingAllocationAudit::live.empty());
        }
    }
    check("locked ring lifetime ends with its owning kernel", RingAllocationAudit::live.empty());
}
void checkAudioOnlyLimiter(Check& check)
{
    const auto originalCsr = _mm_getcsr();
    for (const auto rounding : {_MM_ROUND_NEAREST, _MM_ROUND_DOWN, _MM_ROUND_UP, _MM_ROUND_TOWARD_ZERO})
    {
        const auto csr = (originalCsr & ~_MM_ROUND_MASK) | rounding;
        _mm_setcsr(csr);
        bool predecessorExact = true;
        for (std::uint32_t n = 0; n <= 1024; ++n)
        {
            const auto bits = 0x3e800000u + n * 0x4000u; // [0.25, 1], includes exponent boundaries.
            const auto ceiling = std::bit_cast<float>(bits);
            predecessorExact &= std::bit_cast<std::uint32_t>(std::nextafter(ceiling, 0.f)) == bits - 1u;
        }
        check("positive ceiling predecessor equals nextafter under each host rounding mode", predecessorExact);
        for (const auto rate : aura::internalProcessingSampleRates)
        {
            // Configuration and processing deliberately use different modes.
            _mm_setcsr(originalCsr & ~_MM_ROUND_MASK);
            aura::PeakLimiterKernel metered, audioOnly;
            bool exact = metered.prepare({-.1f, 37}, rate) && audioOnly.prepare({-.1f, 37}, rate);
            std::array<float, 4096> left{}, right{};
            for (std::size_t n = 0; n < left.size(); ++n)
            { left[n] = float(1.5 * std::sin(n * .03)); right[n] = float(2.0 * std::cos(n * .07)); }
            left[47] = std::numeric_limits<float>::quiet_NaN(); right[79] = std::numeric_limits<float>::infinity();
            left[3500] = std::numeric_limits<float>::max();
            auto otherLeft = left, otherRight = right;
            _mm_setcsr(csr);
            bool meterObserved = false;
            for (std::size_t at = 0; exact && at < left.size();)
            {
                const auto frames = std::min<std::size_t>(at % 17 + 1, left.size() - at);
                metered.process(left.data() + at, right.data() + at, frames);
                audioOnly.processWithoutMeter(otherLeft.data() + at, otherRight.data() + at, frames);
                meterObserved |= metered.gainReductionDb() > 0;
                exact &= audioOnly.gainReductionDb() == 0;
                at += frames;
            }
            exact &= std::equal(left.begin(), left.end(), otherLeft.begin(), [](float a, float b) { return std::bit_cast<UINT32>(a) == std::bit_cast<UINT32>(b); })
                && std::equal(right.begin(), right.end(), otherRight.begin(), [](float a, float b) { return std::bit_cast<UINT32>(a) == std::bit_cast<UINT32>(b); });
            _mm_setcsr(originalCsr);
            check("all-rate audio-only limiter preserves every sample bit while desktop meter stays active", exact && meterObserved);
        }
    }
    _mm_setcsr(originalCsr);
}
struct ProfileEvidence
{
    bool provided=false,validated=false,defaultVerified=false,rawVerified=false,immutableVerified=false,neutral=false;
    bool nativeSerializeVerified=false,nativeDeserializeVerified=false;
    std::size_t bytes=0;
    ULONG serializedBytes=0;
    std::string serializedHex,compiledPropertyKey;
};
int writeResults(const std::filesystem::path& path,const Check& check,const ProfileEvidence& profile,const char* propertyField="eqProfile")
{
    int failed=0;std::ofstream file{path};
    file << "{\"suite\":\"unregistered APO COM and buffer contract\",\"count\":" << check.cases.size() << ",\"cases\":[";
    for(size_t i=0;i<check.cases.size();++i)
    {
        if(i)file << ',';
        file << "{\"name\":\"" << check.cases[i].first << "\",\"passed\":" << (check.cases[i].second?"true":"false") << '}';
        failed+=!check.cases[i].second;
    }
    file << "],\"failed\":" << failed << ",\"registered\":false,\"hardwareOpened\":false,\"realtimeResidencyQualified\":false";
    if(profile.provided)
        file << ",\"" << propertyField << "\":{\"bytes\":" << profile.bytes
             << ",\"validated\":" << (profile.validated?"true":"false")
             << ",\"serializedBytes\":" << profile.serializedBytes
             << ",\"serializedHex\":\"" << profile.serializedHex << '\"'
             << ",\"nativeSerializeVerified\":" << (profile.nativeSerializeVerified?"true":"false")
             << ",\"nativeDeserializeVerified\":" << (profile.nativeDeserializeVerified?"true":"false")
             << ",\"compiledPropertyKey\":\"" << profile.compiledPropertyKey << '\"'
             << ",\"defaultVerified\":" << (profile.defaultVerified?"true":"false")
             << ",\"rawVerified\":" << (profile.rawVerified?"true":"false")
             << ",\"immutableInitialization\":" << (profile.immutableVerified?"true":"false")
             << ",\"neutral\":" << (profile.neutral?"true":"false")
             << ",\"sampleRates\":" << (profile.defaultVerified&&profile.rawVerified?"[44100,48000,88200,96000,176400,192000]":"[]")
             << ",\"processing\":\"" << (std::string(propertyField)=="limiterProfile" ? "linked sample-peak limiter only" :
                 std::string(propertyField)=="channelAlignmentProfile" ? "independent integer channel delay gain and polarity only" :
                 std::string(propertyField)=="stereoFieldProfile" ? "stereo field only" :
                 std::string(propertyField)=="crossfeedProfile" ? "crossfeed only" : "five-band EQ and user preamp only") << "\"}";
    file << '}';file.flush();
    std::cout << check.cases.size() << " APO assertions, " << failed << " failed\n";
    return file&&failed==0?0:1;
}
bool serializeProfile(const std::vector<BYTE>& bytes,std::vector<BYTE>& decodedBytes,
                      Check& check,ProfileEvidence& evidence,const PROPERTYKEY& key=eqProperty)
{
    // Derive INF bytes from Windows' serializer, rather than guessing a
    // PROPVARIANT header or writing the raw EQP1 payload as REG_BINARY.
    PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());
    value.blob.pBlobData=const_cast<BYTE*>(bytes.data());
    SERIALIZEDPROPERTYVALUE* serialized=nullptr;
    const auto status=StgSerializePropVariant(&value,&serialized,&evidence.serializedBytes);
    evidence.nativeSerializeVerified=SUCCEEDED(status)&&serialized&&evidence.serializedBytes==bytes.size()+8;
    check("optional profile native VT_BLOB serialization has exact bounded length",evidence.nativeSerializeVerified);
    PROPVARIANT decoded{};
    if(evidence.nativeSerializeVerified)
    {
        constexpr char digits[]="0123456789abcdef";
        const auto* octets=reinterpret_cast<const BYTE*>(serialized);
        for(ULONG n=0;n<evidence.serializedBytes;++n)
        {
            if(n)evidence.serializedHex+=',';
            evidence.serializedHex+=digits[octets[n]>>4];evidence.serializedHex+=digits[octets[n]&15];
        }
        evidence.nativeDeserializeVerified=SUCCEEDED(StgDeserializePropVariant(serialized,evidence.serializedBytes,&decoded))
            &&decoded.vt==VT_BLOB&&decoded.blob.cbSize==bytes.size()&&decoded.blob.pBlobData
            &&std::equal(bytes.begin(),bytes.end(),decoded.blob.pBlobData);
        if(evidence.nativeDeserializeVerified)
            decodedBytes.assign(decoded.blob.pBlobData,decoded.blob.pBlobData+decoded.blob.cbSize);
    }
    check("optional profile native deserialize preserves exact blob",evidence.nativeDeserializeVerified);
    PropVariantClear(&decoded);if(serialized)CoTaskMemFree(serialized);
    wchar_t guid[39]{};
    const bool keyWritten=StringFromGUID2(key.fmtid,guid,static_cast<int>(std::size(guid)))==39;
    if(keyWritten)
    {
        for(const auto character:guid){if(!character)break;evidence.compiledPropertyKey+=static_cast<char>(character);}
        evidence.compiledPropertyKey+=','+std::to_string(key.pid);
    }
    check("optional profile reports property key from compiled APO definition",keyWritten);
    return evidence.nativeSerializeVerified&&evidence.nativeDeserializeVerified&&keyWritten;
}
struct Instance
{
    Com<IAudioProcessingObject> apo;
    Com<IAudioProcessingObjectRT> rt;
    Com<IAudioProcessingObjectConfiguration> config;
    bool create(IClassFactory* factory)
    {
        return SUCCEEDED(factory->CreateInstance(nullptr, __uuidof(IAudioProcessingObject),
                                                 reinterpret_cast<void**>(&apo.p))) &&
               SUCCEEDED(apo->QueryInterface(__uuidof(IAudioProcessingObjectRT), reinterpret_cast<void**>(&rt.p))) &&
               SUCCEEDED(apo->QueryInterface(__uuidof(IAudioProcessingObjectConfiguration),
                                             reinterpret_cast<void**>(&config.p)));
    }
};
struct Connections
{
    alignas(16) std::array<float, 32> source{}, destination{};
    APO_CONNECTION_DESCRIPTOR input{}, output{};
    APO_CONNECTION_DESCRIPTOR* ins[1]{&input};
    APO_CONNECTION_DESCRIPTOR* outs[1]{&output};
    APO_CONNECTION_PROPERTY inputData{}, outputData{};
    APO_CONNECTION_PROPERTY* inProps[1]{&inputData};
    APO_CONNECTION_PROPERTY* outProps[1]{&outputData};
    explicit Connections(IAudioMediaType* format)
    {
        input = {APO_CONNECTION_BUFFER_TYPE_EXTERNAL, reinterpret_cast<UINT_PTR>(source.data()), 8,
                 format, APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        output = {APO_CONNECTION_BUFFER_TYPE_EXTERNAL, reinterpret_cast<UINT_PTR>(destination.data()), 8,
                  format, APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        reset();
    }
    void reset()
    {
        for (size_t i = 0; i < source.size(); ++i) source[i] = static_cast<float>(i) * 0.02f - 0.2f;
        destination.fill(13.0f);
        inputData = {input.pBuffer, 8, BUFFER_VALID, APO_CONNECTION_PROPERTY_SIGNATURE};
        outputData = {output.pBuffer, 0, BUFFER_INVALID, APO_CONNECTION_PROPERTY_SIGNATURE};
    }
    bool invalidOutput() const { return outputData.u32BufferFlags == BUFFER_INVALID && outputData.u32ValidFrameCount == 0; }
};

struct CrossfeedOracle
{
    double pole, delay, feed, trim; std::array<double,2> previousInput{}, previousOutput{};
    std::array<std::vector<double>,2> filtered;
    explicit CrossfeedOracle(double rate,float amount=20,float cutoff=700,float milliseconds=.35f,float trimDb=0)
        :pole((1-std::tan(std::numbers::pi*cutoff/rate))/(1+std::tan(std::numbers::pi*cutoff/rate))),
        delay(double(milliseconds)*.001*rate),feed(double(amount)/100),trim(std::pow(10.,double(trimDb)/20)){}
    std::array<double,2> tick(double left,double right)
    {
        const std::array<double,2> input{left,right}; std::array<double,2> crossed{};
        for(size_t ch=0;ch<2;++ch)
        {
            const double y=(1-pole)*.5*(input[ch]+previousInput[ch])+pole*previousOutput[ch];
            previousInput[ch]=input[ch];previousOutput[ch]=y;filtered[ch].push_back(y);
            const auto at=static_cast<int>(filtered[ch].size())-1-static_cast<int>(std::floor(delay));
            const auto sample=[&](int index){return index>=0?filtered[ch][static_cast<size_t>(index)]:0.;};
            const double fraction=delay-std::floor(delay);
            crossed[ch]=(1-fraction)*sample(at)+fraction*sample(at-1);
        }
        return {trim*((1-feed)*left+feed*crossed[1]),trim*((1-feed)*right+feed*crossed[0])};
    }
};
std::vector<BYTE> crossfeedPayload(float feed = 20.f, float trim = 0.f)
{
    std::vector<BYTE> bytes{'X','F','D','1'};
    for(float value:{feed,700.f,.35f,trim})
    {
        const auto bits=std::bit_cast<uint32_t>(value);
        for(int byte=0;byte<4;++byte)bytes.push_back(static_cast<BYTE>(bits>>(byte*8)));
    }
    return bytes;
}
std::vector<BYTE> stereoFieldPayload(float width=150, float gainDb=-3, bool swap=false)
{
    std::vector<BYTE> bytes{'S','T','F',static_cast<BYTE>(swap?'2':'1')};
    for(float value:{width,gainDb})
    {
        const auto bits=std::bit_cast<uint32_t>(value);
        for(int byte=0;byte<4;++byte)bytes.push_back(static_cast<BYTE>(bits>>(byte*8)));
    }
    return bytes;
}
std::array<double,2> stereoFieldOracle(double left,double right,const aura::StereoFieldSettings& settings)
{
    // Independent M/S decomposition, normalized side reconstruction. Production
    // uses a direct two-by-two matrix. This oracle has no common latency/history.
    if(settings.swapChannels)std::swap(left,right);
    const double mid=(left+right)*.5,side=(left-right)*.5,width=settings.widthPercent/100.;
    const double scale=std::pow(10.,double(settings.gainDb)/20.)/std::max(1.,width);
    return {(mid+width*side)*scale,(mid-width*side)*scale};
}
void checkCapx(IClassFactory* factory, Check& check)
{
    auto initialize = [](Instance& instance, IMMDeviceCollection* collection, bool raw = false, bool discovery = false)
    {
        APOInitSystemEffects3 init{}; init.APOInit = {sizeof(init), classId};
        init.pDeviceCollection = collection; init.AudioProcessingMode = raw ? AUDIO_SIGNALPROCESSINGMODE_RAW : AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        init.InitializeForDiscoveryOnly = discovery;
        // Deliberately invalid pointers: these fields must not be touched by our APO.
        init.pAPOEndpointProperties = reinterpret_cast<IPropertyStore*>(UINT_PTR(1));
        init.pServiceProvider = reinterpret_cast<IServiceProvider*>(UINT_PTR(1));
        return instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init));
    };
    {
        Instance instance; instance.create(factory); Com<IAudioSystemEffects3> effects;
        check("v3 interface is available from actual DLL before initialization",
            instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p)) == S_OK);
        AUDIO_SYSTEMEFFECT* list = reinterpret_cast<AUDIO_SYSTEMEFFECT*>(UINT_PTR(1)); UINT count = 99;
        check("v3 discovery and SetState before initialization fail with cleared outputs",
            effects->GetControllableSystemEffectsList(&list,&count,nullptr) == APOERR_NOT_INITIALIZED && !list && count == 0 &&
            effects->SetAudioSystemEffectState(attenuationEffect,AUDIO_SYSTEMEFFECT_STATE_ON) == APOERR_NOT_INITIALIZED);
        list = reinterpret_cast<AUDIO_SYSTEMEFFECT*>(UINT_PTR(1)); count = 99;
        check("v3 discovery output pointers are validated and cleared",
            effects->GetControllableSystemEffectsList(nullptr,&count,nullptr) == E_POINTER && count == 0 &&
            effects->GetControllableSystemEffectsList(&list,nullptr,nullptr) == E_POINTER && !list);
    }
    for (unsigned layer = 0; layer < 4; ++layer)
    {
        CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
        if (layer < 3) { stores.defaults->type = VT_R4; stores.defaults->gain = .25f; }
        if (layer < 2) { stores.user->type = VT_R4; stores.user->gain = .5f; }
        if (layer == 0) { stores.transient->type = VT_R4; stores.transient->gain = .75f; }
        Instance instance; instance.create(factory);
        const auto status = initialize(instance,&collection);
        check("v3 uses final endpoint, exact CAPX context, read-only stores and releases references",
            status == S_OK && collection.lastIndex == 2 && endpoint.activations == 1 && endpoint.contract &&
            endpoint.unexpected == 0 && endpoint.refs == 1 && collection.refs == 1 && stores.released() &&
            stores.opens == 3 && stores.readOnly && stores.writes == 0);
        const auto reads = stores.reads();
        stores.transient->gain = 0; stores.user->gain = 0; stores.defaults->gain = 0;
        stores.transient->error = E_ACCESSDENIED;
        Com<MediaType> format; format.p = new MediaType; Connections c(format.p);
        bool processed = instance.config->LockForProcess(1,c.ins,1,c.outs) == S_OK;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        const float expected = layer == 0 ? .75f : layer == 1 ? .5f : layer == 2 ? .25f : 1.f;
        for (UINT n = 0; n < 16; ++n) processed &= c.destination[n] == c.source[n] * expected;
        check("v3 per-key Volatile/User/Default/absent precedence drives captured DSP without RT reads",
            processed && stores.reads() == reads);
        Com<IAudioSystemEffects3> effects; instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));
        AUDIO_SYSTEMEFFECT* list = nullptr; UINT count = 99;
        const auto listStatus = effects->GetControllableSystemEffectsList(&list,&count,nullptr);
        check("v3 fixed effects discovery reports actual ON state and canSetState false",
            listStatus == S_OK && count == UINT(layer < 3) && (layer == 3 ? !list :
                list && list[0].id == attenuationEffect && !list[0].canSetState && list[0].state == AUDIO_SYSTEMEFFECT_STATE_ON));
        CoTaskMemFree(list);
        check("v3 SetState validates enum and absent identity",
            effects->SetAudioSystemEffectState(classId,AUDIO_SYSTEMEFFECT_STATE_ON) == E_NOTFOUND &&
            effects->SetAudioSystemEffectState(attenuationEffect,static_cast<AUDIO_SYSTEMEFFECT_STATE>(2)) == E_INVALIDARG);
        if (layer < 3)
            check("v3 immutable SetState ON is idempotent and OFF refused without changing DSP",
                effects->SetAudioSystemEffectState(attenuationEffect,AUDIO_SYSTEMEFFECT_STATE_ON) == S_OK &&
                effects->SetAudioSystemEffectState(attenuationEffect,AUDIO_SYSTEMEFFECT_STATE_OFF) == E_NOTIMPL);
        instance.config->UnlockForProcess();
    }
    {
        // Split the three settings across layers and compare the actual combined
        // gain/EQ/crossfeed DLL path to the previously verified v2 DSP path.
        CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
        stores.defaults->type = VT_UI4; stores.defaults->attenuationWord = std::bit_cast<std::uint32_t>(.25118864f);
        stores.user->eqType = VT_BLOB; stores.user->eqState = eqPayload();
        stores.transient->crossfeedType = VT_BLOB; stores.transient->crossfeedState = crossfeedPayload();
        stores.defaults->stereoFieldType = VT_BLOB; stores.defaults->stereoFieldState = stereoFieldPayload();
        Com<Properties> producer; producer.p = new Properties;
        producer->gain = .25118864f; producer->eqType = producer->crossfeedType = VT_BLOB;
        producer->eqState = eqPayload(); producer->crossfeedState = crossfeedPayload();
        producer->stereoFieldType = VT_BLOB; producer->stereoFieldState = stereoFieldPayload();
        Instance v3, v2; v3.create(factory); v2.create(factory);
        APOInitSystemEffects2 init{}; init.APOInit = {sizeof(init),classId}; init.pAPOSystemEffectsProperties = producer.p;
        init.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        bool equal = initialize(v3,&collection) == S_OK && v2.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init)) == S_OK;
        Com<MediaType> format; format.p = new MediaType; Connections a(format.p), b(format.p);
        equal &= v3.config->LockForProcess(1,a.ins,1,a.outs) == S_OK && v2.config->LockForProcess(1,b.ins,1,b.outs) == S_OK;
        const auto reads = stores.reads();
        for (unsigned block = 0; block < 32; ++block)
        {
            a.reset(); b.reset(); v3.rt->APOProcess(1,a.inProps,1,a.outProps); v2.rt->APOProcess(1,b.inProps,1,b.outProps);
            equal &= a.outputData.u32BufferFlags == BUFFER_VALID && b.outputData.u32BufferFlags == BUFFER_VALID;
            equal &= std::equal(a.destination.begin(),a.destination.begin()+16,b.destination.begin());
        }
        check("CAPX input trim DWORD matches legacy float gain through EQ, crossfeed and stereo field",equal && reads == stores.reads());
        Com<IAudioSystemEffects3> effects; v3.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));
        AUDIO_SYSTEMEFFECT* list = nullptr; UINT count = 0;
        check("v3 combined discovery matches all four configured kernels",
            effects->GetControllableSystemEffectsList(&list,&count,nullptr) == S_OK && count == 4 && list &&
            list[0].id == attenuationEffect && list[1].id == eqEffect && list[2].id == crossfeedEffect && list[3].id == stereoFieldEffect &&
            std::all_of(list,list+count,[](const auto& e) { return !e.canSetState && e.state == AUDIO_SYSTEMEFFECT_STATE_ON; }));
        CoTaskMemFree(list); v3.config->UnlockForProcess(); v2.config->UnlockForProcess();
    }
    for (unsigned failure = 0; failure < 24; ++failure)
    {
        CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
        HRESULT expected = E_ACCESSDENIED;
        if (failure == 0) collection.countError = E_ACCESSDENIED;
        if (failure == 1) { collection.count = 0; expected = E_INVALIDARG; }
        if (failure == 2) collection.itemError = E_ACCESSDENIED;
        if (failure == 3) endpoint.error = E_ACCESSDENIED;
        if (failure >= 4 && failure <= 6) stores.failedOpen = failure - 4;
        if (failure == 7) stores.transient->error = E_ACCESSDENIED;
        if (failure == 8) { stores.transient->type = VT_UI4; expected = E_INVALIDARG; }
        if (failure == 9) { stores.transient->type = VT_R4; stores.transient->gain = std::numeric_limits<float>::quiet_NaN(); expected = E_INVALIDARG; }
        if (failure == 10) { stores.transient->eqType = VT_BLOB; stores.transient->eqState = {'?'}; expected = E_INVALIDARG; }
        if (failure == 11) { stores.transient->crossfeedType = VT_BLOB; stores.transient->crossfeedState = {'?'}; expected = E_INVALIDARG; }
        if (failure == 12) { collection.nullEndpoint = true; expected = E_POINTER; }
        if (failure == 13) { endpoint.nullActivation = true; expected = E_POINTER; }
        if (failure == 14) { stores.nullStore = true; expected = E_POINTER; }
        if (failure == 15) stores.user->error = E_ACCESSDENIED;
        if (failure == 16) stores.defaults->error = E_ACCESSDENIED;
        if (failure == 17) stores.transient->eqError = E_ACCESSDENIED;
        if (failure == 18) stores.transient->crossfeedError = E_ACCESSDENIED;
        if (failure == 19 || failure == 20)
        { stores.transient->type = VT_R4; stores.transient->gain = failure == 19 ? -.01f : 1.01f; expected = E_INVALIDARG; }
        if (failure == 21) { stores.transient->stereoFieldType = VT_BLOB; stores.transient->stereoFieldState = {'?'}; expected = E_INVALIDARG; }
        if (failure == 22) { stores.transient->stereoFieldType = VT_UI4; expected = E_INVALIDARG; }
        if (failure == 23) stores.transient->stereoFieldError = E_ACCESSDENIED;
        if (failure >= 21) { stores.defaults->stereoFieldType = VT_BLOB; stores.defaults->stereoFieldState = stereoFieldPayload(); }
        // Lower priority data cannot hide an invalid or unreadable higher layer.
        stores.defaults->type = VT_R4; stores.defaults->gain = .25f;
        Instance instance; instance.create(factory);
        check("v3 acquisition or property failure rejects atomically and releases all acquired COM references",
            initialize(instance,&collection) == expected && endpoint.refs == 1 && stores.released());
        collection.countError = collection.itemError = endpoint.error = S_OK; collection.count = 3;
        stores.failedOpen = 99; stores.transient->error = S_OK; stores.transient->type = VT_EMPTY;
        stores.user->error = stores.defaults->error = stores.transient->eqError = stores.transient->crossfeedError = S_OK;
        stores.transient->eqType = stores.transient->crossfeedType = VT_EMPTY;
        stores.transient->stereoFieldType = VT_EMPTY; stores.transient->stereoFieldError = S_OK;
        collection.nullEndpoint = endpoint.nullActivation = stores.nullStore = false;
        check("v3 failure permits corrected retry on same actual DLL instance",initialize(instance,&collection) == S_OK && stores.released());
    }
    for (bool raw : {false,true})
    {
        Instance instance; instance.create(factory);
        if (!raw)
        {
            check("v3 nonRAW missing collection fails visibly",initialize(instance,nullptr) == E_POINTER);
            continue;
        }
        check("v3 RAW ignores even invalid collection endpoint and services",initialize(instance,reinterpret_cast<IMMDeviceCollection*>(UINT_PTR(1)),true) == S_OK);
        Com<MediaType> format; format.p = new MediaType; Connections c(format.p);
        bool neutral = instance.config->LockForProcess(1,c.ins,1,c.outs) == S_OK;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        neutral &= std::equal(c.source.begin(),c.source.begin()+16,c.destination.begin());
        Com<IAudioSystemEffects3> effects; instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));
        AUDIO_SYSTEMEFFECT* list = nullptr; UINT count = 99;
        check("v3 RAW DSP is unity and controllable discovery empty",neutral && effects->GetControllableSystemEffectsList(&list,&count,nullptr) == S_OK && !list && count == 0);
        instance.config->UnlockForProcess();
    }
    {
        CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
        stores.defaults->type = VT_R4;
        Instance instance; instance.create(factory);
        Com<MediaType> format; format.p = new MediaType; Connections c(format.p);
        check("v3 discovery initialization succeeds but cannot LockForProcess",
            initialize(instance,&collection,false,true) == S_OK && instance.config->LockForProcess(1,c.ins,1,c.outs) == APOERR_NOT_INITIALIZED);
        Com<IAudioSystemEffects3> effects; instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));
        AUDIO_SYSTEMEFFECT* list = nullptr; UINT count = 0;
        check("v3 discovery-only still reports actual immutable effects",
            effects->GetControllableSystemEffectsList(&list,&count,nullptr) == S_OK && count == 1 && list && list[0].id == attenuationEffect);
        CoTaskMemFree(list);
    }
}
void checkCrossfeed(IClassFactory* factory,Check& check)
{
    for(UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u})for(bool withEq:{false,true})
    {
        Com<IPropertyStore> store;
        check("crossfeed Windows memory property producer",PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK);
        if(!store.p)continue;
        auto bytes=crossfeedPayload();PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());value.blob.pBlobData=bytes.data();
        bool produced=store->SetValue(crossfeedProperty,value)==S_OK;
        auto eq=eqPayload();
        if(withEq){value.blob.cbSize=static_cast<ULONG>(eq.size());value.blob.pBlobData=eq.data();produced&=store->SetValue(eqProperty,value)==S_OK;}
        Instance instance;const bool created=instance.create(factory);
        APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=store.p;
        init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        const bool initialized=created&&instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        check("native crossfeed blob captures with optional EQ",produced&&initialized);if(!initialized)continue;
        Com<IAudioSystemEffects2> effects;instance.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));
        GUID* ids=nullptr;UINT count=0;const auto status=effects->GetEffectsList(&ids,&count,nullptr);
        check("crossfeed effect discovery has exact active identities",status==S_OK&&count==(withEq?2u:1u)
            &&ids&&ids[count-1]==crossfeedEffect&&(!withEq||ids[0]==eqEffect));CoTaskMemFree(ids);
        Com<MediaType> mono;mono.p=new MediaType(1,rate);IAudioMediaType* accepted=nullptr;
        check("active stereo crossfeed rejects mono negotiation",FAILED(instance.apo->IsInputFormatSupported(nullptr,mono.p,&accepted))&&!accepted);
        if(accepted)accepted->Release();
        Connections monoConnections(mono.p);
        check("active crossfeed defensively rejects mono Lock",FAILED(instance.config->LockForProcess(1,monoConnections.ins,1,monoConnections.outs)));
        // Change then release producer: processing must keep the captured profile.
        value.vt=VT_EMPTY;store->SetValue(crossfeedProperty,value);store.p->Release();store.p=nullptr;
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        const bool locked=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        check("captured native crossfeed stereo locks after producer release",locked);if(!locked)continue;
        BellOracle bell[2]{BellOracle(rate),BellOracle(rate)};CrossfeedOracle oracle(rate);
        double error=0;bool tail=false,valid=true;UINT32 at=0,block=0;const UINT32 sizes[]{1,7,8,2,5};
        while(at<512)
        {
            const bool silent=at>=64;const UINT32 n=std::min({sizes[block++%5],512-at,silent?512-at:64-at});
            c.reset();c.inputData.u32ValidFrameCount=n;c.inputData.u32BufferFlags=silent?BUFFER_SILENT:BUFFER_VALID;
            if(silent)c.inputData.pBuffer=0;
            for(UINT32 f=0;f<n;++f){c.source[f*2]=float(.05*std::sin(.27*(at+f))+(at+f==0?.1:0));c.source[f*2+1]=float(-.03*std::cos(.31*(at+f)));}
            const auto csr=_mm_getcsr();instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=_mm_getcsr()==csr&&c.outputData.u32ValidFrameCount==n;
            for(UINT32 f=0;f<n;++f)
            {
                std::array<float,2> input{silent?0:c.source[f*2],silent?0:c.source[f*2+1]};
                if(withEq)for(size_t ch=0;ch<2;++ch)input[ch]=static_cast<float>(bell[ch].tick(input[ch]));
                const auto expected=oracle.tick(input[0],input[1]);
                for(size_t ch=0;ch<2;++ch){error=std::max(error,std::abs(c.destination[f*2+ch]-expected[ch]));
                    valid&=std::isfinite(c.destination[f*2+ch]);tail|=silent&&c.outputData.u32BufferFlags==BUFFER_VALID&&std::abs(c.destination[f*2+ch])>1e-8;}
            }
            at+=n;
        }
        check("native EQ then crossfeed matches independent recurrence with silent tail",valid&&tail&&error<2e-7);
        check("Reset clears both native histories without unlocking",instance.apo->Reset()==S_OK);
        c.reset();c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=0;instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        check("reset crossfeed silent input requires no storage and emits no tail",c.outputData.u32BufferFlags==BUFFER_SILENT);
        c.reset();c.outputData.pBuffer=c.inputData.pBuffer;
        CrossfeedOracle inplace(rate);BellOracle inplaceEq[2]{BellOracle(rate),BellOracle(rate)};
        auto original=c.source;instance.rt->APOProcess(1,c.inProps,1,c.outProps);double inplaceError=0;
        for(size_t f=0;f<8;++f){std::array<float,2> input{original[f*2],original[f*2+1]};
            if(withEq)for(size_t ch=0;ch<2;++ch)input[ch]=static_cast<float>(inplaceEq[ch].tick(input[ch]));
            const auto expected=inplace.tick(input[0],input[1]);for(size_t ch=0;ch<2;++ch)inplaceError=std::max(inplaceError,std::abs(c.source[f*2+ch]-expected[ch]));}
        check("native crossfeed in-place captures both channels before writes",c.outputData.u32BufferFlags==BUFFER_VALID&&inplaceError<2e-7);
        instance.config->UnlockForProcess();
    }
    Com<IPropertyStore> store;PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p));
    if(!store.p)return;
    auto bytes=crossfeedPayload();bytes[0]='?';PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());value.blob.pBlobData=bytes.data();store->SetValue(crossfeedProperty,value);
    Instance retry;retry.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=store.p;init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
    check("bad crossfeed state rejects initialization without committing",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==E_INVALIDARG);
    bytes=crossfeedPayload();value.blob.pBlobData=bytes.data();store->SetValue(crossfeedProperty,value);
    check("same APO can retry after bad crossfeed state",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK);
    bytes[0]='?';value.blob.pBlobData=bytes.data();store->SetValue(crossfeedProperty,value);
    Instance raw;raw.create(factory);init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_RAW;
    check("RAW ignores malformed crossfeed property and stays neutral",raw.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK);
    Com<MediaType> format;format.p=new MediaType;Connections c(format.p);raw.config->LockForProcess(1,c.ins,1,c.outs);raw.rt->APOProcess(1,c.inProps,1,c.outProps);
    check("RAW bypasses all captured crossfeed samples exactly",c.outputData.u32BufferFlags==BUFFER_VALID
        &&std::equal(c.source.begin(),c.source.begin()+16,c.destination.begin()));raw.config->UnlockForProcess();
}

void checkProfile(IClassFactory* factory,const std::vector<BYTE>& bytes,const aura::EqSettings& settings,
                  Check& check,ProfileEvidence& evidence)
{
    evidence.defaultVerified=true;evidence.rawVerified=true;evidence.immutableVerified=true;
    for(UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u})for(bool raw:{false,true})
    {
        Com<IPropertyStore> store;Instance tone;
        const bool created=PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK
            &&tone.create(factory);
        bool initialized=false,changed=false,locked=false;
        if(created)
        {
            PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());
            value.blob.pBlobData=const_cast<BYTE*>(bytes.data());
            APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};
            init.pAPOSystemEffectsProperties=store.p;
            init.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            initialized=store->SetValue(eqProperty,value)==S_OK
                &&tone.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
            // Change the producer to a different valid profile after Initialize,
            // then release it before any processing. Only captured bytes may apply.
            auto replacement=bytes;
            const auto preamp=std::bit_cast<uint32_t>(settings.preampDb==-24?0.f:-24.f);
            for(unsigned n=0;n<4;++n)replacement[4+n]=static_cast<BYTE>(preamp>>(8*n));
            value.blob.pBlobData=replacement.data();changed=store->SetValue(eqProperty,value)==S_OK;
            store.p->Release();store.p=nullptr;
        }
        check(raw?"optional profile initializes actual RAW APO":"optional profile initializes actual DEFAULT APO",initialized);
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        if(initialized)locked=tone.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        check(raw?"optional profile RAW format locks":"optional profile DEFAULT format locks",locked);
        bool valid=locked;double error=0;
        if(locked)
        {
            ProfileOracle oracle[2]{ProfileOracle(settings,rate),ProfileOracle(settings,rate)};
            UINT32 at=0,block=0;const UINT32 counts[]{1,7,8,2,5};
            while(at<4096)
            {
                const bool silent=at>=3072;
                const UINT32 count=std::min({counts[block++%5],4096-at,silent?4096-at:3072-at});
                c.reset();c.inputData.u32ValidFrameCount=count;
                c.inputData.u32BufferFlags=silent?BUFFER_SILENT:BUFFER_VALID;
                if(silent)c.inputData.pBuffer=0;
                for(UINT32 n=0;n<count;++n)for(UINT32 ch=0;ch<2;++ch)
                    c.source[n*2+ch]=float((ch?-.014:.02)*std::sin(.27*(at+n))
                        +.006*std::cos(.73*(at+n))+(at+n==0?.04:0));
                const auto csr=_mm_getcsr();tone.rt->APOProcess(1,c.inProps,1,c.outProps);
                valid&=_mm_getcsr()==csr&&c.outputData.u32ValidFrameCount==count
                    &&(c.outputData.u32BufferFlags==BUFFER_VALID||c.outputData.u32BufferFlags==BUFFER_SILENT);
                for(UINT32 n=0;n<count;++n)for(UINT32 ch=0;ch<2;++ch)
                {
                    const double input=silent?0:c.source[n*2+ch];
                    const double expected=raw?input:oracle[ch].tick(input);
                    // BUFFER_SILENT declares zero samples without requiring
                    // the host-owned destination storage to be written.
                    const double actual=c.outputData.u32BufferFlags==BUFFER_SILENT?0:c.destination[n*2+ch];
                    valid&=std::isfinite(actual)&&std::isfinite(expected);
                    error=std::max(error,std::abs(actual-expected)/std::max(1.,std::abs(expected)));
                    if(raw)valid&=actual==input;
                    if(raw&&silent)valid&=c.outputData.u32BufferFlags==BUFFER_SILENT&&c.destination[n*2+ch]==13.f;
                }
                at+=count;
            }
            Com<IAudioSystemEffects2> effects;LPGUID ids=nullptr;UINT count=99;
            valid&=tone.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p))==S_OK;
            if(effects.p)
            {
                valid&=effects->GetEffectsList(&ids,&count,nullptr)==S_OK;
                valid&=(raw||evidence.neutral)?count==0:count==1&&ids&&ids[0]==eqEffect;
                CoTaskMemFree(ids);
            }
            tone.config->UnlockForProcess();
        }
        const bool passed=valid&&error<2e-7;
        check(raw?"optional file profile RAW remains exactly neutral":"optional file profile DEFAULT matches independent five-band DF1",passed);
        if(raw)evidence.rawVerified&=passed;
        else
        {
            check("optional profile producer changes do not alter captured initialization",changed&&passed);
            evidence.defaultVerified&=passed;evidence.immutableVerified&=changed&&passed;
        }
    }
}

void checkCrossfeedFile(IClassFactory* factory,const std::vector<BYTE>& bytes,const aura::CrossfeedSettings& settings,Check& check,ProfileEvidence& evidence)
{
    evidence.defaultVerified=true;evidence.rawVerified=true;evidence.immutableVerified=true;
    for(UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u})for(bool raw:{false,true})
    {
        Com<IPropertyStore> store;const bool produced=PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK;
        Instance instance;bool valid=produced&&instance.create(factory);
        if(!valid){check("file crossfeed producer and instance",false);evidence.defaultVerified=evidence.rawVerified=false;continue;}
        PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());value.blob.pBlobData=const_cast<BYTE*>(bytes.data());
        valid=store->SetValue(crossfeedProperty,value)==S_OK;
        APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=store.p;
        init.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        valid&=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        value.vt=VT_EMPTY;valid&=store->SetValue(crossfeedProperty,value)==S_OK;store.p->Release();store.p=nullptr;
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        CrossfeedOracle oracle(rate,settings.feed,settings.cutoffHz,settings.delayMs,settings.trimDb);double error=0;
        if(valid)for(UINT32 offset=0;offset<512;offset+=8)
        {
            c.reset();for(UINT32 n=0;n<8;++n){c.source[n*2]=float(.15*std::sin(.21*(offset+n))+(offset+n==0?.1:0));c.source[n*2+1]=float(-.05*std::cos(.31*(offset+n)));}
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);valid&=c.outputData.u32BufferFlags==BUFFER_VALID&&c.outputData.u32ValidFrameCount==8;
            for(UINT32 n=0;n<8;++n)
            {
                const auto expected=raw?std::array<double,2>{c.source[n*2],c.source[n*2+1]}:oracle.tick(c.source[n*2],c.source[n*2+1]);
                for(size_t ch=0;ch<2;++ch)error=std::max(error,std::abs(c.destination[n*2+ch]-expected[ch]));
            }
        }
        const bool passed=valid&&error<2e-7;
        check(raw?"actual file XFD1 RAW is neutral":"actual file XFD1 DEFAULT matches independent recurrence",passed);
        if(raw)evidence.rawVerified&=passed;else evidence.defaultVerified&=passed;
        evidence.immutableVerified&=passed;instance.config->UnlockForProcess();
    }
}
void checkStereoFieldFile(IClassFactory* factory,const std::vector<BYTE>& bytes,
                          const aura::StereoFieldSettings& settings,Check& check,ProfileEvidence& evidence)
{
    evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=true;
    const bool neutral=settings.widthPercent==100&&settings.gainDb==0&&!settings.swapChannels;
    const bool pureSwap=settings.widthPercent==100&&settings.gainDb==0&&settings.swapChannels;
    for(UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u})for(bool raw:{false,true})
    {
        Com<IPropertyStore> store;Instance instance;
        bool valid=PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK&&instance.create(factory);
        if(!valid){check("stereo profile producer and instance",false);evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=false;continue;}
        PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());value.blob.pBlobData=const_cast<BYTE*>(bytes.data());
        valid=store->SetValue(stereoFieldProperty,value)==S_OK;
        APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=store.p;
        init.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        valid&=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        // Replace with a different valid state, then release the producer entirely.
        auto replacement=stereoFieldPayload(settings.widthPercent==0?200.f:0.f,settings.gainDb==-12?0.f:-12.f);
        value.blob.pBlobData=replacement.data();valid&=store->SetValue(stereoFieldProperty,value)==S_OK;
        store.p->Release();store.p=nullptr;
        if(pureSwap)
        {
            Com<MediaType> mono;mono.p=new MediaType(1,rate);
            valid&=instance.apo->IsInputFormatSupported(nullptr,mono.p,nullptr)==(raw?S_OK:APOERR_FORMAT_NOT_SUPPORTED);
            Com<IAudioSystemEffects2> effects;
            GUID* ids=nullptr;UINT count=0;
            valid&=instance.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p))==S_OK
                && effects->GetEffectsList(&ids,&count,nullptr)==S_OK
                && (raw?count==0:count==1&&ids&&ids[0]==stereoFieldEffect);
            CoTaskMemFree(ids);
        }
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==0;
        double error=0;bool exact=true;
        if(valid)for(UINT32 offset=0;offset<256;offset+=8)
        {
            c.reset();for(UINT32 n=0;n<8;++n){c.source[n*2]=float(.15*std::sin(.21*(offset+n))+(offset+n==0?.1:0));c.source[n*2+1]=float(-.05*std::cos(.31*(offset+n)));}
            c.source[2]=-0.f;
            if(pureSwap)c.source[5]=std::numeric_limits<float>::denorm_min();
            const auto csr=_mm_getcsr();instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=c.outputData.u32BufferFlags==BUFFER_VALID&&c.outputData.u32ValidFrameCount==8&&_mm_getcsr()==csr;
            for(UINT32 n=0;n<8;++n)
            {
                const auto expected=raw||neutral?std::array<double,2>{c.source[n*2],c.source[n*2+1]}:stereoFieldOracle(c.source[n*2],c.source[n*2+1],settings);
                for(size_t ch=0;ch<2;++ch)
                {
                    error=std::max(error,std::abs(c.destination[n*2+ch]-expected[ch]));
                    const auto sourceChannel=pureSwap&&!raw?1-ch:ch;
                    exact&=std::bit_cast<uint32_t>(c.destination[n*2+ch])==std::bit_cast<uint32_t>(c.source[n*2+sourceChannel]);
                }
            }
        }
        const bool passed=valid&&error<2e-7&&(!(raw||neutral||pureSwap)||exact);
        check(raw?"stereo profile RAW is bit exact neutral":"stereo profile DEFAULT matches independent normalized M/S and channel order at zero latency",passed);
        if(raw)evidence.rawVerified&=passed;else evidence.defaultVerified&=passed;
        evidence.immutableVerified&=passed;
        instance.config->UnlockForProcess();
    }
}
void checkStereoField(IClassFactory* factory,Check& check)
{
    for(float width:{0.f,50.f,100.f,150.f,200.f})for(float gainDb:{0.f,-12.f})
    {
        auto bytes=stereoFieldPayload(width,gainDb);ProfileEvidence evidence;
        checkStereoFieldFile(factory,bytes,{width,gainDb},check,evidence);
    }
    for(const aura::StereoFieldSettings swapped : {aura::StereoFieldSettings{100,0,true}, {150,-3,true}})
    {
        ProfileEvidence evidence;
        checkStereoFieldFile(factory,stereoFieldPayload(swapped.widthPercent,swapped.gainDb,true),swapped,check,evidence);
    }
    // Matrix follows scalar, EQ and delayed crossfeed, including IIR silence tails.
    for(UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u})
    {
        Com<Properties> producer;producer.p=new Properties;
        producer->eqType=producer->crossfeedType=producer->stereoFieldType=VT_BLOB;
        producer->eqState=eqPayload();producer->crossfeedState=crossfeedPayload();producer->stereoFieldState=stereoFieldPayload();
        Instance instance;instance.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&producer->reads==6;
        producer->stereoFieldState=stereoFieldPayload(0,-12);producer->stereoFieldError=E_ACCESSDENIED;
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        bool startupSilent = valid;
        for (const UINT32 count : {3u, 8u, 5u})
        {
            c.reset();
            std::fill(c.destination.begin(), c.destination.end(), 13.f);
            c.inputData.u32ValidFrameCount = count;
            c.inputData.u32BufferFlags = BUFFER_SILENT;
            c.inputData.pBuffer = 0;
            const auto csr = _mm_getcsr();
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            startupSilent &= c.outputData.u32ValidFrameCount == count && c.outputData.u32BufferFlags == BUFFER_SILENT
                && _mm_getcsr() == csr && std::all_of(c.destination.begin(), c.destination.begin() + count * 2,
                    [](float sample) { return sample == 0.f; });
        }
        check("combined APO startup silence produces zeros without reading source storage", startupSilent);
        BellOracle bell[2]{BellOracle(rate),BellOracle(rate)};CrossfeedOracle cross(rate);double error=0;bool tail=false;
        const UINT32 counts[]{1,7,2,8,5};UINT32 offset=0,block=0;
        while(valid&&offset<512)
        {
            const bool silent=offset>=64;const UINT32 count=std::min({counts[block++%5],512-offset,silent?512-offset:64-offset});
            c.reset();c.inputData.u32ValidFrameCount=count;c.inputData.u32BufferFlags=silent?BUFFER_SILENT:BUFFER_VALID;
            if(silent)c.inputData.pBuffer=0;
            const auto csr=_mm_getcsr();instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=c.outputData.u32ValidFrameCount==count&&_mm_getcsr()==csr;
            for(UINT32 n=0;n<count;++n)
            {
                const auto crossed=cross.tick(float(bell[0].tick(silent?0:double(c.source[n*2])*.25)),float(bell[1].tick(silent?0:double(c.source[n*2+1])*.25)));
                const auto expected=stereoFieldOracle(float(crossed[0]),float(crossed[1]),{150,-3});
                for(size_t ch=0;ch<2;++ch){error=std::max(error,std::abs(c.destination[n*2+ch]-expected[ch]));tail|=silent&&std::abs(c.destination[n*2+ch])>1e-8;}
            }
            offset+=count;
        }
        check("actual APO scalar EQ crossfeed then stereo field matches independent recurrences and silent tails",valid&&tail&&error<2e-7&&producer->reads==6);
        check("stereo field Reset clears upstream histories",instance.apo->Reset()==S_OK);
        c.reset();c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=0;instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        check("stereo field after Reset emits silent without reading storage",c.outputData.u32BufferFlags==BUFFER_SILENT);
        instance.config->UnlockForProcess();
        c.output.pBuffer=c.input.pBuffer;c.reset();valid=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        BellOracle fresh[2]{BellOracle(rate),BellOracle(rate)};CrossfeedOracle freshCross(rate);const auto original=c.source;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);error=0;
        for(UINT32 n=0;n<8;++n){const auto x=freshCross.tick(float(fresh[0].tick(double(original[n*2])*.25)),float(fresh[1].tick(double(original[n*2+1])*.25)));const auto y=stereoFieldOracle(float(x[0]),float(x[1]),{150,-3});for(size_t ch=0;ch<2;++ch)error=std::max(error,std::abs(c.source[n*2+ch]-y[ch]));}
        check("stereo field in-place relock uses fresh histories and captures both channels",valid&&error<2e-7);
        c.reset();c.source[0]=std::numeric_limits<float>::quiet_NaN();c.source[1]=std::numeric_limits<float>::infinity();instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        check("stereo field chain sanitizes nonfinite input and remains finite",std::all_of(c.source.begin(),c.source.begin()+16,[](float v){return std::isfinite(v);}));
        instance.config->UnlockForProcess();
    }
    for(bool legacy:{false,true})for(float width:{100.f,150.f})
    {
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;producer->stereoFieldType=VT_BLOB;producer->stereoFieldState=stereoFieldPayload(width,-6);
        Instance instance;instance.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        APOInitSystemEffects v1{};v1.APOInit={sizeof(v1),classId};v1.pAPOSystemEffectsProperties=producer.p;
        check("v1/v2 captures exact STF1",(legacy?instance.apo->Initialize(sizeof(v1),reinterpret_cast<BYTE*>(&v1)):instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init)))==S_OK);
        Com<MediaType> mono;mono.p=new MediaType(1);Connections c(mono.p);IAudioMediaType* accepted=nullptr;
        const auto supported=instance.apo->IsInputFormatSupported(nullptr,mono.p,&accepted);if(accepted)accepted->Release();
        const auto outputSupported=instance.apo->IsOutputFormatSupported(nullptr,mono.p,nullptr);
        const auto locked=instance.config->LockForProcess(1,c.ins,1,c.outs);
        if(width!=100)check("nonunity stereo field width rejects mono input output negotiation and Lock",FAILED(supported)&&FAILED(outputSupported)&&FAILED(locked));
        else
        {
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);double error=0;for(UINT32 n=0;n<8;++n)error=std::max(error,std::abs(c.destination[n]-double(c.source[n])*std::pow(10.,-6./20.)));
            check("mono unity-width stereo field trim uses same production matrix",supported==S_OK&&outputSupported==S_OK&&locked==S_OK&&error<2e-7);instance.config->UnlockForProcess();
        }
        Com<IAudioSystemEffects3> effects;instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));AUDIO_SYSTEMEFFECT* ids=nullptr;UINT count=0;
        check("stereo field discovery fixed ON and nonsettable",effects->GetControllableSystemEffectsList(&ids,&count,nullptr)==S_OK&&count==1&&ids&&ids[0].id==stereoFieldEffect&&!ids[0].canSetState&&ids[0].state==AUDIO_SYSTEMEFFECT_STATE_ON
            &&effects->SetAudioSystemEffectState(stereoFieldEffect,AUDIO_SYSTEMEFFECT_STATE_ON)==S_OK&&effects->SetAudioSystemEffectState(stereoFieldEffect,AUDIO_SYSTEMEFFECT_STATE_OFF)==E_NOTIMPL);CoTaskMemFree(ids);
    }
    for(bool active:{false,true})
    {
        // Desktop scopes no-denormals over active DSP. Neutral/RAW must retain
        // finite float bits; active field only must restore the host CSR too.
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;
        producer->stereoFieldType=VT_BLOB;producer->stereoFieldState=stereoFieldPayload(active?150.f:100.f,0);
        Instance instance;instance.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        Com<MediaType> stereo;stereo.p=new MediaType;Connections c(stereo.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        const auto saved=_mm_getcsr();_mm_setcsr(saved&~0x8040u);const auto hostCsr=_mm_getcsr();
        c.source[0]=std::bit_cast<float>(uint32_t(1));c.source[1]=std::bit_cast<float>(uint32_t(0x80000001));
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        valid&=_mm_getcsr()==hostCsr&&(active?c.destination[0]==0&&c.destination[1]==0:
            std::bit_cast<uint32_t>(c.destination[0])==1&&std::bit_cast<uint32_t>(c.destination[1])==0x80000001);
        _mm_setcsr(saved);
        check("active stereo field only uses desktop no-denormals scope while neutral float bits and host CSR survive",valid);
        instance.config->UnlockForProcess();
    }
    for(bool active:{false,true})
    {
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;
        producer->stereoFieldType=VT_BLOB;producer->stereoFieldState=stereoFieldPayload(active?150.f:100.f,0);
        Instance instance;instance.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        Com<MediaType> lowRate;lowRate.p=new MediaType(2,8000);Connections c(lowRate.p);
        const auto supported=instance.apo->IsInputFormatSupported(nullptr,lowRate.p,nullptr);
        const auto locked=instance.config->LockForProcess(1,c.ins,1,c.outs);
        check("active STF rates agree between negotiation and Lock while neutral preserves prior 8k contract",valid&&(active?
            supported==APOERR_FORMAT_NOT_SUPPORTED&&locked==APOERR_INVALID_CONNECTION_FORMAT:supported==S_OK&&locked==S_OK));
        if(!active)instance.config->UnlockForProcess();
    }
    for(unsigned layer=0;layer<4;++layer)
    {
        CapxStores stores;CapxEndpoint endpoint(stores);CapxCollection collection(endpoint);
        if(layer<3){stores.defaults->stereoFieldType=VT_BLOB;stores.defaults->stereoFieldState=stereoFieldPayload(150,0,true);}
        if(layer<2){stores.user->stereoFieldType=VT_BLOB;stores.user->stereoFieldState=stereoFieldPayload(50,-3);}
        if(layer==0){stores.transient->stereoFieldType=VT_BLOB;stores.transient->stereoFieldState=stereoFieldPayload(200,-6);}
        Instance instance;instance.create(factory);APOInitSystemEffects3 init{};init.APOInit={sizeof(init),classId};init.pDeviceCollection=&collection;
        bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.released();const auto reads=stores.reads();
        stores.transient->stereoFieldError=E_ACCESSDENIED;Com<MediaType> stereo;stereo.p=new MediaType;Connections c(stereo.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        const aura::StereoFieldSettings settings=layer==0?aura::StereoFieldSettings{200,-6}:layer==1?aura::StereoFieldSettings{50,-3}:layer==2?aura::StereoFieldSettings{150,0,true}:aura::StereoFieldSettings{};
        double error=0;for(UINT32 n=0;n<8;++n){const auto y=stereoFieldOracle(c.source[n*2],c.source[n*2+1],settings);for(size_t ch=0;ch<2;++ch)error=std::max(error,std::abs(c.destination[n*2+ch]-y[ch]));}
        check("Stereo Field CAPX precedence includes an STF2 Default without RT reads",valid&&error<2e-7&&reads==stores.reads());instance.config->UnlockForProcess();
    }
    for(unsigned invalid=0;invalid<12;++invalid)
    {
        Com<Properties> producer;producer.p=new Properties;producer->stereoFieldType=VT_BLOB;producer->stereoFieldState=stereoFieldPayload();
        if(invalid==0)producer->stereoFieldType=VT_R4;
        if(invalid==1)producer->stereoFieldState.clear();
        if(invalid==2)producer->stereoFieldState.pop_back();
        if(invalid==3)producer->stereoFieldState.push_back(0);
        if(invalid==4)producer->stereoFieldState[0]='?';
        if(invalid==5)producer->stereoFieldState=stereoFieldPayload(std::numeric_limits<float>::quiet_NaN(),0);
        if(invalid==6)producer->stereoFieldState=stereoFieldPayload(100,std::numeric_limits<float>::quiet_NaN());
        if(invalid==7)producer->stereoFieldState=stereoFieldPayload(-1,0);
        if(invalid==8)producer->stereoFieldState=stereoFieldPayload(201,0);
        if(invalid==9)producer->stereoFieldState=stereoFieldPayload(100,-13);
        if(invalid==10)producer->stereoFieldState=stereoFieldPayload(100,1);
        if(invalid==11)producer->stereoFieldError=E_ACCESSDENIED;
        Instance retry;retry.create(factory);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        check("invalid STF1 fails atomically with exact error",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==(invalid==11?E_ACCESSDENIED:E_INVALIDARG));
        Instance raw;raw.create(factory);init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_RAW;const auto reads=producer->reads;
        check("RAW skips invalid STF1 property producer entirely",raw.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&producer->reads==reads);
        producer->stereoFieldType=VT_BLOB;producer->stereoFieldState=stereoFieldPayload();producer->stereoFieldError=S_OK;init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        check("corrected STF1 retries same instance successfully",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK);
    }
}
std::vector<BYTE> alignmentPayload(aura::ChannelAlignmentSettings settings={-6,-3,1,20,true,false})
{
    // Independent CHN1 producer, also usable for deliberately invalid controls.
    std::vector<BYTE> bytes(32);bytes[0]='C';bytes[1]='H';bytes[2]='N';bytes[3]='1';
    const std::array<float,4> fields{settings.leftGainDb,settings.rightGainDb,settings.leftDelayMs,settings.rightDelayMs};
    for(size_t i=0;i<fields.size();++i)
    {
        const auto bits=std::bit_cast<UINT32>(fields[i]);
        for(unsigned n=0;n<4;++n)bytes[4+4*i+n]=static_cast<BYTE>(bits>>(8*n));
    }
    bytes[20]=BYTE(settings.leftInvert);bytes[21]=BYTE(settings.rightInvert);return bytes;
}
UINT32 alignmentTap(float ms,UINT32 rate)
{
    return static_cast<UINT32>(std::floor(double(ms)*rate/1000.+.5));
}
HNSTIME alignmentLatency(const aura::ChannelAlignmentSettings& settings,UINT32 rate,bool limiter=false)
{
    const UINT32 frames=std::max(alignmentTap(settings.leftDelayMs,rate),alignmentTap(settings.rightDelayMs,rate))
        +(limiter?(rate*3u+999u)/1000u:0u);
    return static_cast<HNSTIME>((std::uint64_t(frames)*10000000u+rate-1u)/rate);
}
HNSTIME alignmentMaximumLatency(const aura::ChannelAlignmentSettings& settings,bool limiter=false)
{
    HNSTIME result=0;
    for(const auto rate:aura::internalProcessingSampleRates)result=std::max(result,alignmentLatency(settings,rate,limiter));
    return result;
}
struct AlignmentOracle
{
    // Direct indexing into the complete preceding stream, no production ring/tick.
    aura::ChannelAlignmentSettings settings;UINT32 rate;
    std::vector<std::array<float,2>> history;
    AlignmentOracle(aura::ChannelAlignmentSettings s,UINT32 r):settings(s),rate(r){}
    std::array<float,2> tick(float left,float right)
    {
        history.push_back({left,right});std::array<float,2> result{};
        const std::array<UINT32,2> taps{alignmentTap(settings.leftDelayMs,rate),alignmentTap(settings.rightDelayMs,rate)};
        const std::array<float,2> gains{settings.leftGainDb,settings.rightGainDb};
        const std::array<bool,2> inverted{settings.leftInvert,settings.rightInvert};
        for(size_t ch=0;ch<2;++ch)
            if(history.size()>taps[ch])
            {
                const float x=history[history.size()-1-taps[ch]][ch];
                result[ch]=static_cast<float>(double(x)*std::pow(10.,double(gains[ch])/20.)*(inverted[ch]?-1.:1.));
            }
        return result;
    }
};
std::vector<BYTE> limiterPayload(float ceiling=-1,float release=100)
{
    // Construct the wire payload independently, including intentionally invalid fields.
    std::vector<BYTE> bytes(12);bytes[0]='L';bytes[1]='M';bytes[2]='P';bytes[3]='1';
    const std::array<float,2> fields{ceiling,release};
    for(size_t i=0;i<fields.size();++i)
    {
        const auto bits=std::bit_cast<std::uint32_t>(fields[i]);
        for(unsigned j=0;j<4;++j)bytes[4+4*i+j]=static_cast<BYTE>(bits>>(8*j));
    }
    return bytes;
}
void checkPeakLimiterFile(IClassFactory* factory,const std::vector<BYTE>& bytes,
                         const aura::PeakLimiterSettings& settings,Check& check,ProfileEvidence& evidence)
{
    evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=true;
    for(const auto rate:aura::audioSampleRates)for(bool raw:{false,true})
    {
        Com<IPropertyStore> store;Instance instance;
        bool valid=PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK&&instance.create(factory);
        if(!valid){check("file LMP1 producer and instance",false);evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=false;continue;}
        PROPVARIANT value{};value.vt=VT_BLOB;value.blob.cbSize=static_cast<ULONG>(bytes.size());value.blob.pBlobData=const_cast<BYTE*>(bytes.data());
        valid=store->SetValue(limiterProperty,value)==S_OK;
        APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=store.p;
        init.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        valid&=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK;
        HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:30159);
        auto replacement=limiterPayload(settings.ceilingDb==-12?0.f:-12.f,settings.releaseMs==10?1000.f:10.f);
        value.blob.pBlobData=replacement.data();valid&=store->SetValue(limiterProperty,value)==S_OK;
        store.p->Release();store.p=nullptr;
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        const auto delay=(rate*3u+999u)/1000u;
        const auto actual=static_cast<HNSTIME>((std::uint64_t(delay)*10000000u+rate-1u)/rate);
        valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:actual);
        aura::PeakLimiterKernel expected;valid&=expected.prepare(settings,rate);
        const float ceiling=static_cast<float>(std::pow(10.,double(settings.ceilingDb)/20.));
        bool exact=true,tail=false,nonzero=false;double error=0;
        if(valid)for(UINT32 offset=0;offset<delay+256;offset+=8)
        {
            c.reset();const bool silent=offset>=delay+64;
            if(silent){c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);}
            else for(UINT32 n=0;n<8;++n){c.source[n*2]=float(4*std::sin(.21*(offset+n))+(offset+n==0?4:0));c.source[n*2+1]=float(-2*std::cos(.31*(offset+n)));}
            const auto csr=_mm_getcsr();instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=c.outputData.u32ValidFrameCount==8&&_mm_getcsr()==csr;bool blockNonzero=false;
            for(UINT32 n=0;n<8;++n)
            {
                float left=silent?0:c.source[n*2],right=silent?0:c.source[n*2+1];
                if(!raw)expected.process(&left,&right,1);
                const std::array<float,2> output{left,right};
                for(size_t ch=0;ch<2;++ch)
                {
                    const float x=c.destination[n*2+ch];
                    if(!raw||!silent)error=std::max(error,std::abs(double(x)-output[ch]));
                    if(raw&&!silent)exact&=std::bit_cast<std::uint32_t>(x)==std::bit_cast<std::uint32_t>(output[ch]);
                    if(!raw){valid&=std::isfinite(x)&&std::abs(x)<=ceiling;nonzero|=x!=0;blockNonzero|=x!=0;tail|=silent&&x!=0;}
                }
            }
            valid&=c.outputData.u32BufferFlags==(silent&&(!blockNonzero||raw)?BUFFER_SILENT:BUFFER_VALID);
        }
        valid&=instance.config->UnlockForProcess()==S_OK&&instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:actual);
        Com<IAudioSystemEffects3> effects;valid&=instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p))==S_OK;
        AUDIO_SYSTEMEFFECT* ids=nullptr;UINT count=0;
        valid&=effects->GetControllableSystemEffectsList(&ids,&count,nullptr)==S_OK&&count==UINT(!raw)&&
            (raw?!ids:ids&&ids[0].id==limiterEffect&&!ids[0].canSetState&&ids[0].state==AUDIO_SYSTEMEFFECT_STATE_ON);CoTaskMemFree(ids);
        const bool passed=valid&&error<2e-7&&(raw?exact:tail&&nonzero);
        check(raw?"actual file LMP1 RAW is bit exact neutral at six rates":"actual file LMP1 DEFAULT matches shared kernel ceiling delay tail immutable settings at six rates",passed);
        if(raw)evidence.rawVerified&=passed;else evidence.defaultVerified&=passed;
        evidence.immutableVerified&=passed;
    }
}
void checkPeakLimiter(IClassFactory* factory,Check& check)
{
    auto initialize=[](Instance& instance,Properties* properties,bool legacy=false,bool raw=false,bool discovery=false)
    {
        APOInitSystemEffects v1{};v1.APOInit={sizeof(v1),classId};v1.pAPOSystemEffectsProperties=properties;
        APOInitSystemEffects2 v2{};v2.APOInit={sizeof(v2),classId};v2.pAPOSystemEffectsProperties=properties;
        v2.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        v2.InitializeForDiscoveryOnly=discovery;
        return legacy?instance.apo->Initialize(sizeof(v1),reinterpret_cast<BYTE*>(&v1)):
            instance.apo->Initialize(sizeof(v2),reinterpret_cast<BYTE*>(&v2));
    };
    for(unsigned invalid=0;invalid<13;++invalid)
    {
        Com<Properties> producer;producer.p=new Properties;producer->limiterType=VT_BLOB;producer->limiterState=limiterPayload();
        if(invalid==0)producer->limiterType=VT_R4;
        if(invalid==1)producer->limiterState.clear();
        if(invalid==2)producer->limiterState.pop_back();
        if(invalid==3)producer->limiterState.push_back(0);
        if(invalid==4)producer->limiterState[3]='2';
        if(invalid==5)producer->limiterState=limiterPayload(std::numeric_limits<float>::quiet_NaN());
        if(invalid==6)producer->limiterState=limiterPayload(-1,std::numeric_limits<float>::infinity());
        if(invalid==7)producer->limiterState=limiterPayload(-12.01f);
        if(invalid==8)producer->limiterState=limiterPayload(.01f);
        if(invalid==9)producer->limiterState=limiterPayload(-1,9.99f);
        if(invalid==10)producer->limiterState=limiterPayload(-1,1000.01f);
        if(invalid==11)producer->limiterError=E_ACCESSDENIED;
        if(invalid==12)producer->limiterType=VT_UI4;
        Instance retry;retry.create(factory);const bool legacy=invalid%2==0;
        check("invalid LMP1 v1/v2 rejects atomically with exact error",initialize(retry,producer.p,legacy)==(invalid==11?E_ACCESSDENIED:E_INVALIDARG));
        Com<IAudioSystemEffects2> failedEffects;retry.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&failedEffects.p));
        LPGUID ids=nullptr;UINT count=99;
        check("failed limiter initialization publishes no partial preceding gain or effects",failedEffects->GetEffectsList(&ids,&count,nullptr)==APOERR_NOT_INITIALIZED&&!ids&&count==0);
        Instance raw;raw.create(factory);const auto reads=producer->reads;
        bool neutral=initialize(raw,producer.p,false,true)==S_OK&&producer->reads==reads;
        Com<MediaType> low;low.p=new MediaType(2,8000);Connections c(low.p);
        neutral&=raw.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;raw.rt->APOProcess(1,c.inProps,1,c.outProps);
        HNSTIME latency=-1;neutral&=std::equal(c.source.begin(),c.source.begin()+16,c.destination.begin())
            &&raw.apo->GetLatency(&latency)==S_OK&&latency==0;raw.config->UnlockForProcess();
        check("RAW ignores invalid limiter without reads and preserves neutral low-rate DSP",neutral);
        producer->limiterState=limiterPayload();producer->limiterType=VT_BLOB;producer->limiterError=S_OK;
        check("corrected LMP1 retries same v1/v2 instance",initialize(retry,producer.p,legacy)==S_OK);
    }
    for(const auto rate:{44100u,48000u,384000u})for(const auto channels:{1u,2u})
    {
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;
        producer->limiterType=VT_BLOB;producer->limiterState=limiterPayload(-6,10);
        Instance instance;instance.create(factory);bool valid=initialize(instance,producer.p,channels==1)==S_OK&&producer->reads==6;
        HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==30159;
        Com<MediaType> format;format.p=new MediaType(channels,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        const auto delay=(rate*3+999)/1000;
        const auto actualLatency=static_cast<HNSTIME>((std::uint64_t(delay)*10000000u+rate-1u)/rate);
        valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==actualLatency
            &&instance.rt->CalcInputFrames(7)==7&&instance.rt->CalcOutputFrames(7)==7;
        producer->limiterState.clear();producer->limiterError=E_ACCESSDENIED;const auto reads=producer->reads;
        const auto saved=_mm_getcsr();_mm_setcsr(saved&~0x8040u);const auto csr=_mm_getcsr();
        bool sawImpulse=false,sawTail=false,sawDrained=false;
        for(UINT32 offset=0;offset<delay+24;)
        {
            const auto n=std::min(8u,delay+24-offset);c.reset();c.source.fill(0);
            c.inputData.u32ValidFrameCount=n;
            if(!offset){c.source[0]=.125f;if(channels==2)c.source[1]=-.0625f;}
            else{c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);}
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=c.outputData.u32ValidFrameCount==n&&_mm_getcsr()==csr;
            bool blockNonzero=false;
            for(UINT32 f=0;f<n;++f)for(UINT32 ch=0;ch<channels;++ch)
            {
                const float expected=offset+f==delay?(ch==0?.125f:-.0625f):0.f;
                valid&=c.destination[f*channels+ch]==expected;
                blockNonzero|=expected!=0;sawImpulse|=expected!=0;
            }
            if(offset)
            {
                valid&=c.outputData.u32BufferFlags==(blockNonzero?BUFFER_VALID:BUFFER_SILENT);
                sawTail|=blockNonzero;sawDrained|=offset>delay&&!blockNonzero;
            }
            offset+=n;
        }
        check("mono/stereo DLL impulse delay exact with silent unaddressable input tail flags and negotiated latency",valid&&sawImpulse&&sawTail&&sawDrained&&producer->reads==reads);
        bool subnormal=instance.apo->Reset()==S_OK;
        for(UINT32 offset=0;offset<delay+8;offset+=8)
        {
            c.reset();c.source.fill(0);
            if(!offset){c.source[0]=std::bit_cast<float>(std::uint32_t(1));if(channels==2)c.source[1]=std::bit_cast<float>(std::uint32_t(0x80000001));}
            else{c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=0;}
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);subnormal&=_mm_getcsr()==csr;
            for(UINT32 f=0;f<8;++f)for(UINT32 ch=0;ch<channels;++ch)
                subnormal&=std::bit_cast<std::uint32_t>(c.destination[f*channels+ch])==
                    (offset+f==delay?(ch==0?std::uint32_t(1):std::uint32_t(0x80000001)):std::uint32_t(0));
        }
        check("limiter-only below-ceiling delayed subnormal bits survive with host FTZ DAZ disabled",subnormal);
        // Compare complete streams after Reset and relock, with independently checked
        // sample ceiling and linked channel ratio. Buffers alternate burst polarities.
        std::vector<float> separate;bool ceilingHeld=true,linked=true,nonzero=false;
        for(bool inplace:{false,true})
        {
            if(inplace)
            {
                valid&=instance.config->UnlockForProcess()==S_OK;
                valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==actualLatency;
                c.output.pBuffer=c.input.pBuffer;valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
            }
            else valid&=instance.apo->Reset()==S_OK;
            for(UINT32 offset=0;offset<delay+128;offset+=8)
            {
                c.reset();for(UINT32 f=0;f<8;++f)
                {
                    const float left=((offset+f)%13<5?4.f:.25f)*((offset+f)%2?-1.f:1.f);
                    c.source[f*channels]=left;if(channels==2)c.source[f*channels+1]=left*-.25f;
                }
                instance.rt->APOProcess(1,c.inProps,1,c.outProps);
                const auto* output=inplace?c.source.data():c.destination.data();
                valid&=c.outputData.u32BufferFlags==BUFFER_VALID&&c.outputData.u32ValidFrameCount==8&&_mm_getcsr()==csr;
                const float ceiling=static_cast<float>(std::pow(10.,-6./20.));
                for(UINT32 f=0;f<8;++f)
                {
                    nonzero|=output[f*channels]!=0;
                    if(channels==2)linked&=output[f*channels+1]==output[f*channels]*-.25f;
                    for(UINT32 ch=0;ch<channels;++ch)
                    {
                        const float value=output[f*channels+ch];ceilingHeld&=std::isfinite(value)&&std::abs(value)<=ceiling;
                        if(inplace)valid&=value==separate[(offset+f)*channels+ch];else separate.push_back(value);
                    }
                }
            }
        }
        check("actual mono/stereo limiter ceiling stereo linkage in-place equivalence fresh relock and CSR",valid&&ceilingHeld&&linked&&nonzero&&producer->reads==reads);
        valid=instance.apo->Reset()==S_OK;c.reset();c.inputData.pBuffer=0;c.inputData.u32BufferFlags=BUFFER_SILENT;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        check("limiter Reset clears delay without retaining stale silent tail",valid&&c.outputData.u32BufferFlags==BUFFER_SILENT&&std::all_of(c.source.begin(),c.source.begin()+8*channels,[](float x){return x==0;}));
        _mm_setcsr(saved);instance.config->UnlockForProcess();
        Com<IAudioSystemEffects3> effects;instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p));
        LPGUID ids=nullptr;UINT count=0;AUDIO_SYSTEMEFFECT* controls=nullptr;UINT controlCount=0;
        check("limiter v2/v3 identity immutable ON nonsettable after unlock",
            effects->GetEffectsList(&ids,&count,nullptr)==S_OK&&count==1&&ids&&ids[0]==limiterEffect&&
            effects->GetControllableSystemEffectsList(&controls,&controlCount,nullptr)==S_OK&&controlCount==1&&controls&&
            controls[0].id==limiterEffect&&!controls[0].canSetState&&controls[0].state==AUDIO_SYSTEMEFFECT_STATE_ON&&
            effects->SetAudioSystemEffectState(limiterEffect,AUDIO_SYSTEMEFFECT_STATE_ON)==S_OK&&
            effects->SetAudioSystemEffectState(limiterEffect,AUDIO_SYSTEMEFFECT_STATE_OFF)==E_NOTIMPL);
        CoTaskMemFree(ids);CoTaskMemFree(controls);
    }
    {
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;producer->limiterType=VT_BLOB;
        producer->limiterState=limiterPayload(0,1000);Instance instance;instance.create(factory);
        bool valid=initialize(instance,producer.p)==S_OK;
        for(const auto rate:aura::internalProcessingSampleRates)
        {
            Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
            valid&=instance.apo->IsInputFormatSupported(nullptr,format.p,nullptr)==S_OK&&
                instance.apo->IsOutputFormatSupported(nullptr,format.p,nullptr)==S_OK&&instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
            HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&
                latency==static_cast<HNSTIME>((std::uint64_t((rate*3+999)/1000)*10000000u+rate-1u)/rate);
            instance.config->UnlockForProcess();
        }
        for(const auto rate:{8000u,32000u,50000u})
        {
            Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
            valid&=instance.apo->IsInputFormatSupported(nullptr,format.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED&&
                instance.apo->IsOutputFormatSupported(nullptr,format.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED&&
                instance.config->LockForProcess(1,c.ins,1,c.outs)==APOERR_INVALID_CONNECTION_FORMAT;
        }
        check("LMP1 boundary controls supported-rate negotiation lock latency and rejected-rate agreement",valid);
        Instance discovery;discovery.create(factory);Com<MediaType> format;format.p=new MediaType;Connections c(format.p);
        check("limiter v2 discovery-only initialization cannot lock",initialize(discovery,producer.p,false,false,true)==S_OK&&discovery.config->LockForProcess(1,c.ins,1,c.outs)==APOERR_NOT_INITIALIZED);
    }
    // Verify ordering with independent upstream recurrences, then the same shared
    // limiter used by the desktop. Independent ceiling/delay checks appear above.
    for(bool aligned:{false,true})
    {
        Com<Properties> producer;producer.p=new Properties;producer->gain=.25f;
        producer->eqType=producer->crossfeedType=producer->stereoFieldType=producer->limiterType=VT_BLOB;
        producer->eqState=eqPayload();producer->crossfeedState=crossfeedPayload();
        producer->stereoFieldState=stereoFieldPayload(150,-3);producer->limiterState=limiterPayload(-6,50);
        const aura::ChannelAlignmentSettings calibration{-3,-6,.75f,1.25f,true,false};
        if(aligned){producer->alignmentType=VT_BLOB;producer->alignmentState=alignmentPayload(calibration);}
        Instance instance;instance.create(factory);bool valid=initialize(instance,producer.p)==S_OK;
        Com<MediaType> format;format.p=new MediaType;Connections c(format.p);valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        BellOracle eq[2]{BellOracle(48000),BellOracle(48000)};CrossfeedOracle cross(48000);
        AlignmentOracle alignment(calibration,48000);
        aura::PeakLimiterKernel expected;valid&=expected.prepare({-6,50},48000);bool tail=false;
        const auto reads=producer->reads;producer->limiterError=E_ACCESSDENIED;
        for(unsigned block=0;block<100;++block)
        {
            c.reset();const bool silent=block>=40;
            if(silent){c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);}
            else for(auto& x:c.source)x*=20;
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            for(UINT32 f=0;f<8;++f)
            {
                const auto x=cross.tick(float(eq[0].tick(silent?0:double(c.source[f*2])*.25)),
                    float(eq[1].tick(silent?0:double(c.source[f*2+1])*.25)));
                const auto y=stereoFieldOracle(float(x[0]),float(x[1]),{150,-3});
                float left=static_cast<float>(y[0]),right=static_cast<float>(y[1]);
                if(aligned){const auto z=alignment.tick(left,right);left=z[0];right=z[1];}
                expected.process(&left,&right,1);
                valid&=std::abs(c.destination[f*2]-left)<2e-7&&std::abs(c.destination[f*2+1]-right)<2e-7;
                tail|=silent&&(left!=0||right!=0);
            }
        }
        Com<IAudioSystemEffects2> effects;instance.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));LPGUID ids=nullptr;UINT count=0;
        check(aligned?"scalar EQ crossfeed field independent alignment then limiter and six actual effect identities":
            "scalar EQ crossfeed stereo field then limiter shared-DSP order tails and five effect identities",valid&&tail&&producer->reads==reads&&
            effects->GetEffectsList(&ids,&count,nullptr)==S_OK&&count==(aligned?6u:5u)&&ids&&ids[0]==attenuationEffect&&ids[1]==eqEffect&&ids[2]==crossfeedEffect&&ids[3]==stereoFieldEffect
            &&ids[4]==(aligned?channelAlignmentEffect:limiterEffect)&&(!aligned||ids[5]==limiterEffect));
        CoTaskMemFree(ids);instance.config->UnlockForProcess();
    }
    for(unsigned layer=0;layer<4;++layer)
    {
        CapxStores stores;CapxEndpoint endpoint(stores);CapxCollection collection(endpoint);
        if(layer<3){stores.defaults->limiterType=VT_BLOB;stores.defaults->limiterState=limiterPayload(-12);}
        if(layer<2){stores.user->limiterType=VT_BLOB;stores.user->limiterState=limiterPayload(-6);}
        if(layer==0){stores.transient->limiterType=VT_BLOB;stores.transient->limiterState=limiterPayload(-3);}
        APOInitSystemEffects3 init{};init.APOInit={sizeof(init),classId};init.pDeviceCollection=&collection;
        Instance instance;instance.create(factory);bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.released()&&endpoint.refs==1;
        const auto reads=stores.reads();stores.transient->limiterError=E_ACCESSDENIED;
        Com<MediaType> format;format.p=new MediaType;Connections c(format.p);valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        for(unsigned block=0;block<40;++block){c.reset();c.source.fill(4);instance.rt->APOProcess(1,c.inProps,1,c.outProps);valid&=c.outputData.u32BufferFlags==BUFFER_VALID;}
        const float expected=layer==3?4.f:static_cast<float>(std::pow(10.,(layer==0?-3.:layer==1?-6.:-12.)/20.));
        valid&=std::all_of(c.destination.begin(),c.destination.begin()+16,[expected](float x){return std::abs(x-expected)<2e-7;});
        HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==(layer<3?30000:0);
        check("LMP1 CAPX Volatile User Default absent precedence captured with released references and no RT reads",valid&&stores.reads()==reads);
        instance.config->UnlockForProcess();
    }
    for(bool readFailure:{false,true})
    {
        CapxStores stores;CapxEndpoint endpoint(stores);CapxCollection collection(endpoint);
        stores.defaults->limiterType=VT_BLOB;stores.defaults->limiterState=limiterPayload();
        stores.transient->limiterType=VT_BLOB;stores.transient->limiterState={'?'};
        if(readFailure)stores.transient->limiterError=E_ACCESSDENIED;
        APOInitSystemEffects3 init{};init.APOInit={sizeof(init),classId};init.pDeviceCollection=&collection;
        Instance retry;retry.create(factory);
        check("CAPX limiter higher-layer invalid or unreadable value cannot fall back and releases references",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==(readFailure?E_ACCESSDENIED:E_INVALIDARG)&&stores.released()&&endpoint.refs==1);
        stores.transient->limiterError=S_OK;stores.transient->limiterType=VT_EMPTY;
        check("CAPX limiter corrected retry adopts valid lower layer",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.released());
        Instance raw;raw.create(factory);const auto reads=stores.reads();init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_RAW;
        init.pDeviceCollection=reinterpret_cast<IMMDeviceCollection*>(UINT_PTR(1));
        check("CAPX RAW with limiter does not acquire any producer",raw.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.reads()==reads);
    }
}
void checkChannelAlignmentFile(IClassFactory* factory,const std::vector<BYTE>& bytes,
                              const aura::ChannelAlignmentSettings& settings,Check& check,ProfileEvidence& evidence)
{
    evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=true;
    const bool active=settings!=aura::ChannelAlignmentSettings{};
    for(const auto rate:aura::audioSampleRates)for(bool raw:{false,true})
    {
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;
        producer->alignmentType=VT_BLOB;producer->alignmentState=bytes;
        Instance instance;const bool created=instance.create(factory);check("CHN1 file creates actual unregistered DLL instance",created);
        if(!created){evidence.defaultVerified=evidence.rawVerified=evidence.immutableVerified=false;return;}
        APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=producer.p;
        init.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&producer->refs==1;
        HNSTIME latency=-1;valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:alignmentMaximumLatency(settings));
        Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:alignmentLatency(settings,rate));
        const auto reads=producer->reads;producer->alignmentState={'?'};producer->alignmentError=E_ACCESSDENIED;
        const UINT32 delay=raw?0:std::max(alignmentTap(settings.leftDelayMs,rate),alignmentTap(settings.rightDelayMs,rate));
        constexpr UINT32 sourceFrames=32;
        std::vector<float> first;double error=0;bool exact=true,flags=true;
        const auto source=[](UINT32 n,size_t ch){return float(int((n*17u+UINT32(ch)*13u)%41u)-20)/256.f;};
        for(unsigned mode=0;mode<4;++mode)
        {
            if(mode==2)
            {
                valid&=instance.config->UnlockForProcess()==S_OK;c.output.pBuffer=c.input.pBuffer;
                valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
            }
            valid&=instance.apo->Reset()==S_OK;
            AlignmentOracle oracle(raw?aura::ChannelAlignmentSettings{}:settings,rate);
            std::vector<float> rendered;UINT32 at=0;unsigned block=0;
            while(at<sourceFrames+delay+16)
            {
                constexpr std::array<UINT32,5> chunks{1,7,3,8,2};
                const bool silent=at>=sourceFrames;
                const auto n=std::min({mode%2?chunks[block++%chunks.size()]:8u,
                    sourceFrames+delay+16-at,silent?sourceFrames+delay+16-at:sourceFrames-at});
                c.reset();c.inputData.u32ValidFrameCount=n;
                if(silent){c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);}
                else for(UINT32 f=0;f<n;++f)for(size_t ch=0;ch<2;++ch)c.source[f*2+ch]=source(at+f,ch);
                instance.rt->APOProcess(1,c.inProps,1,c.outProps);
                valid&=c.outputData.u32ValidFrameCount==n;
                const auto* output=reinterpret_cast<const float*>(c.output.pBuffer);bool blockNonzero=false;
                for(UINT32 f=0;f<n;++f)
                {
                    const auto expected=oracle.tick(silent?0:source(at+f,0),silent?0:source(at+f,1));
                    for(size_t ch=0;ch<2;++ch)
                    {
                        const float actual=c.outputData.u32BufferFlags==BUFFER_SILENT?0:output[f*2+ch];
                        error=std::max(error,std::abs(double(actual)-expected[ch]));
                        if(raw)exact&=std::bit_cast<UINT32>(actual)==std::bit_cast<UINT32>(expected[ch]);
                        blockNonzero|=expected[ch]!=0;rendered.push_back(actual);
                    }
                }
                flags&=c.outputData.u32BufferFlags==(silent&&!blockNonzero?BUFFER_SILENT:BUFFER_VALID);
                at+=n;
            }
            if(!mode)first=rendered;else valid&=first==rendered;
            // Reset must discard delayed history, even if the previous block had input.
            c.reset();c.source.fill(.25f);instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            valid&=instance.apo->Reset()==S_OK;c.reset();c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);valid&=c.outputData.u32BufferFlags==BUFFER_SILENT;
        }
        valid&=instance.config->UnlockForProcess()==S_OK&&instance.apo->GetLatency(&latency)==S_OK&&latency==(raw?0:alignmentLatency(settings,rate));
        Com<IAudioSystemEffects3> effects;valid&=instance.apo->QueryInterface(__uuidof(IAudioSystemEffects3),reinterpret_cast<void**>(&effects.p))==S_OK;
        AUDIO_SYSTEMEFFECT* list=nullptr;UINT count=0;
        valid&=effects->GetControllableSystemEffectsList(&list,&count,nullptr)==S_OK&&count==UINT(active&&!raw)
            &&((active&&!raw)?list&&list[0].id==channelAlignmentEffect&&!list[0].canSetState&&list[0].state==AUDIO_SYSTEMEFFECT_STATE_ON:!list);
        CoTaskMemFree(list);
        if(active&&!raw)valid&=effects->SetAudioSystemEffectState(channelAlignmentEffect,AUDIO_SYSTEMEFFECT_STATE_ON)==S_OK
            &&effects->SetAudioSystemEffectState(channelAlignmentEffect,AUDIO_SYSTEMEFFECT_STATE_OFF)==E_NOTIMPL;
        const bool passed=valid&&flags&&error<2e-7&&(!raw||exact)&&producer->reads==reads;
        check(raw?"actual CHN1 file RAW stays exact neutral at six delivery rates":"actual CHN1 file independent taps gain polarity partition alias tails reset latency and immutable properties",passed);
        if(raw)evidence.rawVerified&=passed;else evidence.defaultVerified&=passed;evidence.immutableVerified&=passed;
    }
}
void checkChannelAlignment(IClassFactory* factory,Check& check)
{
    const auto initialize=[](Instance& instance,Properties* properties,bool legacy=false,bool raw=false,bool discovery=false)
    {
        APOInitSystemEffects v1{};v1.APOInit={sizeof(v1),classId};v1.pAPOSystemEffectsProperties=properties;
        APOInitSystemEffects2 v2{};v2.APOInit={sizeof(v2),classId};v2.pAPOSystemEffectsProperties=properties;
        v2.AudioProcessingMode=raw?AUDIO_SIGNALPROCESSINGMODE_RAW:AUDIO_SIGNALPROCESSINGMODE_DEFAULT;v2.InitializeForDiscoveryOnly=discovery;
        return legacy?instance.apo->Initialize(sizeof(v1),reinterpret_cast<BYTE*>(&v1)):instance.apo->Initialize(sizeof(v2),reinterpret_cast<BYTE*>(&v2));
    };
    struct AlignmentAllocationCase
    {
        const char* name;
        UINT32 rate;
        float delayMs;
        bool raw;
    };
    for (const auto& test : std::array{
             AlignmentAllocationCase{"gain-only CHN1 uses no separate delay allocation", 48000, 0, false},
             AlignmentAllocationCase{"short CHN1 locks only enough data for the selected delay", 48000, 1, false},
             AlignmentAllocationCase{"maximum CHN1 locks the full negotiated delay and releases it", 384000, 20, false},
             AlignmentAllocationCase{"RAW never reserves alignment pages when locking a CHN1 profile", 48000, 20, true}})
    {
        Com<Properties> producer;
        producer.p = new Properties;
        producer->type = VT_EMPTY;
        producer->alignmentType = VT_BLOB;
        producer->alignmentState = alignmentPayload({-6, 0, 0, test.delayMs, false, true});
        Instance instance;
        const bool initialized = instance.create(factory) && initialize(instance, producer.p, false, test.raw) == S_OK;
        Com<MediaType> format;
        format.p = new MediaType(2, test.rate);
        Connections c(format.p);
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        const auto page = static_cast<std::size_t>(system.dwPageSize);
        const auto tap = aura::ChannelAlignmentKernel::delaySamples(test.delayMs, test.rate);
        const auto bytes = tap == 0 || test.raw ? 0 : 2 * (std::size_t(tap) + 1) * sizeof(float) + sizeof(LockedAllocationHeader);
        const auto expectedPages = (bytes + page - 1) / page;
        const auto before = lockedSmallAllocations();
        bool correct = initialized;
        std::size_t observedPages = 0;
        for (int cycle = 0; initialized && cycle < 2; ++cycle)
        {
            const bool locked = instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
            correct &= locked;
            if (!locked) break;
            const auto during = lockedSmallAllocations();
            observedPages = 0;
            for (const auto& region : during)
                if (std::find(before.begin(), before.end(), region) == before.end())
                    observedPages += region.bytes / page;
            correct &= observedPages == expectedPages
                && during.size() == before.size() + (expectedPages ? 1u : 0u)
                && std::all_of(before.begin(), before.end(), [&](const auto& region)
                    { return std::find(during.begin(), during.end(), region) != during.end(); });
            c.reset();
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            correct &= c.outputData.u32ValidFrameCount == 8 && c.outputData.u32BufferFlags == BUFFER_VALID
                && instance.apo->Reset() == S_OK && lockedSmallAllocations() == during;
            correct &= instance.config->UnlockForProcess() == S_OK && lockedSmallAllocations() == before;
        }
        check(test.name, correct);
        std::cout << "CHN1 locked history pages: rate=" << test.rate << " delayMs=" << test.delayMs
                  << " raw=" << test.raw << " observed=" << observedPages << " expected=" << expectedPages << '\n';
    }
    for(unsigned invalid=0;invalid<18;++invalid)
    {
        Com<Properties> producer;producer.p=new Properties;producer->alignmentType=VT_BLOB;producer->alignmentState=alignmentPayload();
        if(invalid==0)producer->alignmentType=VT_R4;
        if(invalid==1)producer->alignmentState.clear();
        if(invalid==2)producer->alignmentState.pop_back();
        if(invalid==3)producer->alignmentState.push_back(0);
        if(invalid==4)producer->alignmentState[0]='?';
        if(invalid==5)producer->alignmentState=alignmentPayload({std::numeric_limits<float>::quiet_NaN(),0,0,0});
        if(invalid==6)producer->alignmentState=alignmentPayload({0,std::numeric_limits<float>::infinity(),0,0});
        if(invalid==7)producer->alignmentState=alignmentPayload({0,0,std::numeric_limits<float>::quiet_NaN(),0});
        if(invalid==8)producer->alignmentState=alignmentPayload({0,0,0,std::numeric_limits<float>::infinity()});
        if(invalid==9)producer->alignmentState=alignmentPayload({-24.01f,0,0,0});
        if(invalid==10)producer->alignmentState=alignmentPayload({0,6.01f,0,0});
        if(invalid==11)producer->alignmentState=alignmentPayload({0,0,-.001f,0});
        if(invalid==12)producer->alignmentState=alignmentPayload({0,0,0,20.001f});
        if(invalid==13)producer->alignmentState[20]=2;
        if(invalid==14)producer->alignmentState[21]=2;
        if(invalid==15)producer->alignmentState[22]=1;
        if(invalid==16)producer->alignmentError=E_ACCESSDENIED;
        if(invalid==17)producer->alignmentType=VT_UI4;
        Instance retry;retry.create(factory);
        check("invalid CHN1 v1/v2 rejects atomically with original error",initialize(retry,producer.p,invalid%2==0)==(invalid==16?E_ACCESSDENIED:E_INVALIDARG));
        Com<IAudioSystemEffects2> effects;retry.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));GUID* ids=nullptr;UINT count=99;
        check("failed CHN1 initialization publishes no partial effect identities",effects->GetEffectsList(&ids,&count,nullptr)==APOERR_NOT_INITIALIZED&&!ids&&count==0);
        Instance raw;raw.create(factory);const auto reads=producer->reads;
        Com<MediaType> low;low.p=new MediaType(1,8000);Connections c(low.p);
        bool neutral=initialize(raw,producer.p,false,true)==S_OK&&producer->reads==reads&&raw.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        raw.rt->APOProcess(1,c.inProps,1,c.outProps);HNSTIME latency=-1;
        neutral&=std::equal(c.source.begin(),c.source.begin()+8,c.destination.begin())&&raw.apo->GetLatency(&latency)==S_OK&&latency==0;
        check("RAW ignores malformed CHN1 producer and preserves neutral mono low-rate path",neutral);raw.config->UnlockForProcess();
        producer->alignmentState=alignmentPayload();producer->alignmentType=VT_BLOB;producer->alignmentError=S_OK;
        check("corrected CHN1 retries same v1/v2 instance",initialize(retry,producer.p,invalid%2==0)==S_OK);
    }
    {
        const aura::ChannelAlignmentSettings settings{-6,-3,1,20,true,false};ProfileEvidence evidence;
        checkChannelAlignmentFile(factory,alignmentPayload(settings),settings,check,evidence);
    }
    for (const auto mask : {DWORD(KSAUDIO_SPEAKER_5POINT1), DWORD(KSAUDIO_SPEAKER_5POINT1_SURROUND),
                            DWORD(KSAUDIO_SPEAKER_7POINT1_SURROUND)})
    {
        const auto channels = static_cast<UINT32>(std::popcount(mask));
        const aura::ChannelAlignmentSettings settings{-6, 0, .042f, .063f, false, true};
        Com<Properties> producer;
        producer.p = new Properties;
        producer->type = VT_EMPTY;
        producer->alignmentType = VT_BLOB;
        producer->alignmentState = alignmentPayload(settings);
        Instance instance;
        instance.create(factory);
        Com<MediaType> format;
        format.p = new MediaType(channels, 48000, mask);
        Connections buffers(format.p);
        // Eight channels fit four frames in the test buffers.
        buffers.input.u32MaxFrameCount = buffers.output.u32MaxFrameCount = 4;
        const bool ready = initialize(instance, producer.p) == S_OK
            && instance.apo->IsInputFormatSupported(nullptr, format.p, nullptr) == S_OK
            && instance.apo->IsOutputFormatSupported(nullptr, format.p, nullptr) == S_OK
            && instance.config->LockForProcess(1, buffers.ins, 1, buffers.outs) == S_OK;
        HNSTIME latency = -1;
        bool valid = ready && instance.apo->GetLatency(&latency) == S_OK && latency == 625;
        if (ready)
        {
            for (const bool inPlace : {false, true})
            {
                valid &= instance.apo->Reset() == S_OK;
                buffers.reset();
                buffers.source.fill(0);
                buffers.inputData.u32ValidFrameCount = 4;
                if (inPlace) buffers.outputData.pBuffer = buffers.inputData.pBuffer;
                for (UINT32 channel = 0; channel < channels; ++channel)
                    buffers.source[channel] = float(channel + 1) / 16.f;
                buffers.source[channels + 2] = std::bit_cast<float>(0x80000001u);
                const auto previousCsr = _mm_getcsr();
                _mm_setcsr(previousCsr | 0x8040u);
                instance.rt->APOProcess(1, buffers.inProps, 1, buffers.outProps);
                valid &= _mm_getcsr() == (previousCsr | 0x8040u);
                _mm_setcsr(previousCsr);
                const auto& samples = inPlace ? buffers.source : buffers.destination;
                valid &= buffers.outputData.u32ValidFrameCount == 4 && buffers.outputData.u32BufferFlags == BUFFER_VALID;
                for (UINT32 frame = 0; frame < 4; ++frame)
                {
                    valid &= std::abs(samples[frame * channels] - (frame == 2 ? .0625 * std::pow(10., -.3) : 0.)) < 1.e-8;
                    valid &= samples[frame * channels + 1] == (frame == 3 ? -.125f : 0.f);
                    for (UINT32 channel = 2; channel < channels; ++channel)
                    {
                        const auto expected = frame == 0 ? std::bit_cast<UINT32>(float(channel + 1) / 16.f)
                            : frame == 1 && channel == 2 ? 0x80000001u : 0u;
                        valid &= std::bit_cast<UINT32>(samples[frame * channels + channel]) == expected;
                    }
                }
            }
            valid &= instance.config->UnlockForProcess() == S_OK;
        }
        const auto name = "CHN1 preserves non-front channels in mask " + std::to_string(mask);
        check(name.c_str(), valid);
    }
    for(bool limiter:{false,true})
    {
        const aura::ChannelAlignmentSettings settings{0,0,.001f,20,false,true};
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;producer->alignmentType=VT_BLOB;producer->alignmentState=alignmentPayload(settings);
        if(limiter){producer->limiterType=VT_BLOB;producer->limiterState=limiterPayload(0,1000);}
        Instance instance;instance.create(factory);bool valid=initialize(instance,producer.p)==S_OK;HNSTIME latency=-1;
        valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==alignmentMaximumLatency(settings,limiter);
        for(const auto rate:aura::internalProcessingSampleRates)
        {
            Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
            valid&=instance.apo->IsInputFormatSupported(nullptr,format.p,nullptr)==S_OK&&instance.apo->IsOutputFormatSupported(nullptr,format.p,nullptr)==S_OK
                &&instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
            const auto expectedLatency=alignmentLatency(settings,rate,limiter);
            valid&=instance.apo->GetLatency(&latency)==S_OK&&latency==expectedLatency;
            const auto shared=limiter?(rate*3u+999u)/1000u:0u;
            const std::array<UINT32,2> taps{alignmentTap(settings.leftDelayMs,rate)+shared,alignmentTap(settings.rightDelayMs,rate)+shared};
            const auto total=std::max(taps[0],taps[1])+16u;
            for(UINT32 at=0;at<total;)
            {
                const auto n=std::min(8u,total-at);c.reset();c.inputData.u32ValidFrameCount=n;c.source.fill(0);
                if(!at){c.source[0]=.125f;c.source[1]=-.25f;}else{c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=UINT_PTR(1);}
                instance.rt->APOProcess(1,c.inProps,1,c.outProps);bool nonzero=false;
                for(UINT32 f=0;f<n;++f)for(size_t ch=0;ch<2;++ch)
                {
                    const float expected=at+f==taps[ch]?(ch==0?.125f:.25f):0.f;
                    const float actual=c.outputData.u32BufferFlags==BUFFER_SILENT?0:c.destination[f*2+ch];
                    valid&=actual==expected;nonzero|=expected!=0;
                }
                valid&=c.outputData.u32ValidFrameCount==n&&c.outputData.u32BufferFlags==(at&&!nonzero?BUFFER_SILENT:BUFFER_VALID);at+=n;
            }
            valid&=instance.config->UnlockForProcess()==S_OK&&instance.apo->GetLatency(&latency)==S_OK&&latency==expectedLatency;
            Com<MediaType> mono;mono.p=new MediaType(1,rate);Connections rejected(mono.p);
            valid&=instance.apo->IsInputFormatSupported(nullptr,mono.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED
                &&instance.apo->IsOutputFormatSupported(nullptr,mono.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED
                &&instance.config->LockForProcess(1,rejected.ins,1,rejected.outs)==APOERR_INVALID_CONNECTION_FORMAT
                &&instance.apo->GetLatency(&latency)==S_OK&&latency==expectedLatency;
        }
        for(const auto rate:{8000u,32000u,50000u})
        {
            Com<MediaType> format;format.p=new MediaType(2,rate);Connections c(format.p);
            valid&=instance.apo->IsInputFormatSupported(nullptr,format.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED
                &&instance.apo->IsOutputFormatSupported(nullptr,format.p,nullptr)==APOERR_FORMAT_NOT_SUPPORTED
                &&instance.config->LockForProcess(1,c.ins,1,c.outs)==APOERR_INVALID_CONNECTION_FORMAT;
        }
        check("CHN1 all eight rates maximum tap polarity silent tail summed limiter latency mono and rate rejection",valid);
        Instance discovery;discovery.create(factory);Com<MediaType> format;format.p=new MediaType;Connections c(format.p);
        check("CHN1 discovery-only configuration refuses processing lock",initialize(discovery,producer.p,false,false,true)==S_OK&&discovery.config->LockForProcess(1,c.ins,1,c.outs)==APOERR_NOT_INITIALIZED);
    }
    {
        // At 44.1k these four tap frames plus 133 limiter frames must be rounded
        // together: ceil(137e7/44100)=31066, not ceil(4e7/44100)+ceil(133e7/44100)=31067.
        const aura::ChannelAlignmentSettings settings{0,0,0,.09f};
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;producer->alignmentType=producer->limiterType=VT_BLOB;
        producer->alignmentState=alignmentPayload(settings);producer->limiterState=limiterPayload();
        Instance instance;instance.create(factory);Com<MediaType> format;format.p=new MediaType(2,44100);Connections c(format.p);HNSTIME latency=-1;
        bool valid=initialize(instance,producer.p)==S_OK&&instance.apo->GetLatency(&latency)==S_OK&&latency==alignmentMaximumLatency(settings,true);
        valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK&&instance.apo->GetLatency(&latency)==S_OK&&latency==31066;
        check("alignment plus limiter rounds complete frame traversal once instead of separately rounded components",valid);instance.config->UnlockForProcess();
    }
    for(unsigned layer=0;layer<4;++layer)
    {
        CapxStores stores;CapxEndpoint endpoint(stores);CapxCollection collection(endpoint);
        if(layer<3){stores.defaults->alignmentType=VT_BLOB;stores.defaults->alignmentState=alignmentPayload({-12,0,0,0});}
        if(layer<2){stores.user->alignmentType=VT_BLOB;stores.user->alignmentState=alignmentPayload({-6,0,0,0});}
        if(layer==0){stores.transient->alignmentType=VT_BLOB;stores.transient->alignmentState=alignmentPayload({-3,0,0,0});}
        APOInitSystemEffects3 init{};init.APOInit={sizeof(init),classId};init.pDeviceCollection=&collection;
        Instance instance;instance.create(factory);bool valid=instance.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.released()&&endpoint.refs==1;
        const auto reads=stores.reads();stores.transient->alignmentError=E_ACCESSDENIED;
        Com<MediaType> format;format.p=new MediaType;Connections c(format.p);valid&=instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);
        const double gain=std::pow(10.,(layer==0?-3.:layer==1?-6.:layer==2?-12.:0.)/20.);
        for(UINT32 f=0;f<8;++f)valid&=std::abs(c.destination[f*2]-float(c.source[f*2]*gain))<2e-7&&c.destination[f*2+1]==c.source[f*2+1];
        check("CHN1 CAPX Volatile User Default absent precedence immutable DSP and released producer references",valid&&stores.reads()==reads);instance.config->UnlockForProcess();
    }
    for(bool readFailure:{false,true})
    {
        CapxStores stores;CapxEndpoint endpoint(stores);CapxCollection collection(endpoint);
        stores.defaults->alignmentType=VT_BLOB;stores.defaults->alignmentState=alignmentPayload();
        stores.transient->alignmentType=VT_BLOB;stores.transient->alignmentState={'?'};if(readFailure)stores.transient->alignmentError=E_ACCESSDENIED;
        APOInitSystemEffects3 init{};init.APOInit={sizeof(init),classId};init.pDeviceCollection=&collection;Instance retry;retry.create(factory);
        check("CAPX CHN1 invalid or unreadable higher layer rejects without fallback",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==(readFailure?E_ACCESSDENIED:E_INVALIDARG)&&stores.released()&&endpoint.refs==1);
        stores.transient->alignmentError=S_OK;stores.transient->alignmentType=VT_EMPTY;
        check("CAPX CHN1 corrected retry adopts lower layer",retry.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.released());
        Instance raw;raw.create(factory);const auto reads=stores.reads();init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_RAW;init.pDeviceCollection=reinterpret_cast<IMMDeviceCollection*>(UINT_PTR(1));
        check("CAPX RAW with CHN1 ignores invalid endpoint and all stores",raw.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&stores.reads()==reads);
    }
    {
        // Explicit neutral CHN1 is not an active stereo-only effect.
        Com<Properties> producer;producer.p=new Properties;producer->type=VT_EMPTY;producer->alignmentType=VT_BLOB;producer->alignmentState=alignmentPayload({});
        Instance instance;instance.create(factory);Com<MediaType> format;format.p=new MediaType(1,8000);Connections c(format.p);HNSTIME latency=-1;
        bool valid=initialize(instance,producer.p,true)==S_OK&&instance.config->LockForProcess(1,c.ins,1,c.outs)==S_OK;
        instance.rt->APOProcess(1,c.inProps,1,c.outProps);GUID* ids=nullptr;UINT count=0;Com<IAudioSystemEffects2> effects;instance.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));
        check("neutral CHN1 preserves original mono low-rate identity and latency",valid&&std::equal(c.source.begin(),c.source.begin()+8,c.destination.begin())&&instance.apo->GetLatency(&latency)==S_OK&&latency==0&&effects->GetEffectsList(&ids,&count,nullptr)==S_OK&&!ids&&!count);
        instance.config->UnlockForProcess();
    }
}
void checkOrderedCapx(IClassFactory* factory, Check& check)
{
    const auto initialize = [](Instance& instance, IMMDeviceCollection* collection, bool raw = false)
    {
        APOInitSystemEffects3 init{}; init.APOInit = {sizeof(init), classId};
        init.pDeviceCollection = collection;
        init.AudioProcessingMode = raw ? AUDIO_SIGNALPROCESSINGMODE_RAW : AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        return instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init));
    };
    // Limiter -> asymmetric alignment -> crossfeed -> EQ -> field.
    constexpr ULONG orderedWord = 0xA7010000u | 4u | (3u << 3) | (1u << 6) | (0u << 9) | (2u << 12);
    const aura::ChannelAlignmentSettings calibration{-3,-6,.75f,1.25f,true,false};
    bool matches = true, different = false, tails = true, layouts = true, latency = true, immutable = true;
    for (const UINT rate : {44100u,48000u,88200u,96000u,176400u,192000u})
    {
        CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
        auto& p = *stores.defaults.p;
        p.eqType = p.crossfeedType = p.stereoFieldType = p.alignmentType = p.limiterType = VT_BLOB;
        p.eqState = eqPayload(); p.crossfeedState = crossfeedPayload();
        p.stereoFieldState = stereoFieldPayload(150,-3); p.alignmentState = alignmentPayload(calibration);
        p.limiterState = limiterPayload(-6,50);
        p.type = VT_UI4; p.attenuationWord = std::bit_cast<std::uint32_t>(.25f);
        stores.user->stageOrderType = VT_UI4; stores.user->stageOrderWord = orderedWord;
        Instance instance; instance.create(factory);
        matches &= initialize(instance, &collection) == S_OK;
        const auto reads = stores.reads();
        stores.user->stageOrderWord = 0;
        Com<MediaType> mono; mono.p = new MediaType(1,rate);
        Com<MediaType> format; format.p = new MediaType(2,rate); Connections c(format.p);
        layouts &= instance.apo->IsInputFormatSupported(nullptr, mono.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED;
        matches &= instance.config->LockForProcess(1,c.ins,1,c.outs) == S_OK;
        HNSTIME measured = 0;
        latency &= instance.apo->GetLatency(&measured) == S_OK && measured == alignmentLatency(calibration,rate,true);

        BellOracle eq[2]{BellOracle(rate),BellOracle(rate)}, oldEq[2]{BellOracle(rate),BellOracle(rate)};
        CrossfeedOracle cross(rate), oldCross(rate);
        AlignmentOracle align(calibration,rate), oldAlign(calibration,rate);
        aura::PeakLimiterKernel limit, oldLimit;
        matches &= limit.prepare({-6,50},rate) && oldLimit.prepare({-6,50},rate);
        bool delayedTail = false;
        for (unsigned block = 0; block < 320; ++block)
        {
            c.reset();
            const bool silent = block >= 160;
            if (silent) { c.inputData.u32BufferFlags = BUFFER_SILENT; c.inputData.pBuffer = UINT_PTR(1); }
            // Alternate separate and in-place blocks through the same histories.
            if (!silent && block % 2 != 0) c.outputData.pBuffer = c.inputData.pBuffer;
            for (auto& x : c.source) x *= 32;
            const auto input = c.source;
            instance.rt->APOProcess(1,c.inProps,1,c.outProps);
            matches &= c.outputData.u32ValidFrameCount == 8 && c.outputData.u32BufferFlags != BUFFER_INVALID;
            const auto* actual = reinterpret_cast<const float*>(c.outputData.pBuffer);
            for (UINT32 f = 0; f < 8; ++f)
            {
                const float left = silent ? 0 : input[2*f] * .25f;
                const float right = silent ? 0 : input[2*f+1] * .25f;
                float l = left, r = right;
                limit.process(&l,&r,1);
                const auto a = align.tick(l,r);
                const auto b = cross.tick(a[0],a[1]);
                const auto expected = stereoFieldOracle(float(eq[0].tick(float(b[0]))),
                    float(eq[1].tick(float(b[1]))),{150,-3});
                matches &= std::abs(actual[2*f]-float(expected[0])) < 3e-7f
                    && std::abs(actual[2*f+1]-float(expected[1])) < 3e-7f;
                delayedTail |= silent && (expected[0] != 0 || expected[1] != 0) && c.outputData.u32BufferFlags == BUFFER_VALID;

                const auto x = oldCross.tick(float(oldEq[0].tick(left)),float(oldEq[1].tick(right)));
                const auto y = stereoFieldOracle(float(x[0]),float(x[1]),{150,-3});
                const auto z = oldAlign.tick(float(y[0]),float(y[1]));
                l = z[0]; r = z[1]; oldLimit.process(&l,&r,1);
                different |= std::abs(actual[2*f]-l) > .001f || std::abs(actual[2*f+1]-r) > .001f;
            }
        }
        tails &= delayedTail;
        immutable &= stores.reads() == reads;
        instance.config->UnlockForProcess();
    }
    check("CAPX ordered stereo chain matches the requested order and differs from legacy output", matches && different);
    check("CAPX ordered chain keeps silent-input tails latency stereo negotiation and immutable settings", tails && latency && layouts && immutable);

    CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
    stores.defaults->stageOrderType = VT_UI4; stores.defaults->stageOrderWord = orderedWord;
    stores.transient->stageOrderType = VT_UI4; stores.transient->stageOrderWord = 0xA7010000u;
    Instance rejected; rejected.create(factory);
    check("CAPX order rejects repeated stage IDs without using a lower-layer order",
          initialize(rejected, &collection) == E_INVALIDARG && stores.released());
    stores.transient->stageOrderType = VT_R4;
    check("CAPX order rejects a non-DWORD without committing initialization",
          initialize(rejected, &collection) == E_INVALIDARG && stores.released());
    stores.transient->stageOrderType = VT_EMPTY;
    check("CAPX order accepts a corrected retry", initialize(rejected, &collection) == S_OK);
    const auto reads = stores.reads();
    Instance raw; raw.create(factory);
    Com<MediaType> format; format.p = new MediaType; Connections c(format.p);
    bool unity = initialize(raw, nullptr, true) == S_OK && raw.config->LockForProcess(1,c.ins,1,c.outs) == S_OK;
    raw.rt->APOProcess(1,c.inProps,1,c.outProps);
    unity &= c.outputData.u32BufferFlags == BUFFER_VALID && std::equal(c.source.begin(),c.source.begin()+16,c.destination.begin());
    check("CAPX RAW leaves ordered profiles unread and stays bit-identical", unity && stores.reads() == reads);
    raw.config->UnlockForProcess();
}

void checkOutputAttenuationCapx(IClassFactory* factory, Check& check)
{
    const auto initialize = [](Instance& instance, IMMDeviceCollection* collection, bool raw = false)
    {
        APOInitSystemEffects3 init{};
        init.APOInit = {sizeof(init), classId};
        init.pDeviceCollection = collection;
        init.AudioProcessingMode = raw ? AUDIO_SIGNALPROCESSINGMODE_RAW : AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        return instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init));
    };
    constexpr float trim = .25f;
    constexpr ULONG trimWord = std::bit_cast<std::uint32_t>(trim);
    bool postMatches = true, legacyDiffers = true, tailsRetained = true, noReads = true;
    for (const UINT rate : {44100u, 48000u, 88200u, 96000u, 176400u, 192000u})
        for (const bool reordered : {false, true})
        {
            CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
            auto& properties = *stores.defaults.p;
            properties.limiterType = VT_BLOB;
            properties.limiterState = limiterPayload(-6, 50);
            if (reordered)
            {
                // Limiter -> EQ -> crossfeed -> Stereo Field -> calibration.
                properties.stageOrderType = VT_UI4;
                properties.stageOrderWord = 0xA7010000u | 4u | (1u << 6) | (2u << 9) | (3u << 12);
                properties.eqType = VT_BLOB;
                properties.eqState = eqPayload();
            }
            Instance baseline, after, before;
            baseline.create(factory); after.create(factory); before.create(factory);
            postMatches &= initialize(baseline, &collection) == S_OK;
            stores.user->outputType = VT_UI4;
            stores.user->outputWord = std::bit_cast<std::uint32_t>(.5f);
            stores.transient->outputType = VT_UI4;
            stores.transient->outputWord = trimWord;
            postMatches &= initialize(after, &collection) == S_OK && stores.released();
            stores.transient->outputType = stores.user->outputType = VT_EMPTY;
            properties.type = VT_UI4;
            properties.attenuationWord = trimWord;
            postMatches &= initialize(before, &collection) == S_OK;
            const auto reads = stores.reads();
            Com<MediaType> format; format.p = new MediaType(2, rate);
            Connections unscaled(format.p), post(format.p), pre(format.p);
            postMatches &= baseline.config->LockForProcess(1, unscaled.ins, 1, unscaled.outs) == S_OK
                && after.config->LockForProcess(1, post.ins, 1, post.outs) == S_OK
                && before.config->LockForProcess(1, pre.ins, 1, pre.outs) == S_OK;
            bool distinct = false, tail = false;
            for (unsigned block = 0; block < 320; ++block)
            {
                unscaled.reset(); post.reset(); pre.reset();
                const bool silent = block >= 160;
                if (silent)
                    for (auto* connection : {&unscaled, &post, &pre})
                    {
                        connection->inputData.pBuffer = UINT_PTR(1);
                        connection->inputData.u32BufferFlags = BUFFER_SILENT;
                    }
                else
                {
                    for (auto& sample : unscaled.source) sample *= 6;
                    post.source = pre.source = unscaled.source;
                    if (block % 2) post.outputData.pBuffer = post.inputData.pBuffer;
                }
                baseline.rt->APOProcess(1, unscaled.inProps, 1, unscaled.outProps);
                after.rt->APOProcess(1, post.inProps, 1, post.outProps);
                before.rt->APOProcess(1, pre.inProps, 1, pre.outProps);
                postMatches &= post.outputData.u32ValidFrameCount == 8
                    && post.outputData.u32BufferFlags == unscaled.outputData.u32BufferFlags;
                const auto* actual = reinterpret_cast<const float*>(post.outputData.pBuffer);
                for (unsigned i = 0; i < 16; ++i)
                {
                    const auto expected = unscaled.destination[i] * trim;
                    postMatches &= std::abs(actual[i] - expected) < 1e-7f;
                    distinct |= std::abs(actual[i] - pre.destination[i]) > .001f;
                    tail |= silent && std::abs(actual[i]) > .001f && post.outputData.u32BufferFlags == BUFFER_VALID;
                }
            }
            legacyDiffers &= distinct;
            tailsRetained &= tail;
            noReads &= stores.reads() == reads;
            before.config->UnlockForProcess();
            after.config->UnlockForProcess();
            baseline.config->UnlockForProcess();
        }
    check("CAPX output trim applies after limiting without changing upstream processing", postMatches && legacyDiffers && tailsRetained && noReads);

    CapxStores stores; CapxEndpoint endpoint(stores); CapxCollection collection(endpoint);
    stores.defaults->outputType = VT_UI4;
    stores.defaults->outputWord = std::bit_cast<std::uint32_t>(.001f);
    stores.user->outputType = VT_R4;
    Instance retry; retry.create(factory);
    bool invalid = initialize(retry, &collection) == E_INVALIDARG && stores.released();
    stores.user->outputType = VT_UI4;
    for (const auto value : {0.f, .0009f, 1.f, -1.f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()})
    {
        stores.user->outputWord = std::bit_cast<std::uint32_t>(value);
        invalid &= initialize(retry, &collection) == E_INVALIDARG && stores.released();
    }
    stores.user->outputError = E_ACCESSDENIED;
    invalid &= initialize(retry, &collection) == E_ACCESSDENIED && stores.released();
    check("CAPX output trim rejects invalid values and read failure without falling back", invalid);
    stores.user->outputError = S_OK;
    stores.user->outputType = VT_EMPTY;
    Com<MediaType> format; format.p = new MediaType(2, 48000); Connections c(format.p);
    const bool retryOk = initialize(retry, &collection) == S_OK && stores.released()
        && retry.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
    retry.rt->APOProcess(1, c.inProps, 1, c.outProps);
    bool scaled = retryOk && c.outputData.u32BufferFlags == BUFFER_VALID;
    for (unsigned i = 0; i < 16; ++i) scaled &= c.destination[i] == c.source[i] * .001f;
    Com<IAudioSystemEffects2> effects;
    retry.apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&effects.p));
    GUID* ids = nullptr; UINT count = 0;
    const bool reported = effects.p && effects->GetEffectsList(&ids, &count, nullptr) == S_OK
        && ids && count == 1 && ids[0] == attenuationEffect;
    CoTaskMemFree(ids);
    check("CAPX output trim accepts minus sixty dB on retry and reports attenuation", scaled && reported);
    retry.config->UnlockForProcess();

    const auto reads = stores.reads();
    Instance raw; raw.create(factory);
    c.reset();
    bool unity = initialize(raw, &collection, true) == S_OK && raw.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
    raw.rt->APOProcess(1, c.inProps, 1, c.outProps);
    unity &= c.outputData.u32BufferFlags == BUFFER_VALID && std::memcmp(c.source.data(), c.destination.data(), 16 * sizeof(float)) == 0;
    check("CAPX RAW leaves output trim unread and stays bit-identical", unity && stores.reads() == reads);
    raw.config->UnlockForProcess();
}

int wmain(int argc, wchar_t** argv)
{
    LockedTestHost host;
    if (!host.valid) { std::cerr << "Cannot configure this standalone locked-memory test host\n"; return 7; }
    if(argc==5&&std::wstring(argv[1])==L"--channel-alignment-property")
    {
        Check check;ProfileEvidence evidence;evidence.provided=true;
        std::ifstream input{std::filesystem::path(argv[3]),std::ios::binary};std::array<BYTE,33> bounded{};
        input.read(reinterpret_cast<char*>(bounded.data()),static_cast<std::streamsize>(bounded.size()));
        evidence.bytes=static_cast<size_t>(input.gcount());aura::ChannelAlignmentSettings settings;
        evidence.validated=!input.bad()&&input.eof()&&evidence.bytes==32&&aura::ChannelAlignmentKernel::decodeState(bounded.data(),32,settings);
        check("channel alignment profile is exact valid CHN1",evidence.validated);
        if(evidence.validated)
        {
            std::vector<BYTE> bytes(bounded.begin(),bounded.begin()+32),decoded;evidence.neutral=settings==aura::ChannelAlignmentSettings{};
            serializeProfile(bytes,decoded,check,evidence,channelAlignmentProperty);
            const auto module=std::filesystem::path(argv[2]).is_absolute()?LoadLibraryExW(argv[2],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32):nullptr;
            using GetClass=HRESULT(WINAPI*)(REFCLSID,REFIID,void**);const auto getClass=module?reinterpret_cast<GetClass>(GetProcAddress(module,"DllGetClassObject")):nullptr;
            {
                Com<IClassFactory> factory;const bool available=getClass&&getClass(classId,__uuidof(IClassFactory),reinterpret_cast<void**>(&factory.p))==S_OK;
                check("file channel alignment creates unregistered staged DLL factory",available);
                if(available&&evidence.nativeDeserializeVerified)checkChannelAlignmentFile(factory.p,decoded,settings,check,evidence);
            }
            if(module)FreeLibrary(module);
        }
        return writeResults(std::filesystem::path(argv[4]),check,evidence,"channelAlignmentProfile");
    }
    if(argc==5&&std::wstring(argv[1])==L"--peak-limiter-property")
    {
        Check check;ProfileEvidence evidence;evidence.provided=true;
        std::ifstream input{std::filesystem::path(argv[3]),std::ios::binary};std::array<BYTE,13> bounded{};
        input.read(reinterpret_cast<char*>(bounded.data()),static_cast<std::streamsize>(bounded.size()));
        evidence.bytes=static_cast<size_t>(input.gcount());aura::PeakLimiterSettings settings;
        evidence.validated=!input.bad()&&input.eof()&&evidence.bytes==12&&aura::PeakLimiterKernel::decodeState(bounded.data(),12,settings);
        check("limiter profile is exact valid LMP1",evidence.validated);
        if(evidence.validated)
        {
            std::vector<BYTE> bytes(bounded.begin(),bounded.begin()+12),decoded;evidence.neutral=false;
            serializeProfile(bytes,decoded,check,evidence,limiterProperty);
            const auto module=std::filesystem::path(argv[2]).is_absolute()?LoadLibraryExW(argv[2],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32):nullptr;
            using GetClass=HRESULT(WINAPI*)(REFCLSID,REFIID,void**);const auto getClass=module?reinterpret_cast<GetClass>(GetProcAddress(module,"DllGetClassObject")):nullptr;
            {
                Com<IClassFactory> factory;const bool available=getClass&&getClass(classId,__uuidof(IClassFactory),reinterpret_cast<void**>(&factory.p))==S_OK;
                check("file limiter creates unregistered staged DLL factory",available);
                if(available&&evidence.nativeDeserializeVerified)checkPeakLimiterFile(factory.p,decoded,settings,check,evidence);
            }
            if(module)FreeLibrary(module);
        }
        return writeResults(std::filesystem::path(argv[4]),check,evidence,"limiterProfile");
    }
    if(argc==5&&std::wstring(argv[1])==L"--stereo-field-property")
    {
        Check check;ProfileEvidence evidence;evidence.provided=true;
        std::ifstream input{std::filesystem::path(argv[3]),std::ios::binary};std::array<BYTE,13> bounded{};
        input.read(reinterpret_cast<char*>(bounded.data()),static_cast<std::streamsize>(bounded.size()));
        evidence.bytes=static_cast<size_t>(input.gcount());aura::StereoFieldSettings settings;
        evidence.validated=!input.bad()&&input.eof()&&evidence.bytes==12&&aura::decodeStereoFieldProfile(bounded.data(),12,settings);
        check("stereo field profile is exact valid STF1 or STF2",evidence.validated);
        if(evidence.validated)
        {
            std::vector<BYTE> bytes(bounded.begin(),bounded.begin()+12),decoded;
            evidence.neutral=settings.widthPercent==100&&settings.gainDb==0&&!settings.swapChannels;
            serializeProfile(bytes,decoded,check,evidence,stereoFieldProperty);
            const auto module=std::filesystem::path(argv[2]).is_absolute()?LoadLibraryExW(argv[2],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32):nullptr;
            using GetClass=HRESULT(WINAPI*)(REFCLSID,REFIID,void**);const auto getClass=module?reinterpret_cast<GetClass>(GetProcAddress(module,"DllGetClassObject")):nullptr;
            {
                Com<IClassFactory> factory;const bool available=getClass&&getClass(classId,__uuidof(IClassFactory),reinterpret_cast<void**>(&factory.p))==S_OK;
                check("file stereo field creates unregistered staged DLL factory",available);
                if(available&&evidence.nativeDeserializeVerified)checkStereoFieldFile(factory.p,decoded,settings,check,evidence);
            }
            if(module)FreeLibrary(module);
        }
        return writeResults(std::filesystem::path(argv[4]),check,evidence,"stereoFieldProfile");
    }
    if(argc==5&&std::wstring(argv[1])==L"--crossfeed-property")
    {
        Check check;ProfileEvidence evidence;evidence.provided=true;
        std::ifstream input{std::filesystem::path(argv[3]),std::ios::binary};std::array<BYTE,21> bounded{};
        input.read(reinterpret_cast<char*>(bounded.data()),static_cast<std::streamsize>(bounded.size()));
        evidence.bytes=static_cast<size_t>(input.gcount());aura::CrossfeedSettings settings;
        evidence.validated=!input.bad()&&input.eof()&&evidence.bytes==20&&aura::CrossfeedKernel::decodeState(bounded.data(),20,settings);
        check("crossfeed profile is exact valid XFD1",evidence.validated);
        if(evidence.validated)
        {
            std::vector<BYTE> bytes(bounded.begin(),bounded.begin()+20),decoded;
            evidence.neutral=settings.feed==0&&settings.trimDb==0;
            serializeProfile(bytes,decoded,check,evidence,crossfeedProperty);
            const auto module=std::filesystem::path(argv[2]).is_absolute()?
                LoadLibraryExW(argv[2],nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32):nullptr;
            using GetClass=HRESULT(WINAPI*)(REFCLSID,REFIID,void**);
            const auto getClass=module?reinterpret_cast<GetClass>(GetProcAddress(module,"DllGetClassObject")):nullptr;
            {
                Com<IClassFactory> factory;
                const bool available=getClass&&getClass(classId,__uuidof(IClassFactory),reinterpret_cast<void**>(&factory.p))==S_OK;
                check("file crossfeed creates unregistered staged DLL factory",available);
                if(available&&evidence.nativeDeserializeVerified)checkCrossfeedFile(factory.p,decoded,settings,check,evidence);
            }
            if(module)FreeLibrary(module);
        }
        return writeResults(std::filesystem::path(argv[4]),check,evidence,"crossfeedProfile");
    }
    if ((argc != 3 && argc != 4) || !std::filesystem::path(argv[1]).is_absolute())
    {
        std::cerr << "Usage: ApoTests.exe DLL results.json [profile.eqp] (DLL path must be absolute)\n";
        return 2;
    }
    Check check;ProfileEvidence profile;std::vector<BYTE> profileBytes,decodedProfileBytes;aura::EqSettings profileSettings;
    checkLockedStorage(check);
    checkAudioOnlyLimiter(check);
    if(argc==4)
    {
        profile.provided=true;
        // A 61-byte read bounds allocation and detects oversized files. No
        // invalid file can become an absent-property/neutral profile fallback.
        std::ifstream input{std::filesystem::path(argv[3]),std::ios::binary};
        std::array<BYTE,aura::ParametricEqKernel::stateSize+1> bytes{};
        input.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
        profile.bytes=static_cast<std::size_t>(input.gcount());
        const bool exact=!input.bad()&&input.eof()&&profile.bytes==aura::ParametricEqKernel::stateSize;
        check("optional EQ profile reads exactly 60 bytes",exact);
        profile.validated=exact&&aura::ParametricEqKernel::decodeState(bytes.data(),profile.bytes,profileSettings);
        check("optional EQ profile passes portable EQP1 decoder",profile.validated);
        if(!profile.validated)return writeResults(std::filesystem::path(argv[2]),check,profile);
        profileBytes.assign(bytes.begin(),bytes.begin()+aura::ParametricEqKernel::stateSize);
        profile.neutral=profileSettings.preampDb==0&&std::all_of(profileSettings.bands.begin(),profileSettings.bands.end(),
            [](const auto& band){return band.gainDb==0;});
        if(!serializeProfile(profileBytes,decodedProfileBytes,check,profile))
            return writeResults(std::filesystem::path(argv[2]),check,profile);
    }
    const auto module = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) { std::cerr << "LoadLibraryEx failed " << GetLastError() << '\n'; return 3; }
    // Check the effective resource table, independent of linker command text.
    SetLastError(ERROR_SUCCESS);
    constexpr auto manifestResourceType = 24;
    const auto hasManifest = EnumResourceNamesW(module, MAKEINTRESOURCEW(manifestResourceType),
        [](HMODULE, LPCWSTR, LPWSTR, LONG_PTR) -> BOOL { return TRUE; }, 0);
    const auto resourceError = GetLastError();
    check("APO does not embed an activation manifest",
        !hasManifest && (resourceError == ERROR_RESOURCE_TYPE_NOT_FOUND || resourceError == ERROR_RESOURCE_DATA_NOT_FOUND));
    const auto getClass = reinterpret_cast<HRESULT(__stdcall*)(REFCLSID, REFIID, void**)>(GetProcAddress(module, "DllGetClassObject"));
    const auto canUnload = reinterpret_cast<HRESULT(__stdcall*)()>(GetProcAddress(module, "DllCanUnloadNow"));
    if (!getClass || !canUnload) { FreeLibrary(module); return 4; }
    check("fresh DLL has no live objects", canUnload() == S_OK);
    void* unknown = reinterpret_cast<void*>(1);
    check("unknown class refused and output cleared", getClass(GUID_NULL, __uuidof(IClassFactory), &unknown) == CLASS_E_CLASSNOTAVAILABLE && !unknown);
    check("null factory output rejected", getClass(classId, __uuidof(IClassFactory), nullptr) == E_POINTER);
    {
        Com<IClassFactory> factory;
        if (FAILED(getClass(classId, __uuidof(IClassFactory), reinterpret_cast<void**>(&factory.p)))) return 5;
        check("factory keeps DLL loaded", canUnload() == S_FALSE);
        check("unbalanced server unlock rejected", factory->LockServer(FALSE) == E_UNEXPECTED);
        check("server lock accepted", factory->LockServer(TRUE) == S_OK);
        unknown = reinterpret_cast<void*>(1);
        check("aggregation refused", factory->CreateInstance(factory.p, __uuidof(IAudioProcessingObject), &unknown) == CLASS_E_NOAGGREGATION && !unknown);
        {
            Instance instance;
            if (!instance.create(factory.p)) return 6;
            const auto residentBytes = lockedObjectAllocationBytes(instance.apo.p);
            check("entire actual unregistered APO object allocation is physically locked", residentBytes != 0);
            check("initial APO object allocation excludes the alignment delay lines",
                residentBytes != 0 && residentBytes < sizeof(aura::ChannelAlignmentKernel));
            std::cout << "APO instance locked bytes before initialization: " << residentBytes << '\n';
            Com<IAudioSystemEffects> effects;
            check("system effects marker is real COM interface", instance.apo->QueryInterface(__uuidof(IAudioSystemEffects), reinterpret_cast<void**>(&effects.p)) == S_OK);
            Com<IUnknown> a, b;
            instance.rt->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&a.p));
            effects->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&b.p));
            check("IUnknown identity same through every interface", a.p == b.p && a.p != nullptr);
            unknown = reinterpret_cast<void*>(1);
            Com<IAudioSystemEffects2> effects2;
            check("system effects2 is a real COM interface", instance.apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&effects2.p)) == S_OK);
            LPGUID list = reinterpret_cast<LPGUID>(1); UINT count = 99;
            check("effects discovery before initialization fails with empty outputs", effects2->GetEffectsList(&list, &count, nullptr) == APOERR_NOT_INITIALIZED && !list && count == 0);
            check("null QueryInterface output rejected", instance.apo->QueryInterface(__uuidof(IUnknown), nullptr) == E_POINTER);
            APO_REG_PROPERTIES* properties = nullptr;
            check("registration properties allocated with correct identity", instance.apo->GetRegistrationProperties(&properties) == S_OK && properties && properties->clsid == classId && properties->u32NumAPOInterfaces == 6 && properties->u32MinorVersion == 7 && properties->u32MinInputConnections == 1 && properties->u32MaxOutputConnections == 1 && (properties->Flags & APO_FLAG_INPLACE));
            bool interfacesMatch = properties != nullptr;
            if (properties)
            {
                for (UINT32 i = 0; i < properties->u32NumAPOInterfaces; ++i)
                {
                    Com<IUnknown> it;
                    interfacesMatch &= SUCCEEDED(instance.apo->QueryInterface(properties->iidAPOInterfaceList[i], reinterpret_cast<void**>(&it.p)));
                }
                CoTaskMemFree(properties);
            }
            check("every advertised interface can be queried", interfacesMatch);
            Com<MediaType> stereo, mono, differentRate;
            stereo.p = new MediaType;
            mono.p = new MediaType(1);
            differentRate.p = new MediaType(2, 44100);
            Connections c(stereo.p);
            check("lock requires initialization", instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_NOT_INITIALIZED);
            check("unlocked APOProcess cannot publish output", (instance.rt->APOProcess(1, c.inProps, 1, c.outProps), c.invalidOutput()));
            GainInitialization init;
            check("null initialization payload rejected", instance.apo->Initialize(sizeof(init), nullptr) == E_POINTER);
            init.base.cbSize -= 1;
            check("initialization payload size checked", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == E_INVALIDARG);
            init.base.cbSize = sizeof(init);
            init.version = 9;
            check("unknown initialization version rejected", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == E_INVALIDARG);
            init.version = 1;
            init.gain = 1.01f;
            check("initialization cannot request gain outside supported range", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == E_INVALIDARG);
            init.gain = std::numeric_limits<float>::quiet_NaN();
            check("nonfinite gain initialization rejected", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == E_INVALIDARG);
            init.gain = 0.5f;
            init.base.clsid = GUID_NULL;
            check("wrong initialization class rejected", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == APOERR_INVALID_APO_CLSID);
            init.base.clsid = classId;
            check("explicit gain initialization succeeds", instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK);
            check("initialization cannot be repeated", instance.apo->Initialize(0, nullptr) == APOERR_ALREADY_INITIALIZED);
            IAudioMediaType* returned = nullptr;
            const auto refs = stereo->refs.load();
            check("supported negotiation returns AddRef of requested format", instance.apo->IsInputFormatSupported(stereo.p, stereo.p, &returned) == S_OK && returned == stereo.p && stereo->refs == refs + 1);
            if (returned) returned->Release();
            check("format query result is optional", instance.apo->IsOutputFormatSupported(nullptr, stereo.p, nullptr) == S_OK);
            check("mono float32 supported", instance.apo->IsInputFormatSupported(nullptr, mono.p, nullptr) == S_OK);
            check("channel or sample rate conversion not claimed", instance.apo->IsInputFormatSupported(mono.p, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED && instance.apo->IsOutputFormatSupported(differentRate.p, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            returned = reinterpret_cast<IAudioMediaType*>(1);
            check("null requested format leaves result untouched", instance.apo->IsInputFormatSupported(nullptr, nullptr, &returned) == E_POINTER && returned == reinterpret_cast<IAudioMediaType*>(1));
            stereo->compressed = TRUE;
            check("compressed formats refused", instance.apo->IsInputFormatSupported(nullptr, stereo.p, &returned) == APOERR_FORMAT_NOT_SUPPORTED && returned == reinterpret_cast<IAudioMediaType*>(1));
            stereo->compressed = FALSE;
            stereo->format.guidFormatType.Data1 = 1;
            check("PCM cannot masquerade as float processing", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->format.guidFormatType = floatFormat;
            stereo->format.dwChannelMask = 12;
            check("unsupported speaker layout refused", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->format.dwChannelMask = 3;
            stereo->formatFailure = true;
            check("media type query failure propagates as rejection", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->formatFailure = false;
            stereo->format.dwValidBitsPerSample = 24;
            check("nonfloat32 precision refused", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->format.dwValidBitsPerSample = 32;
            stereo->format.fFramesPerSecond = std::numeric_limits<float>::quiet_NaN();
            check("nonfinite sample rate refused", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->format.fFramesPerSecond = 48000;
            stereo->wave.Format.nBlockAlign = 4;
            check("inconsistent media type wave description refused", instance.apo->IsInputFormatSupported(nullptr, stereo.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
            stereo->wave.Format.nBlockAlign = 8;
            check("wrong connection counts rejected", instance.config->LockForProcess(0, nullptr, 1, c.outs) == APOERR_NUM_CONNECTIONS_INVALID);
            check("null connections rejected", instance.config->LockForProcess(1, nullptr, 1, c.outs) == E_POINTER);
            c.input.u32Signature = 0;
            check("bad descriptor signature refused", instance.config->LockForProcess(1, c.ins, 1, c.outs) == E_INVALIDARG);
            c.input.u32Signature = APO_CONNECTION_DESCRIPTOR_SIGNATURE;
            c.input.u32MaxFrameCount = maxFrames + 1;
            check("unbounded input capacity rejected", instance.config->LockForProcess(1, c.ins, 1, c.outs) == E_INVALIDARG);
            c.input.u32MaxFrameCount = 8;
            c.input.Type = static_cast<APO_CONNECTION_BUFFER_TYPE>(99);
            check("unknown connection buffer type rejected", instance.config->LockForProcess(1, c.ins, 1, c.outs) == E_INVALIDARG);
            c.input.Type = APO_CONNECTION_BUFFER_TYPE_EXTERNAL;
            c.output.u32MaxFrameCount = 7;
            check("output capacity must cover maximum input frames", instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_INVALID_OUTPUT_MAXFRAMECOUNT);
            c.output.u32MaxFrameCount = 8;
            c.output.pFormat = differentRate.p;
            check("lock rejects mismatched formats", instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_INVALID_CONNECTION_FORMAT);
            c.output.pFormat = stereo.p;
            c.output.pBuffer = c.input.pBuffer + 8;
            check("partial descriptor buffer overlap refused", instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_BUFFERS_OVERLAP);
            c.output.pBuffer = reinterpret_cast<UINT_PTR>(c.destination.data());
            check("matching stereo descriptors lock", instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK);
            check("second lock rejected", instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_APO_LOCKED);
            UINT32 channels = 0;
            HNSTIME latency = -1;
            check("channel count zero latency and unity frame mapping", instance.apo->GetInputChannelCount(&channels) == S_OK && channels == 2 && instance.apo->GetLatency(&latency) == S_OK && latency == 0 && instance.rt->CalcInputFrames(7) == 7 && instance.rt->CalcOutputFrames(7) == 7);
            c.reset();
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool samples = c.outputData.u32BufferFlags == BUFFER_VALID && c.outputData.u32ValidFrameCount == 8;
            for (size_t i = 0; i < 16; ++i) samples &= c.destination[i] == c.source[i] * 0.5f;
            check("interleaved stereo gain correct", samples);
            check("samples beyond valid frame range untouched", c.destination[16] == 13.0f);
            c.reset();
            c.source[1] = std::numeric_limits<float>::infinity();
            c.source[3] = std::numeric_limits<float>::quiet_NaN();
            c.source[5] = -std::numeric_limits<float>::infinity();
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("nonfinite input sanitized without affecting finite samples", c.destination[1] == 0 && c.destination[3] == 0 && c.destination[5] == 0 && c.destination[2] == c.source[2] * 0.5f);
            c.reset();
            c.inputData.u32BufferFlags = BUFFER_SILENT;
            c.inputData.pBuffer = 0;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("silent flag propagated without reading samples", c.outputData.u32BufferFlags == BUFFER_SILENT && c.outputData.u32ValidFrameCount == 8 && c.destination[0] == 13.0f);
            c.reset(); c.inputData.u32BufferFlags = BUFFER_INVALID;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("invalid input cannot publish data", c.invalidOutput() && c.destination[0] == 13.0f);
            c.reset(); c.inputData.u32ValidFrameCount = 9;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("oversized packet rejected without sample writes", c.invalidOutput() && c.destination[0] == 13.0f);
            c.reset(); c.inputData.u32ValidFrameCount = 0;
            c.inputData.pBuffer = c.outputData.pBuffer = 0;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("zero frames publish empty silent output without sample addresses", c.outputData.u32BufferFlags == BUFFER_SILENT
                && c.outputData.u32ValidFrameCount == 0 && c.destination[0] == 13.0f);
            c.reset(); c.inputData.pBuffer += 1;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("misaligned input fails closed", c.invalidOutput());
            c.reset(); c.outputData.pBuffer = c.inputData.pBuffer + 8;
            const float untouched = c.source[2];
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("runtime partial overlap rejected before writes", c.invalidOutput() && c.source[2] == untouched);
            c.reset();
            const auto original = c.source;
            c.outputData.pBuffer = c.inputData.pBuffer;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool inplace = c.outputData.u32BufferFlags == BUFFER_VALID;
            for (size_t i = 0; i < 16; ++i) inplace &= c.source[i] == original[i] * 0.5f;
            check("in-place processing with equal buffer pointers", inplace);
            c.reset();
            APO_CONNECTION_PROPERTY* alias[1]{&c.inputData};
            instance.rt->APOProcess(1, alias, 1, alias);
            check("metadata alias preserves input count and samples", c.inputData.u32ValidFrameCount == 8 && c.inputData.u32BufferFlags == BUFFER_VALID && c.source[0] == -0.1f);
            c.reset(); c.inputData.u32Signature = 0;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("bad input property signature fails closed", c.invalidOutput());
            c.reset(); c.inputData.u32BufferFlags = static_cast<APO_BUFFER_FLAGS>(3);
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("unknown input buffer flags fail closed", c.invalidOutput());
            c.reset(); c.outputData.pBuffer = 0;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("null output sample buffer fails closed", c.invalidOutput());
            c.reset(); c.outputData.u32Signature = 0;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("invalid output descriptor causes no sample write", c.destination[0] == 13.0f);
            c.reset(); instance.rt->APOProcess(0, nullptr, 1, c.outProps);
            check("missing input connection fails closed", c.invalidOutput());
            c.reset(); instance.rt->APOProcess(1, c.inProps, 0, nullptr);
            check("missing output connection safely rejected", c.destination[0] == 13.0f);
            c.reset(); c.inputData.u32Signature = c.outputData.u32Signature = APO_CONNECTION_PROPERTY_V2_SIGNATURE;
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("v2 property base fields supported", c.outputData.u32BufferFlags == BUFFER_VALID && c.destination[0] == -0.1f);
            check("stateless reset preserves locked configuration", instance.apo->Reset() == S_OK);
            check("unlock succeeds once", instance.config->UnlockForProcess() == S_OK && instance.config->UnlockForProcess() == APOERR_ALREADY_UNLOCKED);
            c.reset(); instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("post-unlock processing fails closed", c.invalidOutput());
            c.input.pFormat = c.output.pFormat = mono.p;
            c.reset();
            check("relock can negotiate mono", instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK);
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("mono processes only negotiated channel count", c.destination[7] == c.source[7] * 0.5f && c.destination[8] == 13.0f);
            instance.config->UnlockForProcess();
            c.output.pBuffer = c.input.pBuffer;
            c.reset();
            check("in-place lock allowed when descriptors share buffer", instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK);
            instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("in-place descriptor samples correct", c.source[0] == -0.1f && c.outputData.u32BufferFlags == BUFFER_VALID);
            instance.config->UnlockForProcess();
        }
        {
            Instance neutral;
            neutral.create(factory.p);
            Com<MediaType> stereo; stereo.p = new MediaType;
            Connections c(stereo.p);
            check("empty initialization is explicit neutral default", neutral.apo->Initialize(0, nullptr) == S_OK && neutral.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK);
            neutral.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool same = true;
            for (size_t i = 0; i < 16; ++i) same &= c.source[i] == c.destination[i];
            check("default neutral output exactly preserves finite samples", same);
            neutral.config->UnlockForProcess();
        }
        {
            Instance system;
            system.create(factory.p);
            APOInitSystemEffects data{};
            data.APOInit = {sizeof(data), classId};
            check("standard system effects v1 initializes without private gain payload", system.apo->Initialize(sizeof(data), reinterpret_cast<BYTE*>(&data)) == S_OK);
            HNSTIME latency = -1;
            check("system effects initialization remains zero latency", system.apo->GetLatency(&latency) == S_OK && latency == 0);
        }
        {
            Com<Properties> properties; properties.p = new Properties;
            Com<MediaType> stereo; stereo.p = new MediaType;
            auto initialize = [&](Instance& instance, bool raw, bool discovery)
            {
                if (!instance.apo.p) instance.create(factory.p);
                APOInitSystemEffects2 data{}; data.APOInit = {sizeof(data), classId};
                data.pAPOSystemEffectsProperties = properties.p;
                data.AudioProcessingMode = raw ? AUDIO_SIGNALPROCESSINGMODE_RAW : AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
                data.InitializeForDiscoveryOnly = discovery;
                return instance.apo->Initialize(sizeof(data), reinterpret_cast<BYTE*>(&data));
            };
            Instance system;
            check("system v2 reads fixed effects properties", initialize(system, false, false) == S_OK && properties->reads == 6);
            Connections c(stereo.p);
            check("configured system v2 locks for actual DSP", system.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK);
            properties->gain = 0.75f;
            system.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool quarter = c.outputData.u32BufferFlags == BUFFER_VALID;
            for (size_t i = 0; i < 16; ++i) quarter &= c.destination[i] == c.source[i] * 0.25f;
            check("system property changes cannot mutate locked realtime DSP", quarter && properties->reads == 6);
            Com<IAudioSystemEffects2> effects;
            system.apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&effects.p));
            LPGUID list = nullptr; UINT count = 0;
            check("fixed attenuation discovery reports exact effect", effects->GetEffectsList(&list, &count, nullptr) == S_OK
                && count == 1 && list && list[0] == attenuationEffect);
            CoTaskMemFree(list);
            check("effects list requires both output pointers", effects->GetEffectsList(nullptr, &count, nullptr) == E_POINTER && count == 0);
            system.config->UnlockForProcess();
            Instance raw;
            properties->error = E_ACCESSDENIED;
            const auto reads = properties->reads;
            check("raw v2 remains neutral without consulting effect properties", initialize(raw, true, false) == S_OK && properties->reads == reads);
            c.reset(); raw.config->LockForProcess(1, c.ins, 1, c.outs); raw.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool identical = c.outputData.u32BufferFlags == BUFFER_VALID;
            for (size_t i = 0; i < 16; ++i) identical &= c.destination[i] == c.source[i];
            check("raw path preserves every finite sample", identical);
            Com<IAudioSystemEffects2> rawEffects;
            raw.apo->QueryInterface(__uuidof(IAudioSystemEffects2), reinterpret_cast<void**>(&rawEffects.p));
            list = reinterpret_cast<LPGUID>(1); count = 99;
            check("raw discovery reports empty effect list", rawEffects->GetEffectsList(&list, &count, nullptr) == S_OK && !list && count == 0);
            raw.config->UnlockForProcess();
            Instance unreadable;
            check("unreadable properties fail initialization instead of applying hidden gain", initialize(unreadable, false, false) == E_ACCESSDENIED);
            properties->error = S_OK; properties->type = VT_UI4;
            check("wrong property type rejected and retry remains possible", initialize(unreadable, false, false) == E_INVALIDARG);
            properties->type = VT_R4; properties->gain = std::numeric_limits<float>::quiet_NaN();
            // Retry the same COM instance to prove failed initialization was not committed.
            APOInitSystemEffects2 retry{}; retry.APOInit = {sizeof(retry), classId}; retry.pAPOSystemEffectsProperties = properties.p;
            retry.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            check("nonfinite system property rejected", unreadable.apo->Initialize(sizeof(retry), reinterpret_cast<BYTE*>(&retry)) == E_INVALIDARG);
            properties->gain = 1.01f;
            check("system property cannot amplify", unreadable.apo->Initialize(sizeof(retry), reinterpret_cast<BYTE*>(&retry)) == E_INVALIDARG);
            properties->type = VT_EMPTY;
            check("absent property initializes neutral on same instance", unreadable.apo->Initialize(sizeof(retry), reinterpret_cast<BYTE*>(&retry)) == S_OK);
            properties->type = VT_R4; properties->gain = 0.5f;
            Instance discovery;
            check("discovery-only standard initialization succeeds", initialize(discovery, false, true) == S_OK);
            check("discovery-only object cannot lock for processing", discovery.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_NOT_INITIALIZED);
            Instance legacy; legacy.create(factory.p);
            APOInitSystemEffects v1{}; v1.APOInit = {sizeof(v1), classId}; v1.pAPOSystemEffectsProperties = properties.p;
            check("legacy system v1 can read same attenuation property", legacy.apo->Initialize(sizeof(v1), reinterpret_cast<BYTE*>(&v1)) == S_OK);
            c.reset(); legacy.config->LockForProcess(1, c.ins, 1, c.outs); legacy.rt->APOProcess(1, c.inProps, 1, c.outProps);
            bool half = c.outputData.u32BufferFlags == BUFFER_VALID;
            for (size_t i = 0; i < 16; ++i) half &= c.destination[i] == c.source[i] * 0.5f;
            check("legacy system v1 property drives actual attenuation", half);
            legacy.config->UnlockForProcess();
        }
        {
            Com<IPropertyStore> store;
            check("Windows creates real memory effect property store", PSCreateMemoryPropertyStore(__uuidof(IPropertyStore), reinterpret_cast<void**>(&store.p)) == S_OK);
            if (store.p)
            {
                PROPVARIANT value{}; PropVariantInit(&value); value.vt = VT_R4; value.fltVal = 0.25f;
                check("Windows property producer stores linear attenuation", store->SetValue(attenuationProperty, value) == S_OK);
                Instance system; system.create(factory.p);
                APOInitSystemEffects2 init{}; init.APOInit = {sizeof(init), classId};
                init.pAPOSystemEffectsProperties = store.p; init.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
                check("actual Windows property store initializes system APO", system.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK);
                // Release the producer before processing: the APO retains only scalar configuration.
                store.p->Release(); store.p = nullptr;
                Com<MediaType> format; format.p = new MediaType;
                Connections c(format.p);
                const auto locked = system.config->LockForProcess(1, c.ins, 1, c.outs);
                system.rt->APOProcess(1, c.inProps, 1, c.outProps);
                bool attenuated = locked == S_OK && c.outputData.u32BufferFlags == BUFFER_VALID;
                for (size_t i = 0; i < 16; ++i) attenuated &= c.destination[i] == c.source[i] * 0.25f;
                check("real Windows property producer drives DSP after producer release", attenuated);
                system.config->UnlockForProcess();
            }
        }
        {
            Instance zero;
            zero.create(factory.p);
            GainInitialization init;
            init.gain = 0;
            Com<MediaType> stereo; stereo.p = new MediaType;
            Connections c(stereo.p);
            zero.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init));
            zero.config->LockForProcess(1, c.ins, 1, c.outs);
            zero.rt->APOProcess(1, c.inProps, 1, c.outProps);
            check("zero gain explicitly marks output silent", c.outputData.u32BufferFlags == BUFFER_SILENT && c.outputData.u32ValidFrameCount == 8);
            zero.config->UnlockForProcess();
        }
        {
            Instance trim;
            trim.create(factory.p);
            GainInitialization init;
            init.gain = .75f;
            Com<MediaType> mono;
            mono.p = new MediaType(1);
            Connections c(mono.p);
            bool exact = trim.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK
                && trim.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
            constexpr std::array<uint32_t, 7> input{0x3f777777u, 0x80000000u, 0x007fffffu, 0x7f800001u,
                0x807fffffu, 0xbf777777u, 0xff800000u};
            const auto saved = _mm_getcsr();
            for (const unsigned mode : {0u, 0x0040u, 0x8000u, 0x8040u})
                for (const unsigned rounding : {_MM_ROUND_NEAREST, _MM_ROUND_DOWN, _MM_ROUND_UP, _MM_ROUND_TOWARD_ZERO})
                    for (const bool inPlace : {false, true})
                    {
                        c.reset();
                        c.inputData.u32ValidFrameCount = UINT32(input.size());
                        if (inPlace) c.outputData.pBuffer = c.inputData.pBuffer;
                        const auto& written = inPlace ? c.source : c.destination;
                        const float sentinel = written[input.size()];
                        const unsigned csr = ((saved | 0x1f80u) & ~(0x807fu | _MM_ROUND_MASK)) | mode | rounding;
                        std::array<uint32_t, input.size()> expected;
                        _mm_setcsr(csr);
                        for (size_t i = 0; i < input.size(); ++i)
                        {
                            c.source[i] = std::bit_cast<float>(input[i]);
                            const auto value = (input[i] & 0x7f800000u) == 0x7f800000u ? 0.f : c.source[i];
                            expected[i] = std::bit_cast<uint32_t>(_mm_cvtss_f32(_mm_mul_ss(_mm_set_ss(value), _mm_set_ss(init.gain))));
                        }
                        _mm_setcsr(csr);
                        trim.rt->APOProcess(1, c.inProps, 1, c.outProps);
                        const auto after = _mm_getcsr();
                        _mm_setcsr(saved);
                        exact &= after == csr && c.outputData.u32ValidFrameCount == input.size()
                            && c.outputData.u32BufferFlags == BUFFER_VALID && written[input.size()] == sentinel;
                        for (size_t i = 0; i < input.size(); ++i)
                            exact &= std::bit_cast<uint32_t>(written[i]) == expected[i];
                    }
            check("plain trim preserves scalar float results and host mode across partial SIMD groups", exact);
            trim.config->UnlockForProcess();
        }
        for (const auto channels : {1u, 2u})
        {
            Instance instance;
            if (!instance.create(factory.p)) return 6;
            Com<MediaType> legacy, specified, unspecified, otherRate;
            legacy.p = new MediaType(channels); specified.p = new MediaType(channels);
            unspecified.p = new MediaType(channels); otherRate.p = new MediaType(channels, 44100);
            legacy->wave.Format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            legacy->wave.Format.cbSize = 0;
            legacy->format.dwChannelMask = 0;
            unspecified->wave.dwChannelMask = unspecified->format.dwChannelMask = 0;
            check("legacy Float32 and explicit mono or stereo negotiate both ways without returning a substitute",
                instance.apo->Initialize(0, nullptr) == S_OK
                && instance.apo->IsInputFormatSupported(specified.p, legacy.p, nullptr) == S_OK
                && instance.apo->IsOutputFormatSupported(legacy.p, specified.p, nullptr) == S_OK);
            for (const bool legacyInput : {false, true})
            {
                Connections c(legacyInput ? legacy.p : specified.p);
                c.output.pFormat = legacyInput ? specified.p : legacy.p;
                const bool locked = instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
                bool copied = locked;
                if (locked)
                {
                    instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                    copied = c.outputData.u32BufferFlags == BUFFER_VALID && c.outputData.u32ValidFrameCount == 8
                        && std::memcmp(c.source.data(), c.destination.data(), 8 * channels * sizeof(float)) == 0;
                    copied &= instance.config->UnlockForProcess() == S_OK;
                }
                check("mixed Float32 descriptors lock and preserve the samples and channel order", copied);
            }
            check("descriptor compatibility does not infer an extensible zero mask or change the sample rate",
                instance.apo->IsOutputFormatSupported(specified.p, unspecified.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED
                && instance.apo->IsOutputFormatSupported(legacy.p, otherRate.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
        }
        struct SpeakerLayout { UINT32 channels; DWORD mask; };
        constexpr SpeakerLayout layouts[] = {
            {3, KSAUDIO_SPEAKER_2POINT1}, {3, KSAUDIO_SPEAKER_3POINT0},
            {4, KSAUDIO_SPEAKER_3POINT1}, {4, KSAUDIO_SPEAKER_QUAD}, {4, KSAUDIO_SPEAKER_SURROUND},
            {5, KSAUDIO_SPEAKER_5POINT0}, {5, 0x3b}, {5, 0x607}, // 4.1 quad and 5.0 side
            {6, KSAUDIO_SPEAKER_5POINT1}, {6, KSAUDIO_SPEAKER_5POINT1_SURROUND},
            {7, KSAUDIO_SPEAKER_7POINT0}, {7, 0x70f}, // 6.1 with back center
            {8, KSAUDIO_SPEAKER_7POINT1_WIDE}, {8, KSAUDIO_SPEAKER_7POINT1_SURROUND}
        };
        for (const auto [channels, mask] : layouts)
        {
            Com<MediaType> format; format.p = new MediaType(channels, 48000, mask);
            Com<MediaType> invalid; invalid.p = new MediaType(channels, 48000, mask | SPEAKER_TOP_CENTER);
            enum class Scenario { eq, trimmed, raw };
            for (auto scenario : {Scenario::eq, Scenario::trimmed, Scenario::raw})
            {
                const bool raw = scenario == Scenario::raw, trimmed = scenario != Scenario::eq;
                Instance instance;
                if (!instance.create(factory.p)) return 6;
                Com<Properties> store; store.p = new Properties;
                store->eqType = VT_BLOB; store->eqState = eqPayload();
                if (raw) { store->limiterType = VT_BLOB; store->limiterState = limiterPayload(); }
                if (trimmed)
                {
                    store->crossfeedType = VT_BLOB; store->crossfeedState = crossfeedPayload(0, -3);
                    store->stereoFieldType = VT_BLOB; store->stereoFieldState = stereoFieldPayload(100, -4);
                }
                APOInitSystemEffects2 init{}; init.APOInit = {sizeof(init), classId};
                init.AudioProcessingMode = raw ? AUDIO_SIGNALPROCESSINGMODE_RAW : AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
                init.pAPOSystemEffectsProperties = store.p;
                const bool initialized = instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK;
                check("surround negotiation admits an exact known layout without channel or mask conversion",
                    initialized && instance.apo->IsInputFormatSupported(format.p, format.p, nullptr) == S_OK
                    && instance.apo->IsOutputFormatSupported(nullptr, invalid.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED);
                Connections c(format.p);
                constexpr UINT32 frames = 32;
                alignas(16) std::array<float, frames * 8> input{}, output{};
                c.input.pBuffer = reinterpret_cast<UINT_PTR>(input.data());
                c.output.pBuffer = reinterpret_cast<UINT_PTR>(output.data());
                c.input.u32MaxFrameCount = c.output.u32MaxFrameCount = frames;
                c.inputData.pBuffer = c.input.pBuffer; c.outputData.pBuffer = c.output.pBuffer;
                c.inputData.u32ValidFrameCount = frames;
                for (UINT32 ch = 0; ch < channels; ++ch)
                    input[size_t(ch) * channels + ch] = float(ch + 1u) / 16.f;
                input[channels] = -0.f;
                input[channels * (frames - 1u)] = std::numeric_limits<float>::denorm_min();
                const auto locked = instance.config->LockForProcess(1, c.ins, 1, c.outs);
                UINT32 actualChannels = 0;
                bool correct = locked == S_OK && instance.apo->GetInputChannelCount(&actualChannels) == S_OK && actualChannels == channels;
                if (correct)
                {
                    HNSTIME latency = -1;
                    instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                    correct = c.outputData.u32BufferFlags == BUFFER_VALID && c.outputData.u32ValidFrameCount == frames
                        && instance.apo->GetLatency(&latency) == S_OK && latency == 0;
                    const double crossfeedGain = std::pow(10., -3. / 20.);
                    const double widthGain = std::pow(10., -4. / 20.);
                    for (UINT32 ch = 0; ch < channels; ++ch)
                    {
                        BellOracle reference(48000);
                        for (UINT32 frame = 0; frame < frames; ++frame)
                        {
                            const auto i = size_t(frame) * channels + ch;
                            if (raw) correct &= std::bit_cast<uint32_t>(input[i]) == std::bit_cast<uint32_t>(output[i]);
                            else
                            {
                                auto expected = static_cast<float>(reference.tick(double(input[i]) * .25));
                                if (trimmed) expected = static_cast<float>(static_cast<float>(expected * crossfeedGain) * widthGain);
                                correct &= std::abs(output[i] - expected) < 2.e-7f;
                            }
                        }
                    }
                    correct &= instance.apo->Reset() == S_OK;
                    c.outputData.pBuffer = c.inputData.pBuffer;
                    instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                    correct &= std::memcmp(input.data(), output.data(), frames * channels * sizeof(float)) == 0;
                    instance.config->UnlockForProcess();
                }
                check(raw ? "RAW surround copies samples exactly through separate and in-place buffers"
                          : trimmed ? "surround trim-only profiles preserve every channel and introduce no delay"
                                    : "surround EQ and attenuation keep each channel independent through reset and in-place processing",
                    correct && store->reads == (raw ? 0u : 6u));
            }
        }
        for (const auto [channels, mask] : layouts)
        {
            constexpr UINT32 delay = 144, frames = 256;
            Com<MediaType> format; format.p = new MediaType(channels, 48000, mask);
            Com<Properties> store; store.p = new Properties;
            store->gain = 0.5f; store->limiterType = VT_BLOB; store->limiterState = limiterPayload(0, 100);
            Instance instance;
            if (!instance.create(factory.p)) return 6;
            APOInitSystemEffects2 init{}; init.APOInit = {sizeof(init), classId};
            init.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            init.pAPOSystemEffectsProperties = store.p;
            Connections c(format.p);
            alignas(16) std::array<float, frames * 8> input{}, output{};
            c.input.pBuffer = c.inputData.pBuffer = reinterpret_cast<UINT_PTR>(input.data());
            c.output.pBuffer = c.outputData.pBuffer = reinterpret_cast<UINT_PTR>(output.data());
            c.input.u32MaxFrameCount = c.output.u32MaxFrameCount = c.inputData.u32ValidFrameCount = frames;
            const auto loudChannel = (mask & SPEAKER_LOW_FREQUENCY)
                ? static_cast<UINT32>(std::popcount(mask & (SPEAKER_LOW_FREQUENCY - 1u))) : channels - 1;
            const auto invalidChannel = (loudChannel + 1) % channels;
            const auto sample = [loudChannel](UINT32 ch) { return ch == loudChannel ? -2.f : float(ch + 1) / 8.f; };
            const auto refill = [&]
            {
                for (UINT32 i = 0; i < frames; ++i)
                    for (UINT32 ch = 0; ch < channels; ++ch) input[size_t(i) * channels + ch] = sample(ch) * 2.f;
                input[channels + invalidChannel] = std::numeric_limits<float>::quiet_NaN();
            };
            refill();
            REFERENCE_TIME latency = 0;
            bool correct = instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK
                && instance.apo->IsInputFormatSupported(format.p, format.p, nullptr) == S_OK
                && instance.config->LockForProcess(1, c.ins, 1, c.outs) == S_OK;
            if (correct)
            {
                correct = instance.apo->GetLatency(&latency) == S_OK && latency == 30000;
                instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                const auto first = output;
                correct &= c.outputData.u32BufferFlags == BUFFER_VALID && c.outputData.u32ValidFrameCount == frames;
                for (UINT32 i = 0; i < frames; ++i)
                    for (UINT32 ch = 0; ch < channels; ++ch)
                        correct &= output[size_t(i) * channels + ch] ==
                            (i < delay || (i == delay + 1 && ch == invalidChannel)
                                ? 0.f : sample(ch) * 0.5f);
                c.inputData.u32BufferFlags = BUFFER_SILENT;
                c.inputData.pBuffer = 0;
                instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                correct &= c.outputData.u32BufferFlags == BUFFER_VALID;
                for (UINT32 i = 0; i < frames; ++i)
                    for (UINT32 ch = 0; ch < channels; ++ch)
                        correct &= output[size_t(i) * channels + ch] == (i < delay ? sample(ch) * 0.5f : 0.f);
                correct &= instance.apo->Reset() == S_OK;
                c.inputData.u32BufferFlags = BUFFER_VALID;
                c.inputData.pBuffer = c.outputData.pBuffer = c.input.pBuffer;
                instance.rt->APOProcess(1, c.inProps, 1, c.outProps);
                correct &= std::memcmp(first.data(), input.data(), frames * channels * sizeof(float)) == 0;
                correct &= instance.config->UnlockForProcess() == S_OK;
            }
            check("surround trim and limiter sanitize samples, link channels and retain 3 ms latency and silent tail", correct);
        }
        {
            Instance instance;
            if (!instance.create(factory.p)) return 6;
            Com<MediaType> quad, surround;
            quad.p = new MediaType(4, 48000, KSAUDIO_SPEAKER_QUAD);
            surround.p = new MediaType(4, 48000, KSAUDIO_SPEAKER_SURROUND);
            Connections c(quad.p);
            c.output.pFormat = surround.p;
            check("two individually supported four-channel layouts cannot be remapped by APO",
                instance.apo->Initialize(0, nullptr) == S_OK
                && instance.apo->IsInputFormatSupported(nullptr, quad.p, nullptr) == S_OK
                && instance.apo->IsOutputFormatSupported(nullptr, surround.p, nullptr) == S_OK
                && instance.apo->IsOutputFormatSupported(quad.p, surround.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED
                && instance.config->LockForProcess(1, c.ins, 1, c.outs) == APOERR_INVALID_CONNECTION_FORMAT);
        }
        {
            Instance instance;
            if (!instance.create(factory.p)) return 6;
            Com<Properties> store; store.p = new Properties;
            store->crossfeedType = VT_BLOB; store->crossfeedState = crossfeedPayload();
            APOInitSystemEffects2 init{}; init.APOInit = {sizeof(init), classId};
            init.AudioProcessingMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT; init.pAPOSystemEffectsProperties = store.p;
            const bool configured = instance.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK;
            bool rejected = configured;
            for (const auto [channels, mask] : layouts)
            {
                Com<MediaType> format; format.p = new MediaType(channels, 48000, mask);
                Connections c(format.p);
                const auto status = instance.config->LockForProcess(1, c.ins, 1, c.outs);
                if (status == S_OK) instance.config->UnlockForProcess();
                rejected &= status == APOERR_INVALID_CONNECTION_FORMAT
                    && instance.apo->IsInputFormatSupported(nullptr, format.p, nullptr) == APOERR_FORMAT_NOT_SUPPORTED;
            }
            check("active crossfeed rejects each multichannel layout at negotiation and at lock", rejected);
        }
        for (UINT32 rate:{44100u,48000u,88200u,96000u,176400u,192000u,384000u}) for (UINT32 channels:{1u,2u})
        {
            Com<IPropertyStore> store;
            const bool produced=PSCreateMemoryPropertyStore(__uuidof(IPropertyStore),reinterpret_cast<void**>(&store.p))==S_OK;
            check("real Windows EQ property producer creates",produced); if(!produced)continue;
            auto bytes=eqPayload(); PROPVARIANT value{}; value.vt=VT_BLOB;
            value.blob.cbSize=static_cast<ULONG>(bytes.size()); value.blob.pBlobData=bytes.data();
            check("real Windows producer stores EQP1 blob",store->SetValue(eqProperty,value)==S_OK);
            Instance tone;tone.create(factory.p);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};
            init.pAPOSystemEffectsProperties=store.p;init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            check("EQ property initializes actual APO",tone.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK);
            store.p->Release();store.p=nullptr;
            Com<MediaType> format;format.p=new MediaType(channels,rate);Connections c(format.p);
            check("EQ negotiated rate and channels lock",tone.config->LockForProcess(1,c.ins,1,c.outs)==S_OK);
            c.reset(); c.inputData.u32BufferFlags=BUFFER_SILENT; c.inputData.pBuffer=0;
            tone.rt->APOProcess(1,c.inProps,1,c.outProps);
            check("fresh EQ publishes initialized silent samples before processing any programme",c.outputData.u32BufferFlags==BUFFER_SILENT
                &&c.outputData.u32ValidFrameCount==8
                &&std::all_of(c.destination.begin(),c.destination.begin()+8*channels,[](float v){return v==0;}));
            BellOracle oracle[2]{BellOracle(rate),BellOracle(rate)};
            double error=0;bool tail=false,valid=true;UINT32 at=0,block=0;
            const UINT32 counts[]{1,7,8,2,5};
            while(at<256)
            {
                const bool silent=at>=64;
                const UINT32 count=std::min({counts[block++%5],256-at,silent?256-at:64-at});
                c.reset();c.inputData.u32ValidFrameCount=count;
                c.inputData.u32BufferFlags=silent?BUFFER_SILENT:BUFFER_VALID;
                if(silent)c.inputData.pBuffer=0;
                for(UINT32 n=0;n<count;++n)for(UINT32 ch=0;ch<channels;++ch)
                    c.source[n*channels+ch]=float((ch?-.04:.05)*std::sin(.27*(at+n))+(at+n==0?.1:0));
                const auto csr=_mm_getcsr();tone.rt->APOProcess(1,c.inProps,1,c.outProps);
                valid &= _mm_getcsr()==csr && c.outputData.u32ValidFrameCount==count;
                for(UINT32 n=0;n<count;++n)for(UINT32 ch=0;ch<channels;++ch)
                {
                    const double expected=oracle[ch].tick(silent?0:c.source[n*channels+ch]);
                    error=std::max(error,std::abs(c.destination[n*channels+ch]-expected));
                    tail |= silent&&c.outputData.u32BufferFlags==BUFFER_VALID&&std::abs(c.destination[n*channels+ch])>1e-8;
                    valid &= std::isfinite(c.destination[n*channels+ch]);
                }
                at+=count;
            }
            check("native EQ matches independent DF1 through variable blocks and silent tail",valid&&tail&&error<2e-7);
            if ((rate == 48000 || rate == 384000) && channels == 2)
            {
                c.reset();
                c.inputData.u32BufferFlags = BUFFER_SILENT;
                c.inputData.pBuffer = 0;
                for (int blockIndex = 0; blockIndex < 8192; ++blockIndex)
                    tone.rt->APOProcess(1, c.inProps, 1, c.outProps);
                c.destination.fill(13.f);
                tone.rt->APOProcess(1, c.inProps, 1, c.outProps);
                const bool silent = c.outputData.u32BufferFlags == BUFFER_SILENT && c.outputData.u32ValidFrameCount == 8
                    && std::all_of(c.destination.begin(), c.destination.begin() + 16, [](float v) { return v == 0; });
                c.reset();
                tone.rt->APOProcess(1, c.inProps, 1, c.outProps);
                BellOracle fresh[2]{BellOracle(rate), BellOracle(rate)};
                double resumedError = 0;
                for (UINT32 n = 0; n < 8; ++n)
                    for (UINT32 ch = 0; ch < 2; ++ch)
                        resumedError = std::max(resumedError, std::abs(c.destination[n * 2 + ch] - fresh[ch].tick(c.source[n * 2 + ch])));
                check("settled EQ silence writes zeros and the next programme resumes with the original response",
                    silent && c.outputData.u32BufferFlags == BUFFER_VALID && resumedError < 2e-7);
            }
            check("EQ Reset keeps connection and clears IIR tail",tone.apo->Reset()==S_OK);
            c.reset();c.inputData.u32BufferFlags=BUFFER_SILENT;c.inputData.pBuffer=0;
            tone.rt->APOProcess(1,c.inProps,1,c.outProps);
            check("reset EQ silence has no residual tail and no silent pointer read",c.outputData.u32BufferFlags==BUFFER_SILENT
                &&std::all_of(c.destination.begin(),c.destination.begin()+8*channels,[](float v){return v==0;}));
            tone.config->UnlockForProcess();c.output.pBuffer=c.input.pBuffer;c.reset();
            check("native EQ relocks for in-place processing",tone.config->LockForProcess(1,c.ins,1,c.outs)==S_OK);
            BellOracle fresh[2]{BellOracle(rate),BellOracle(rate)};double inplaceError=0;
            std::array<float,32> original=c.source;
            tone.rt->APOProcess(1,c.inProps,1,c.outProps);
            for(UINT32 n=0;n<8;++n)for(UINT32 ch=0;ch<channels;++ch)
                inplaceError=std::max(inplaceError,std::abs(c.source[n*channels+ch]-fresh[ch].tick(original[n*channels+ch])));
            check("native EQ in-place and stopped relock restart histories",inplaceError<2e-7);
            Com<IAudioSystemEffects2> effects;tone.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));
            LPGUID list=nullptr;UINT count=0;HNSTIME latency=-1;
            check("EQ discovery reports EQ effect and zero added algorithm latency",effects->GetEffectsList(&list,&count,nullptr)==S_OK
                &&count==1&&list&&list[0]==eqEffect&&tone.apo->GetLatency(&latency)==S_OK&&latency==0);
            CoTaskMemFree(list);tone.config->UnlockForProcess();
        }
        {
            Com<Properties> properties;properties.p=new Properties;properties->eqType=VT_BLOB;properties->eqState=eqPayload();
            Instance fixed;fixed.create(factory.p);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};
            init.pAPOSystemEffectsProperties=properties.p;init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            check("gain and EQ are captured atomically",fixed.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK&&properties->reads==6);
            properties->eqState.clear();properties->eqError=E_ACCESSDENIED;properties->gain=1;
            Com<MediaType> format;format.p=new MediaType;Connections c(format.p);
            fixed.config->LockForProcess(1,c.ins,1,c.outs);BellOracle expected[2]{BellOracle(48000),BellOracle(48000)};
            fixed.rt->APOProcess(1,c.inProps,1,c.outProps);double error=0;
            for(UINT32 n=0;n<8;++n)for(UINT32 ch=0;ch<2;++ch)
                error=std::max(error,std::abs(c.destination[n*2+ch]-expected[ch].tick(c.source[n*2+ch]*.25)));
            check("no property reads or live mutation from locked EQ processing",error<2e-7&&properties->reads==6);
            c.reset();c.source[0]=std::numeric_limits<float>::quiet_NaN();fixed.rt->APOProcess(1,c.inProps,1,c.outProps);
            double otherError=0;
            for(UINT32 n=0;n<8;++n)otherError=std::max(otherError,std::abs(c.destination[n*2+1]-expected[1].tick(c.source[n*2+1]*.25)));
            check("EQ nonfinite input clears affected channel without poisoning stereo history",c.destination[0]==0&&otherError<2e-7
                &&std::all_of(c.destination.begin(),c.destination.begin()+16,[](float v){return std::isfinite(v);}));
            Com<IAudioSystemEffects2> effects;fixed.apo->QueryInterface(__uuidof(IAudioSystemEffects2),reinterpret_cast<void**>(&effects.p));
            LPGUID list=nullptr;UINT count=0;
            check("combined effect discovery preserves attenuation and EQ identities",effects->GetEffectsList(&list,&count,nullptr)==S_OK
                &&count==2&&list&&list[0]==attenuationEffect&&list[1]==eqEffect);CoTaskMemFree(list);
            fixed.config->UnlockForProcess();
        }
        for(int invalid=0;invalid<6;++invalid)
        {
            Com<Properties> properties;properties.p=new Properties;properties->eqType=VT_BLOB;properties->eqState=eqPayload();
            if(invalid==0)properties->eqState.clear();
            if(invalid==1)properties->eqState.pop_back();
            if(invalid==2)properties->eqState[3]='2';
            if(invalid==3)properties->eqType=VT_R4;
            if(invalid==4)properties->eqError=E_ACCESSDENIED;
            if(invalid==5){properties->eqState[4]=0;properties->eqState[5]=0;properties->eqState[6]=0xc0;properties->eqState[7]=0x7f;}
            Instance bad;bad.create(factory.p);APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};
            init.pAPOSystemEffectsProperties=properties.p;init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
            check("bad EQ property fails before committing instance",FAILED(bad.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))));
            properties->eqState=eqPayload();properties->eqType=VT_BLOB;properties->eqError=S_OK;
            check("failed EQ initialization permits corrected retry",bad.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK);
        }
        for(bool raw:{false,true})
        {
            Instance neutral;neutral.create(factory.p);
            Com<Properties> properties;properties.p=new Properties;properties->eqType=VT_BLOB;properties->eqState=eqPayload();
            properties->error=E_ACCESSDENIED;properties->eqError=E_ACCESSDENIED;
            APOInitSystemEffects2 init{};init.APOInit={sizeof(init),classId};init.pAPOSystemEffectsProperties=properties.p;
            init.AudioProcessingMode=AUDIO_SIGNALPROCESSINGMODE_RAW;
            check("neutral or RAW initialization",raw?neutral.apo->Initialize(sizeof(init),reinterpret_cast<BYTE*>(&init))==S_OK:neutral.apo->Initialize(0,nullptr)==S_OK);
            Com<MediaType> format;format.p=new MediaType;Connections c(format.p);
            neutral.config->LockForProcess(1,c.ins,1,c.outs);
            const auto saved=_mm_getcsr();_mm_setcsr(saved&~0x8040u);const auto expectedCsr=_mm_getcsr();
            c.source[0]=std::bit_cast<float>(uint32_t(1));c.source[1]=std::bit_cast<float>(uint32_t(0x80000001));
            neutral.rt->APOProcess(1,c.inProps,1,c.outProps);
            check("neutral finite subnormal samples and host CSR preserved",std::bit_cast<uint32_t>(c.destination[0])==1
                &&std::bit_cast<uint32_t>(c.destination[1])==0x80000001&&_mm_getcsr()==expectedCsr&&properties->reads==0);
            _mm_setcsr(saved);
            bool exact = true;
            constexpr std::array<uint32_t, 8> patterns{0x00000001u, 0x80000001u, 0x007fffffu, 0x807fffffu,
                0x80000000u, 0x3f000000u, 0x7f800000u, 0x7fc00000u};
            for (const unsigned mode : {0u, 0x0040u, 0x8000u, 0x8040u})
                for (const bool inPlace : {false, true})
                {
                    c.reset();
                    for (size_t i = 0; i < patterns.size(); ++i) c.source[i] = std::bit_cast<float>(patterns[i]);
                    if (inPlace) c.outputData.pBuffer = c.inputData.pBuffer;
                    const auto& output = inPlace ? c.source : c.destination;
                    const auto sentinel = output[16];
                    const auto hostCsr = ((saved | 0x1f80u) & ~0x807fu) | mode;
                    _mm_setcsr(hostCsr);
                    neutral.rt->APOProcess(1, c.inProps, 1, c.outProps);
                    const auto afterCsr = _mm_getcsr();
                    _mm_setcsr(saved);
                    exact &= afterCsr == hostCsr && c.outputData.u32BufferFlags == BUFFER_VALID
                        && c.outputData.u32ValidFrameCount == 8 && output[16] == sentinel;
                    for (size_t i = 0; i < patterns.size(); ++i)
                        exact &= std::bit_cast<uint32_t>(output[i]) == (i < 6 ? patterns[i] : 0u);
                }
            check(raw ? "RAW preserves finite sample bits and host CSR in all FTZ and DAZ modes"
                      : "neutral DEFAULT preserves finite sample bits and host CSR in all FTZ and DAZ modes", exact);
            neutral.config->UnlockForProcess();
        }
        checkCapx(factory.p,check);
        checkOrderedCapx(factory.p,check);
        checkOutputAttenuationCapx(factory.p,check);
        checkCrossfeed(factory.p,check);
        checkStereoField(factory.p,check);
        checkPeakLimiter(factory.p,check);
        checkChannelAlignment(factory.p,check);
        if(profile.provided)checkProfile(factory.p,decodedProfileBytes,profileSettings,check,profile);
        // Keep the server lock after factory destruction to test independent lifetime accounting.
    }
    check("server lock keeps DLL loaded after all COM instances released", canUnload() == S_FALSE);
    {
        Com<IClassFactory> factory;
        getClass(classId, __uuidof(IClassFactory), reinterpret_cast<void**>(&factory.p));
        check("server lock released independently", factory->LockServer(FALSE) == S_OK);
    }
    check("all objects released permits DLL unload", canUnload() == S_OK);
    FreeLibrary(module);
    return writeResults(std::filesystem::path(argv[2]),check,profile);
}
