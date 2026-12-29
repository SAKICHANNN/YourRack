#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <memory>

namespace aura
{
// Construct, use and destroy on JUCE's message thread. An invisible Component
// supplies SafePointer lifetime tracking; it does not create a JUCE desktop peer.
class DesktopTray final : public juce::Component
{
public:
    struct MuteAction { bool enabled = false, muted = false; std::function<void()> activate; };
    struct SystemOutputAction
    {
        juce::String caption; bool enabled = false; std::function<void()> activate;
        bool revealWindow = false; // A confirmation must have its visible owner.
    };
    struct LoginChoice { juce::String caption; bool enabled = false, registered = false; std::function<void()> activate; };
    struct LoginAction { LoginChoice standby, automatic; };
    // Read-only interruption projection. key identifies a route/category,
    // never a translated status string, cumulative count or timer tick.
    struct Interruption { juce::String key, title, detail; bool quiet = false; };
    DesktopTray(std::function<void()> show, std::function<void()> quit,
                std::function<MuteAction()> mute = {}, std::function<SystemOutputAction()> systemOutput = {},
                std::function<LoginAction()> login = {});
    ~DesktopTray() override;

    // True only after Shell_NotifyIconW has accepted the current registration.
    // Call this before hiding the main window.
    bool available() const noexcept;
    void updateTooltip(const juce::String&);
    // True means Shell accepted a new request, never that it was displayed.
    bool updateInterruption(const Interruption&, bool windowHidden);
    static juce::var interruptionChecks();
    static juce::var interruptionShellCheck();

private:
    enum class Action { show, menu, quit };
    struct Native;

    static void dispatch(juce::Component::SafePointer<DesktopTray>, Action);
    void handleAction(Action);

    std::function<void()> showWindow, quitApplication;
    std::function<MuteAction()> muteAction;
    std::function<SystemOutputAction()> systemOutputAction;
    std::function<LoginAction()> loginAction;
    std::unique_ptr<Native> native;
    bool shuttingDown = false;
    bool menuOpen = false;
    struct NoticeGate
    {
        juce::String consumedKey;
        bool visibleBalloon = false;
        struct Decision { bool warning = false, send = false, clear = false; };
        Decision update(const Interruption& notice, bool hidden)
        {
            const bool fault = notice.key.isNotEmpty();
            const bool send = fault && hidden && !notice.quiet && notice.key != consumedKey;
            const bool clear = visibleBalloon && (!fault || !hidden || notice.quiet || notice.key != consumedKey);
            if (fault) consumedKey = notice.key; // Already shown in the main UI also counts.
            visibleBalloon = send || (visibleBalloon && !clear);
            return {fault, send, clear};
        }
    } noticeGate;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DesktopTray)
};
}
