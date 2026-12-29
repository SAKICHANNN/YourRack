#include "ui/GlobalMuteHotkey.h"
#include <juce_events/juce_events.h>

#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <array>
#endif

namespace aura
{
// This seam exposes only this instance's HWND to the synthetic message fixture.
struct GlobalMuteHotkeyTestAccess
{
    static void* window(const GlobalMuteHotkey& hotkey) { return hotkey.nativeWindowHandle(); }
};

juce::var runGlobalMuteHotkeyTests(bool inputDesktopFixture = false,
                                 GlobalMuteHotkey::Chord chord = GlobalMuteHotkey::Chord::controlAltM)
{
    juce::Array<juce::var> cases;
    int failed = 0;
    std::uint32_t registrationError = 0;
    bool privateDesktop = false;
    juce::String actualDesktop, expectedDesktop, inputDesktopName;
    std::uint32_t inputDesktopError = 0, inputDesktopCloseError = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* row = new juce::DynamicObject();
        row->setProperty("name", name);
        row->setProperty("passed", passed);
        cases.add(juce::var(row));
        failed += !passed;
    };
    const auto finish = [&]
    {
        auto* result = new juce::DynamicObject();
        result->setProperty("count", cases.size());
        result->setProperty("failed", failed);
        result->setProperty("cases", juce::var(cases));
        result->setProperty("privateDesktop", privateDesktop);
        result->setProperty("fixtureMode", inputDesktopFixture ? "explicit-input-desktop" : "private-desktop");
        result->setProperty("selectedChord", chord == GlobalMuteHotkey::Chord::controlAltM ? "ctrl-alt-m"
            : chord == GlobalMuteHotkey::Chord::controlAltShiftM ? "ctrl-alt-shift-m" : "invalid");
        result->setProperty("selectedChordId", int(chord));
        result->setProperty("actualThreadDesktop", actualDesktop);
        result->setProperty("expectedDesktop", expectedDesktop);
        result->setProperty("inputDesktopName", inputDesktopName);
        result->setProperty("inputDesktopError", juce::int64(inputDesktopError));
        result->setProperty("inputDesktopCloseError", juce::int64(inputDesktopCloseError));
        result->setProperty("registrationError", juce::int64(registrationError));
        result->setProperty("syntheticMessagesOnly", true);
        result->setProperty("keyboardInputInjected", false);
        result->setProperty("audioStreamsStarted", false);
        result->setProperty("scope", "OS registration and synthetic own-window dispatch/cleanup only; no physical keyboard delivery, real worker, or audio mute qualification.");
        return juce::var(result);
    };
    auto* manager = juce::MessageManager::getInstanceWithoutCreating();
    const bool messageThread = manager != nullptr && manager->isThisTheMessageThread();
    check("native lifecycle tests run on JUCE message thread", messageThread);
    if (!messageThread) return finish();

#if JUCE_WINDOWS
    std::array<wchar_t, 512> desktopName{};
    DWORD bytes = 0;
    const bool named = GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                                 desktopName.data(), DWORD(sizeof(desktopName)), &bytes) != FALSE;
    actualDesktop = named ? juce::String(desktopName.data()) : juce::String();
    expectedDesktop = juce::SystemStats::getEnvironmentVariable("YOURRACK_GLOBAL_MUTE_TEST_DESKTOP", {});
    privateDesktop = actualDesktop.startsWith("YourRackV965_global_mute_v1042_")
        && actualDesktop == expectedDesktop;
    if (!inputDesktopFixture)
    {
        check("registration restricted to launcher's exact private fixture desktop", privateDesktop);
        if (!privateDesktop) return finish(); // Default mode never reserves the user's desktop chord.
    }
    else
    {
        const bool explicitFixture = juce::SystemStats::getEnvironmentVariable("YOURRACK_GLOBAL_MUTE_INPUT_TEST", {})
            == "CtrlAltM;NoInputInjection;ReleaseBeforeExit";
        check("input desktop fixture requires explicit token and exact expected thread desktop",
              explicitFixture && named && actualDesktop.isNotEmpty() && actualDesktop == expectedDesktop);
        if (!explicitFixture || !named || actualDesktop.isEmpty() || actualDesktop != expectedDesktop) return finish();

        // Open a read-only handle to identify the current input desktop. This
        // never switches desktops and never closes the borrowed thread handle.
        const auto input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        bool inputNamed = false, inputClosed = false;
        if (input == nullptr) inputDesktopError = GetLastError();
        else
        {
            std::array<wchar_t, 512> inputName{};
            DWORD inputBytes = 0;
            inputNamed = GetUserObjectInformationW(input, UOI_NAME, inputName.data(), DWORD(sizeof(inputName)), &inputBytes) != FALSE;
            if (inputNamed) inputDesktopName = juce::String(inputName.data());
            else inputDesktopError = GetLastError();
            inputClosed = CloseDesktop(input) != FALSE;
            if (!inputClosed) inputDesktopCloseError = GetLastError();
        }
        const bool inputMatches = inputNamed && inputClosed && inputDesktopName == actualDesktop;
        check("input desktop read-only identity matches inherited thread desktop and handle closes", inputMatches);
        if (!inputMatches) return finish();
    }

    constexpr int id = 0x594d;
    const bool validChord = chord == GlobalMuteHotkey::Chord::controlAltM || chord == GlobalMuteHotkey::Chord::controlAltShiftM;
    check("requested chord is an explicit supported choice", validChord);
    if (!validChord) return finish();
    const UINT chordModifiers = MOD_CONTROL | MOD_ALT | (chord == GlobalMuteHotkey::Chord::controlAltShiftM ? MOD_SHIFT : 0u);
    const auto messageChord = MAKELPARAM(chordModifiers, 'M');
    const auto window = [](const GlobalMuteHotkey& hotkey)
    { return static_cast<HWND>(GlobalMuteHotkeyTestAccess::window(hotkey)); };
    GlobalMuteHotkey first;
    int received = 0, replacementReceived = 0;
    check("construction is opt-in and creates no window", !first.enabled() && window(first) == nullptr);
    check("empty callback rejected without registration", !first.enable({}, chord)
        && first.lastError() == ERROR_INVALID_PARAMETER && !first.enabled() && window(first) == nullptr);
    check("invalid chord enum rejected without registration", !first.enable([&] { ++received; }, static_cast<GlobalMuteHotkey::Chord>(0))
        && first.lastError() == ERROR_INVALID_PARAMETER && !first.enabled() && window(first) == nullptr);
    const bool registered = first.enable([&] { ++received; }, chord);
    registrationError = first.lastError();
    check("explicit selected chord registration succeeds", registered && first.enabled());
    if (!registered) return finish();
    const auto firstWindow = window(first);
    std::array<wchar_t, 128> nativeClass{};
    const bool classNamed = GetClassNameW(firstWindow, nativeClass.data(), int(nativeClass.size())) > 0;
    check("registration owns a message-only window", firstWindow != nullptr
        && classNamed && FindWindowExW(HWND_MESSAGE, nullptr, nativeClass.data(), L"YourRack Global Mute") == firstWindow);
    check("second enable preserves a single registration", first.enable([&] { ++replacementReceived; }, chord)
        && window(first) == firstWindow);
    const auto otherChord = chord == GlobalMuteHotkey::Chord::controlAltM
        ? GlobalMuteHotkey::Chord::controlAltShiftM : GlobalMuteHotkey::Chord::controlAltM;
    check("changing an enabled chord is rejected without replacing owner", !first.enable([&] { ++replacementReceived; }, otherChord)
        && first.lastError() == ERROR_BUSY && first.enabled() && window(first) == firstWindow);
    SendMessageW(firstWindow, WM_HOTKEY, id + 1, messageChord);
    SendMessageW(firstWindow, WM_HOTKEY, id, MAKELPARAM(MOD_CONTROL, 'M'));
    SendMessageW(firstWindow, WM_HOTKEY, id, MAKELPARAM(chordModifiers, 'N'));
    SendMessageW(firstWindow, WM_HOTKEY, id, MAKELPARAM(chordModifiers ^ MOD_SHIFT, 'M'));
    check("synthetic wrong identifier or chord never dispatches", received == 0 && replacementReceived == 0);
    SendMessageW(firstWindow, WM_HOTKEY, id, messageChord);
    check("synthetic native message invokes only the retained callback", received == 1 && replacementReceived == 0);

    GlobalMuteHotkey second;
    check("conflicting registration retains exact Win32 conflict error", !second.enable([&] { ++replacementReceived; }, chord)
        && second.lastError() == ERROR_HOTKEY_ALREADY_REGISTERED && !second.enabled() && window(second) == nullptr);
    SendMessageW(firstWindow, WM_HOTKEY, id, messageChord);
    check("failed conflict leaves original owner active", first.enabled() && received == 2 && replacementReceived == 0);
    const bool queued = PostMessageW(firstWindow, WM_HOTKEY, id, messageChord) != FALSE;
    first.disable();
    check("disable destroys only its window and clears active state", !first.enabled() && window(first) == nullptr
        && !IsWindow(firstWindow) && first.lastError() == ERROR_SUCCESS);
    check("disabled owner releases chord for a separate instance", second.enable([&] { ++replacementReceived; }, chord) && second.enabled());
    if (second.enabled())
    {
        MSG message{};
        while (PeekMessageW(&message, window(second), WM_HOTKEY, WM_HOTKEY, PM_REMOVE))
            DispatchMessageW(&message);
    }
    check("queued old notification cannot dispatch into a later registration", queued && received == 2 && replacementReceived == 0);
    second.disable();
    second.disable();
    check("disable is idempotent", !second.enabled() && second.lastError() == ERROR_SUCCESS);

    check("callback may synchronously disable its registration", first.enable([&] { ++received; first.disable(); }, chord));
    if (first.enabled()) SendMessageW(window(first), WM_HOTKEY, id, messageChord);
    check("self-disable callback completes without retaining native state", received == 3 && !first.enabled() && window(first) == nullptr);

    auto owner = std::make_unique<GlobalMuteHotkey>();
    const bool selfDestruct = owner->enable([&] { ++received; owner.reset(); }, chord);
    check("destruction callback registration succeeds", selfDestruct);
    const auto destroyedWindow = window(*owner);
    if (selfDestruct) SendMessageW(destroyedWindow, WM_HOTKEY, id, messageChord);
    check("callback may destroy owner with no dangling native callback", selfDestruct && owner == nullptr
        && received == 4 && !IsWindow(destroyedWindow));
    owner.reset();
    check("destruction releases chord for a later instance", second.enable([&] { ++replacementReceived; }, chord));
    second.disable();
    check("final fixture registration cleanup succeeds", !second.enabled() && second.lastError() == ERROR_SUCCESS);
#else
    check("native hotkey tests require Windows", false);
#endif
    return finish();
}
}
