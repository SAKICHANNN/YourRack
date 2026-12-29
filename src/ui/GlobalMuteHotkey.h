#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace aura
{
// Construct, use and destroy on JUCE's message thread. Registration is opt-in
// and lasts only for this object; this class never changes audio or preferences.
class GlobalMuteHotkey final
{
public:
    enum class Chord { controlAltM = 1, controlAltShiftM = 2 };

    GlobalMuteHotkey();
    ~GlobalMuteHotkey();

    // Explicit selected chord, with native key-repeat suppression. A second
    // enable for the same chord is idempotent and retains the original callback.
    // Changing an enabled chord fails with ERROR_BUSY (170); disable first.
    // Invalid enum values fail with ERROR_INVALID_PARAMETER (87). Failure never
    // retries or selects another chord. The callback runs synchronously on the
    // message thread and may disable or destroy this object.
    bool enable(std::function<void()> callback, Chord chord = Chord::controlAltM);
    void disable() noexcept;
    bool enabled() const noexcept;
    // Native registration/cleanup error, or zero on success. Registration errors
    // survive cleanup; an unsupported platform reports ERROR_NOT_SUPPORTED (50).
    std::uint32_t lastError() const noexcept { return error; }

private:
    friend struct GlobalMuteHotkeyTestAccess;
    void* nativeWindowHandle() const noexcept;
    struct Native;
    std::unique_ptr<Native> native;
    Chord activeChord = Chord::controlAltM;
    std::uint32_t error = 0;

    GlobalMuteHotkey(const GlobalMuteHotkey&) = delete;
    GlobalMuteHotkey& operator=(const GlobalMuteHotkey&) = delete;
};
}
