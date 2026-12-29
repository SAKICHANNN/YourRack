#pragma once
#include "LiveEditorUiaProbe.h"

namespace aura
{
// Diagnostic only: one explicitly named control inside an already accepted
// child surface. Invoke success is not proof of save/adoption or audio state.
inline juce::var probeOwnedButton(HWND hwnd, DWORD pid, uint64_t creation, HWND acceptedParent, const juce::String& name,
                                 CONTROLTYPEID type = UIA_ButtonControlTypeId, const juce::String& expectedSearch = {},
                                 const char* searchTitle = "搜索效果名称或用途")
{
    using namespace liveEditorUiaDetail;
    auto* report = new juce::DynamicObject(); juce::var result(report);
    report->setProperty("passed", false); report->setProperty("button", name);
    const auto fail = [&](const char* error) { report->setProperty("error", error); return result; };
    ProcessHandle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid)};
    FILETIME made{}, exit{}, kernel{}, user{};
    if (!pid || !creation || name.isEmpty() || !process.value
        || !GetProcessTimes(process.value, &made, &exit, &kernel, &user)
        || ((uint64_t(made.dwHighDateTime) << 32) | made.dwLowDateTime) != creation)
        return fail("Exact child process creation cannot be verified.");
    const HWND parent = acceptedParent;
    const auto owned = [&] {
        DWORD actual = 0;
        return WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT && IsWindow(hwnd)
            && GetWindowThreadProcessId(hwnd, &actual) && actual == pid && GetParent(hwnd) == parent;
    };
    if (!owned()) return fail("Exact accepted child surface is no longer owned.");
    Apartment apartment;
    if (!apartment.usable()) return fail("COM apartment unavailable.");
    ComPtr<IUIAutomation> automation; ComPtr<IUIAutomation2> bounded;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
            __uuidof(IUIAutomation), reinterpret_cast<void**>(automation.put())))
        || FAILED(automation->QueryInterface(__uuidof(IUIAutomation2), reinterpret_cast<void**>(bounded.put())))
        || FAILED(bounded->put_AutoSetFocus(FALSE)) || FAILED(bounded->put_ConnectionTimeout(1000))
        || FAILED(bounded->put_TransactionTimeout(1000))) return fail("Bounded UIA client unavailable.");
    ComPtr<IUIAutomationElement> root;
    if (FAILED(automation->ElementFromHandle(hwnd, root.put()))) return fail("Accepted child UIA root unavailable.");
    Bstr framework; root->get_CurrentFrameworkId(&framework.value); report->setProperty("rootFrameworkId", framework.text());
    int rootPid = 0;
    if (FAILED(root->get_CurrentProcessId(&rootPid)) || DWORD(rootPid) != pid) return fail("UIA root PID mismatch.");
    // Observe the text in the child before cancelling. A failed observation
    // must still let the owner close this draft through its regular button.
    if (expectedSearch.isNotEmpty())
    {
        ComPtr<IUIAutomationCondition> edits;
        ComPtr<IUIAutomationElementArray> fields;
        VARIANT edit{}; edit.vt = VT_I4; edit.lVal = UIA_EditControlTypeId;
        int length = 0, exact = 0;
        if (SUCCEEDED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId, edit, edits.put()))
            && SUCCEEDED(root->FindAll(TreeScope_Descendants, edits.get(), fields.put()))
            && SUCCEEDED(fields->get_Length(&length)) && length > 0 && length <= 64)
            for (int i = 0; i < length; ++i)
            {
                ComPtr<IUIAutomationElement> field; ComPtr<IUIAutomationTextPattern> pattern;
                ComPtr<IUIAutomationTextRange> range;
                BOOL offscreen = TRUE; int actual = 0; Bstr title, current;
                if (SUCCEEDED(fields->GetElement(i, field.put())) && SUCCEEDED(field->get_CurrentProcessId(&actual))
                    && DWORD(actual) == pid && SUCCEEDED(field->get_CurrentIsOffscreen(&offscreen)) && !offscreen
                    && SUCCEEDED(field->get_CurrentName(&title.value)) && title.text() == juce::String::fromUTF8(searchTitle)
                    && SUCCEEDED(field->GetCurrentPatternAs(UIA_TextPatternId, __uuidof(IUIAutomationTextPattern),
                        reinterpret_cast<void**>(pattern.put()))) && pattern.get()
                    && SUCCEEDED(pattern->get_DocumentRange(range.put())) && range.get()
                    && SUCCEEDED(range->GetText(96, &current.value)) && current.text() == expectedSearch) ++exact;
            }
        report->setProperty("editCount", length);
        report->setProperty("searchMatched", exact == 1);
    }
    ComPtr<IUIAutomationCondition> named, typed, condition;
    VARIANT value{}; value.vt = VT_BSTR; value.bstrVal = SysAllocString(name.toWideCharPointer());
    const auto namedHr = automation->CreatePropertyCondition(UIA_NamePropertyId, value, named.put()); VariantClear(&value);
    value.vt = VT_I4; value.lVal = type;
    if (FAILED(namedHr) || FAILED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId, value, typed.put()))
        || FAILED(automation->CreateAndCondition(named.get(), typed.get(), condition.put()))) return fail("UIA button condition unavailable.");
    ComPtr<IUIAutomationElementArray> found;
    if (FAILED(root->FindAll(TreeScope_Descendants, condition.get(), found.put()))) return fail("Owned button discovery failed.");
    int count = 0, matches = 0; ComPtr<IUIAutomationInvokePattern> selected;
    if (FAILED(found->get_Length(&count)) || count < 0 || count > 16) return fail("Owned button candidate count invalid.");
    report->setProperty("namedCandidateCount", count);
    juce::Array<juce::var> records;
    if (count == 0) {
        ComPtr<IUIAutomationElementArray> buttons;
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, typed.get(), buttons.put()))) {
            int length = 0;
            if (SUCCEEDED(buttons->get_Length(&length)) && length >= 0 && length <= 128)
                for (int index = 0; index < length; ++index) {
                    ComPtr<IUIAutomationElement> item; Bstr label; BOOL enabled = FALSE, offscreen = TRUE; int owner = 0;
                    if (FAILED(buttons->GetElement(index, item.put()))) break;
                    item->get_CurrentName(&label.value); item->get_CurrentIsEnabled(&enabled);
                    item->get_CurrentIsOffscreen(&offscreen); item->get_CurrentProcessId(&owner);
                    auto* row = new juce::DynamicObject(); row->setProperty("name", label.text()); row->setProperty("pid", owner);
                    row->setProperty("enabled", bool(enabled)); row->setProperty("offscreen", bool(offscreen)); records.add(juce::var(row));
                }
        }
    }
    report->setProperty("candidates", records);
    for (int i = 0; i < count; ++i) {
        ComPtr<IUIAutomationElement> item; ComPtr<IUIAutomationInvokePattern> invoke;
        BOOL enabled = FALSE, offscreen = TRUE; int actual = 0;
        if (FAILED(found->GetElement(i, item.put())) || FAILED(item->get_CurrentProcessId(&actual))
            || FAILED(item->get_CurrentIsEnabled(&enabled)) || FAILED(item->get_CurrentIsOffscreen(&offscreen)))
            return fail("Button qualification failed.");
        auto* row = new juce::DynamicObject(); row->setProperty("pid", actual); row->setProperty("enabled", bool(enabled));
        row->setProperty("offscreen", bool(offscreen)); records.add(juce::var(row)); report->setProperty("candidates", records);
        if (DWORD(actual) != pid || !enabled || offscreen) continue;
        if (FAILED(item->GetCurrentPatternAs(UIA_InvokePatternId, __uuidof(IUIAutomationInvokePattern),
                reinterpret_cast<void**>(invoke.put())))) return fail("Owned button has no Invoke pattern.");
        ++matches; selected = std::move(invoke);
    }
    report->setProperty("matchCount", matches);
    if (matches != 1 || !owned()) return fail("No unique currently owned visible enabled button.");
    const auto invoked = selected->Invoke(); hr(*report, "invokeHresult", invoked);
    report->setProperty("passed", SUCCEEDED(invoked));
    return result;
}
}
