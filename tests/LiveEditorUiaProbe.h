#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <UIAutomation.h>
#include <juce_core/juce_core.h>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <utility>

namespace aura
{
namespace liveEditorUiaDetail
{
template <class T> class ComPtr
{
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(ComPtr&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept
    { if (this != &other) { reset(); value = std::exchange(other.value, nullptr); } return *this; }
    T* get() const noexcept { return value; }
    T* operator->() const noexcept { return value; }
    T** put() noexcept { reset(); return &value; }
    explicit operator bool() const noexcept { return value != nullptr; }
private:
    void reset() noexcept { if (value) { value->Release(); value = nullptr; } }
    T* value = nullptr;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
};
struct Bstr
{
    BSTR value = nullptr;
    ~Bstr() { SysFreeString(value); }
    juce::String text() const { return value ? juce::String(value, int(SysStringLen(value))) : juce::String(); }
};
struct Apartment
{
    // S_FALSE also adds a reference. Changed mode preserves an existing STA;
    // it neither grants us a reference nor permits us to uninitialise it.
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    bool usable() const noexcept { return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE; }
};
struct ProcessHandle
{
    HANDLE value = nullptr;
    ~ProcessHandle() { if (value) CloseHandle(value); }
};
inline juce::String hex(uint64_t value) { return "0x" + juce::String::toHexString(juce::int64(value)); }
inline void hr(juce::DynamicObject& object, const char* name, HRESULT value)
{ object.setProperty(name, "0x" + juce::String::toHexString(juce::uint32(value)).paddedLeft('0',8)); }
inline void number(juce::DynamicObject& object, const char* name, double value)
{ object.setProperty(name, std::isfinite(value) ? juce::var(value) : juce::var("non-finite")); }
}

// Invoke on the caller's owned MTA diagnostic thread, while its GUI thread
// continues pumping messages and retaining the exact worker/editor lifetime.
// Never invokes a worker command, switches desktop, sets focus or saves state.
// UIA RPC timeouts are configured per client; they are not a hard deadline on
// every OS/COM implementation. Caller must retain/join the thread on completion.
enum class BuiltinProbeControl { trimGain, warmthDrive, graphicEqPreamp, parametricEqBell2,
    parametricEqBell2Gain, parametricEqRestore, spectralDetails, spectralFocusGain, spectralDepth, toneBody, stageWidth, bassWeight };

inline juce::var probeBuiltinEditorValue(HWND exactEditorSurface, DWORD expectedWorkerPid, double wanted,
                                         BuiltinProbeControl control = BuiltinProbeControl::trimGain, bool verifyOnly = false)
{
    using namespace liveEditorUiaDetail;
    const auto drive = control == BuiltinProbeControl::warmthDrive;
    const auto body = control == BuiltinProbeControl::toneBody;
    const auto width = control == BuiltinProbeControl::stageWidth;
    const auto weight = control == BuiltinProbeControl::bassWeight;
    const auto preamp = control == BuiltinProbeControl::graphicEqPreamp;
    const auto bell = control == BuiltinProbeControl::parametricEqBell2Gain;
    const auto selectBand = control == BuiltinProbeControl::parametricEqBell2;
    const auto restore = control == BuiltinProbeControl::parametricEqRestore;
    const auto details = control == BuiltinProbeControl::spectralDetails;
    const auto focus = control == BuiltinProbeControl::spectralFocusGain;
    const auto depth = control == BuiltinProbeControl::spectralDepth;
    const auto invoke = selectBand || restore || details;
    const auto* title = weight ? L"低频量感 / Bass Weight" : width ? L"横向声场 / Stage Width" : body ? L"厚度" : details ? L"精细调音 · 已调整" : focus ? L"敏感度 / dB" : depth ? L"削减深度"
        : selectBand ? L"选择频段 3" : restore ? L"将五段均衡恢复到已应用的调音" : bell ? L"Bell 2 (dB)"
        : preamp ? L"\u66F2\u7EBF\u524D\u7EA7 / dB" : drive ? L"Drive" : L"Gain (dB)";
    const double lower = weight || width || body ? -1.0 : depth ? 0.0 : bell || focus ? -12.0 : preamp ? -24.0 : drive ? 1.0 : -60.0;
    const double upper = weight || depth || body || width ? 1.0 : bell || focus ? 12.0 : preamp ? 0.0 : drive ? 8.0 : 18.0;
    const auto roleId = invoke ? UIA_ButtonControlTypeId : UIA_SliderControlTypeId;
    auto* report = new juce::DynamicObject(); juce::var result(report);
    report->setProperty("passed", false); report->setProperty("verified", false);
    report->setProperty("writeAttempted", false); report->setProperty("valueWritten", false);
    report->setProperty("valueChanged", false); report->setProperty("matchCount", 0);
    report->setProperty("editorHwnd", hex(uint64_t(reinterpret_cast<uintptr_t>(exactEditorSurface))));
    report->setProperty("expectedWorkerPid", juce::int64(expectedWorkerPid)); number(*report,"wanted",wanted);
    report->setProperty("pattern", invoke ? "Invoke" : "RangeValue");
    report->setProperty("control", juce::String(title));
    report->setProperty("scope", "Exact worker HWND descendant accessibility value operation only; saved processor state, audio and lifecycle acceptance belong to the caller.");
    const auto began = GetTickCount64();
    const auto fail = [&](const juce::String& reason)
    {
        report->setProperty("error", reason); report->setProperty("elapsedMs", juce::int64(GetTickCount64()-began));
        return result;
    };
    if (!expectedWorkerPid || (weight && !verifyOnly) || (invoke ? verifyOnly : !std::isfinite(wanted) || wanted < lower || wanted > upper))
        return fail("Explicit worker PID and a finite target in the control's supported range are required.");
    DWORD actualPid = 0;
    const DWORD windowThread = IsWindow(exactEditorSurface) ? GetWindowThreadProcessId(exactEditorSurface,&actualPid) : 0;
    report->setProperty("editorPidBefore", juce::int64(actualPid)); report->setProperty("editorThreadId", juce::int64(windowThread));
    if (!windowThread || actualPid != expectedWorkerPid) return fail("Exact editor HWND ownership was not verified.");
    const HWND initialParent = GetParent(exactEditorSurface);
    report->setProperty("editorParent", hex(uint64_t(reinterpret_cast<uintptr_t>(initialParent))));
    report->setProperty("editorVisible", bool(IsWindowVisible(exactEditorSurface)));
    wchar_t editorClass[128]{}; GetClassNameW(exactEditorSurface,editorClass,int(std::size(editorClass)));
    report->setProperty("editorClass", juce::String(editorClass));
    ProcessHandle worker{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,FALSE,expectedWorkerPid)};
    if (!worker.value) { report->setProperty("openProcessError",juce::int64(GetLastError())); return fail("Cannot retain the exact editor worker."); }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(worker.value,&created,&exited,&kernel,&user))
    { report->setProperty("processTimesError",juce::int64(GetLastError())); return fail("Worker creation identity unavailable."); }
    const uint64_t creation = (uint64_t(created.dwHighDateTime)<<32) | created.dwLowDateTime;
    report->setProperty("workerCreated", juce::String(juce::int64(creation)));
    const auto owned = [&]
    {
        DWORD pid = 0;
        return WaitForSingleObject(worker.value,0) == WAIT_TIMEOUT && IsWindow(exactEditorSurface)
            && GetWindowThreadProcessId(exactEditorSurface,&pid) && pid == expectedWorkerPid
            && GetParent(exactEditorSurface) == initialParent;
    };
    if (!owned()) return fail("Worker/editor lifetime changed before COM discovery.");
#if !defined(__IUIAutomation2_INTERFACE_DEFINED__) || !defined(__CUIAutomation8_FWD_DEFINED__)
    return fail("Windows SDK lacks CUIAutomation8/IUIAutomation2; bounded UIA probe not compiled on this SDK.");
#else
    Apartment apartment; hr(*report,"comInitializeHresult",apartment.result);
    if (!apartment.usable()) return fail("COM initialisation failed; no UIA operation attempted.");
    APTTYPE apartmentType{}; APTTYPEQUALIFIER qualifier{};
    const HRESULT apartmentHr = CoGetApartmentType(&apartmentType,&qualifier);
    hr(*report,"apartmentQueryHresult",apartmentHr);
    if (SUCCEEDED(apartmentHr)) { report->setProperty("apartmentType",int(apartmentType)); report->setProperty("apartmentQualifier",int(qualifier)); }
    ComPtr<IUIAutomation> automation;
    HRESULT status = CoCreateInstance(__uuidof(CUIAutomation8),nullptr,CLSCTX_INPROC_SERVER,__uuidof(IUIAutomation),reinterpret_cast<void**>(automation.put()));
    hr(*report,"createAutomationHresult",status);
    if (FAILED(status) || !automation) return fail("CUIAutomation8 is unavailable; bounded UIA probe not supported.");
    ComPtr<IUIAutomation2> bounded;
    status = automation->QueryInterface(__uuidof(IUIAutomation2),reinterpret_cast<void**>(bounded.put()));
    hr(*report,"automation2Hresult",status);
    if (FAILED(status) || !bounded) return fail("IUIAutomation2 timeout support is unavailable; refusing an unbounded fallback.");
    const HRESULT focusHr = bounded->put_AutoSetFocus(FALSE);
    const HRESULT connectionHr = bounded->put_ConnectionTimeout(1000);
    const HRESULT transactionHr = bounded->put_TransactionTimeout(1000);
    hr(*report,"disableAutoFocusHresult",focusHr); hr(*report,"connectionTimeoutHresult",connectionHr); hr(*report,"transactionTimeoutHresult",transactionHr);
    if (FAILED(focusHr) || FAILED(connectionHr) || FAILED(transactionHr)) return fail("Per-client focus/timeout boundaries could not be established.");
    report->setProperty("rpcTimeoutMs",1000);
    ComPtr<IUIAutomationElement> surface;
    status = automation->ElementFromHandle(exactEditorSurface,surface.put()); hr(*report,"elementFromHandleHresult",status);
    if (FAILED(status) || !surface || !owned()) return fail("Exact worker editor UIA root unavailable or ownership changed.");
    int rootPid = 0; status = surface->get_CurrentProcessId(&rootPid); hr(*report,"rootPidHresult",status);
    report->setProperty("rootUiaPid",rootPid);
    if (FAILED(status) || DWORD(rootPid) != expectedWorkerPid) return fail("UIA root does not belong to the expected worker.");
    ComPtr<IUIAutomationCondition> sliderCondition, nameCondition, pidCondition, namedSlider, condition;
    VARIANT property{}; property.vt = VT_I4; property.lVal = roleId;
    status = automation->CreatePropertyCondition(UIA_ControlTypePropertyId,property,sliderCondition.put()); hr(*report,"sliderConditionHresult",status);
    if (FAILED(status)) return fail("Slider-only subtree condition unavailable.");
    Bstr exactName; exactName.value = SysAllocString(title);
    if (!exactName.value) return fail("Cannot allocate the exact control name condition.");
    property.vt = VT_BSTR; property.bstrVal = exactName.value;
    status = automation->CreatePropertyCondition(UIA_NamePropertyId,property,nameCondition.put()); hr(*report,"nameConditionHresult",status);
    if (FAILED(status)) return fail("Exact control name condition unavailable.");
    property.vt = VT_I4; property.lVal = LONG(expectedWorkerPid);
    status = automation->CreatePropertyCondition(UIA_ProcessIdPropertyId,property,pidCondition.put()); hr(*report,"pidConditionHresult",status);
    if (FAILED(status)) return fail("Exact worker condition unavailable.");
    status = automation->CreateAndCondition(sliderCondition.get(),nameCondition.get(),namedSlider.put()); hr(*report,"namedSliderConditionHresult",status);
    if (FAILED(status)) return fail("Cannot combine the exact Slider condition.");
    status = automation->CreateAndCondition(namedSlider.get(),pidCondition.get(),condition.put()); hr(*report,"ownedSliderConditionHresult",status);
    if (FAILED(status)) return fail("Cannot combine the exact worker condition.");
    ComPtr<IUIAutomationElementArray> candidates;
    status = surface->FindAll(TreeScope_Descendants,condition.get(),candidates.put()); hr(*report,"findAllHresult",status);
    if (FAILED(status) || !candidates) return fail("Exact worker Slider subtree could not be enumerated; operation remains unverified.");
    int count = 0; status = candidates->get_Length(&count); hr(*report,"candidateCountHresult",status);
    report->setProperty("candidateCount",count);
    if (FAILED(status) || count < 0 || count > 16) return fail("Named Slider candidate count exceeds the bounded inspection scope.");
    ComPtr<IUIAutomationElement> selected;
    ComPtr<IUIAutomationRangeValuePattern> selectedRange;
    juce::Array<juce::var> records; int matches = 0;
    const auto storeRecords = [&] { report->setProperty("candidates",records); report->setProperty("matchCount",matches); };
    for (int index = 0; index < count; ++index)
    {
        if (GetTickCount64()-began > 8000 || !owned()) { storeRecords(); return fail("Discovery budget or exact editor lifetime expired before a write."); }
        auto* item = new juce::DynamicObject(); records.add(juce::var(item)); item->setProperty("index",index);
        ComPtr<IUIAutomationElement> candidate;
        status = candidates->GetElement(index,candidate.put()); hr(*item,"elementHresult",status);
        if (FAILED(status) || !candidate) { storeRecords(); return fail("A candidate disappeared; uniqueness cannot be verified."); }
        int pid = 0, role = 0; BOOL enabled = FALSE; RECT rect{}; Bstr name, className;
        const HRESULT pidHr = candidate->get_CurrentProcessId(&pid); const HRESULT roleHr = candidate->get_CurrentControlType(&role);
        const HRESULT nameHr = candidate->get_CurrentName(&name.value); const HRESULT classHr = candidate->get_CurrentClassName(&className.value);
        const HRESULT enabledHr = candidate->get_CurrentIsEnabled(&enabled); const HRESULT rectHr = candidate->get_CurrentBoundingRectangle(&rect);
        hr(*item,"pidHresult",pidHr); hr(*item,"roleHresult",roleHr); hr(*item,"nameHresult",nameHr);
        hr(*item,"classHresult",classHr); hr(*item,"enabledHresult",enabledHr); hr(*item,"boundsHresult",rectHr);
        item->setProperty("pid",pid); item->setProperty("role",role); item->setProperty("name",name.text()); item->setProperty("class",className.text()); item->setProperty("enabled",bool(enabled));
        item->setProperty("bounds",juce::Array<juce::var>{int(rect.left),int(rect.top),int(rect.right),int(rect.bottom)});
        if (FAILED(pidHr) || FAILED(roleHr) || FAILED(nameHr) || FAILED(classHr) || FAILED(enabledHr) || FAILED(rectHr))
        { storeRecords(); return fail("Candidate properties are incomplete; refusing to infer a unique writable control."); }
        if (DWORD(pid) != expectedWorkerPid || role != roleId || name.text() != juce::String(title))
        { storeRecords(); return fail("Candidate no longer matches its exact worker/name/Slider condition."); }
        if (invoke)
        {
            const bool match = enabled && rect.right > rect.left && rect.bottom > rect.top;
            item->setProperty("matches",match);
            if (match) { ++matches; selected = std::move(candidate); }
            continue;
        }
        ComPtr<IUIAutomationRangeValuePattern> range;
        status = candidate->GetCurrentPatternAs(UIA_RangeValuePatternId,__uuidof(IUIAutomationRangeValuePattern),reinterpret_cast<void**>(range.put()));
        hr(*item,"rangePatternHresult",status);
        if (FAILED(status) && status != E_NOINTERFACE && status != UIA_E_NOTSUPPORTED)
        { storeRecords(); return fail("Candidate pattern query failed; uniqueness cannot be inferred from an RPC failure."); }
        if (FAILED(status) || !range) { item->setProperty("matches",false); continue; }
        double minimum = 0, maximum = 0; BOOL readOnly = TRUE;
        const HRESULT minHr = range->get_CurrentMinimum(&minimum), maxHr = range->get_CurrentMaximum(&maximum), readOnlyHr = range->get_CurrentIsReadOnly(&readOnly);
        hr(*item,"minimumHresult",minHr); hr(*item,"maximumHresult",maxHr); hr(*item,"readOnlyHresult",readOnlyHr);
        number(*item,"minimum",minimum); number(*item,"maximum",maximum); item->setProperty("readOnly",bool(readOnly));
        if (FAILED(minHr) || FAILED(maxHr) || FAILED(readOnlyHr)) { storeRecords(); return fail("Candidate range cannot be qualified."); }
        const bool match = enabled && !readOnly && std::isfinite(minimum) && std::isfinite(maximum)
            && std::abs(minimum-lower) < 1e-6 && std::abs(maximum-upper) < 1e-6;
        item->setProperty("matches",match);
        if (match) { ++matches; selected = std::move(candidate); selectedRange = std::move(range); }
    }
    storeRecords();
    if (invoke)
    {
        if (matches != 1 || !owned()) return fail("Expected one enabled button on the exact worker surface.");
        ComPtr<IUIAutomationInvokePattern> action;
        status = selected->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
            reinterpret_cast<void**>(action.put()));
        hr(*report, "invokePatternHresult", status);
        if (FAILED(status) || !action || !owned() || GetTickCount64()-began > 8000)
            return fail("The owned button cannot be invoked within the discovery budget.");
        report->setProperty("writeAttempted",true);
        status = action->Invoke();
        hr(*report, "invokeHresult", status);
        if (FAILED(status) || !owned()) return fail("Invoke did not retain the exact worker/editor lifetime.");
        report->setProperty("passed",true);
        report->setProperty("elapsedMs",juce::int64(GetTickCount64()-began));
        return result;
    }
    if (matches != 1) return fail(matches ? "Multiple writable sliders matched; no value was changed." : "No unique writable slider matched; operation remains unverified.");
    if (GetTickCount64()-began > 8000 || !owned()) return fail("Budget or worker/editor ownership changed before the value operation.");
    int selectedPid = 0; BOOL enabled = FALSE, readOnly = TRUE; double before = 0;
    const HRESULT selectedPidHr = selected->get_CurrentProcessId(&selectedPid), enabledHr = selected->get_CurrentIsEnabled(&enabled);
    const HRESULT readOnlyHr = selectedRange->get_CurrentIsReadOnly(&readOnly), beforeHr = selectedRange->get_CurrentValue(&before);
    hr(*report,"selectedPidHresult",selectedPidHr); hr(*report,"selectedEnabledHresult",enabledHr);
    hr(*report,"selectedReadOnlyHresult",readOnlyHr); hr(*report,"readBeforeHresult",beforeHr); number(*report,"before",before);
    if (FAILED(selectedPidHr) || FAILED(enabledHr) || FAILED(readOnlyHr) || FAILED(beforeHr)
        || DWORD(selectedPid) != expectedWorkerPid || !enabled || readOnly || !std::isfinite(before) || !owned())
        return fail("Selected control is no longer an owned enabled writable value.");
    if (verifyOnly)
    {
        if (std::abs(before-wanted) > 1e-5) return fail("The current value differs from the expected value.");
        report->setProperty("passed",true);
        report->setProperty("verified",true);
        report->setProperty("elapsedMs",juce::int64(GetTickCount64()-began));
        return result;
    }
    if (std::abs(before-wanted) < 1e-6) return fail("Control already equals the requested value; a parameter change was not qualified.");
    if (GetTickCount64()-began > 8000) return fail("Discovery budget expired while revalidating the selected control; no write attempted.");
    report->setProperty("writeAttempted",true);
    status = selectedRange->SetValue(wanted); hr(*report,"setValueHresult",status);
    report->setProperty("valueWritten",SUCCEEDED(status));
    double after = 0; const HRESULT afterHr = selectedRange->get_CurrentValue(&after);
    hr(*report,"readAfterHresult",afterHr); number(*report,"after",after);
    const bool stillOwned = owned(); report->setProperty("ownershipRetained",stillOwned);
    const bool changed = SUCCEEDED(afterHr) && std::isfinite(after) && std::abs(after-before) > 1e-6;
    report->setProperty("valueChanged",changed);
    if (FAILED(status) || FAILED(afterHr) || !stillOwned || !changed || std::abs(after-wanted) > 1e-5)
        return fail("Native accessibility write/readback did not verify the requested change; caller must inspect/save/clean up the same worker.");
    report->setProperty("passed",true); report->setProperty("verified",true);
    report->setProperty("elapsedMs",juce::int64(GetTickCount64()-began));
    return result;
#endif
}
}
