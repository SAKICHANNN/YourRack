#pragma once
#include <juce_core/juce_core.h>

namespace aura {
// Optional login launch mode. No audio or device action lives in registration.
class LoginStartup final {
public:
    enum class State { absent, registered, otherVersion, conflict, unavailable };
    enum class Mode { standby, connect };
    struct Snapshot {
        State state = State::unavailable;
        Mode mode = Mode::standby;
        juce::String detail;
    private:
        friend class LoginStartup;
        friend juce::var runLoginStartupTests(const juce::File&);
        bool exists = false;
        unsigned long type = 0;
        juce::MemoryBlock bytes;
    };
    static constexpr const char* argument = "--login-tray";
    static constexpr const char* connectArgument = "--login-connect";
    static Snapshot inspect();
    // Explicit menu action, using the exact snapshot displayed to that user.
    static juce::Result setRegistered(bool enabled, const Snapshot& displayed, Mode = Mode::standby);
private:
    friend juce::var runLoginStartupTests(const juce::File&);
    static juce::String commandFor(const juce::File&, Mode = Mode::standby);
    static Snapshot inspectAt(const juce::String& key, const juce::File& executable);
    static juce::Result setAt(const juce::String& key, const juce::File& executable, bool enabled, const Snapshot&, Mode = Mode::standby);
};
juce::var runLoginStartupTests(const juce::File&);
}
