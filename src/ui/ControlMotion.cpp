#include "ControlMotion.h"
#include <unordered_map>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace aura::hifi
{
bool ControlMotion::allowed()
{
   #if JUCE_WINDOWS
    BOOL enabled = FALSE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && enabled;
   #else
    return true;
   #endif
}

// One short-lived display subscription per skin. A bank of buttons has
// no per-key timers. Idle, offscreen and destroyed controls cost no ticks.
struct ControlMotion::Driver final : private juce::Timer, private juce::ComponentListener
{
    struct Entry
    {
        juce::Component::SafePointer<juce::Component> component;
        juce::Rectangle<int> damage;
        Travel light, press;
        IndicatorTravel position;
        bool active = false;
        bool moving(double now) const
        {
            return light.moving(now) || press.moving(now) || position.moving(now);
        }
    };
    std::unordered_map<juce::Component*, Entry> entries;
    std::unique_ptr<juce::VBlankAttachment> display;
    juce::Component* surface = nullptr;
    double lastDisplay = 0;
    bool playing = false;

    ~Driver() override { stopTimer(); detach(); }

    bool scheduled() const noexcept { return isTimerRunning() || display != nullptr; }

    static bool onScreen(juce::Component& c)
    {
        if (!c.isShowing()) return false;
       #if JUCE_WINDOWS
        // Embedded peers may still be 'showing' behind a hidden native parent.
        const auto window = static_cast<HWND>(c.getWindowHandle());
        if (!window || !IsWindowVisible(window) || IsIconic(GetAncestor(window, GA_ROOT))) return false;
       #endif
        return true;
    }
    void detach()
    {
        display.reset();
        if (auto* top = std::exchange(surface, nullptr)) top->removeComponentListener(this);
    }
    void componentBeingDeleted(juce::Component& dying) override
    {
        if (&dying == surface) detach();
    }
    void start(juce::Component& component)
    {
        playing = true;
        if (!isTimerRunning()) startTimerHz(60);
        if (display || !component.getPeer()) return;
        surface = component.getTopLevelComponent();
        surface->addComponentListener(this);
        lastDisplay = 0;
        display = std::make_unique<juce::VBlankAttachment>(surface, [this]
        {
            if (!playing) return;
            lastDisplay = juce::Time::getMillisecondCounterHiRes();
            advance(lastDisplay);
        });
    }
    void timerCallback() override
    {
        const auto now = juce::Time::getMillisecondCounterHiRes();
        // A private desktop, hidden window or sleeping monitor may stop
        // delivering frames. Never insert a second pose between fresh ones.
        if (playing && (!display || now - lastDisplay >= 45.)) advance(now);
        // Release outside the display callback, including its last frame.
        if (!playing) { stopTimer(); detach(); }
    }
    void advance(double now)
    {
        playing = false;
        for (auto it = entries.begin(); it != entries.end();)
        {
            auto& e = it->second;
            auto* c = e.component.getComponent();
            if (!c || (e.active && !onScreen(*c)))
            {
                it = entries.erase(it);
                continue;
            }
            if (e.active)
            {
                e.active = e.moving(now);
                playing |= e.active;
                if (e.damage.isEmpty()) c->repaint(); else c->repaint(e.damage);
            }
            if (!e.active && e.position.target < 0 && e.light.target == 0 && e.press.target == 0)
                it = entries.erase(it);
            else ++it;
        }
    }

    Pose read(juce::Component& c, Pose requested, bool direct, juce::Rectangle<int> damage, double positionMs)
    {
        const bool idle = requested.light == 0 && requested.press == 0 && requested.position < 0;
        auto found = entries.find(&c);
        if (found != entries.end() && !found->second.component)
        {
            entries.erase(found);
            found = entries.end();
        }
        if (found == entries.end())
        {
            if (idle || !onScreen(c)) return requested;
            if (entries.size() >= 96 && entries.size() % 48 == 0)
                std::erase_if(entries, [](const auto& pair) { return !pair.second.component; });
            found = entries.try_emplace(&c).first;
            auto& initial = found->second;
            initial.component = &c;
            initial.position.set(requested.position);
        }
        auto& e = found->second;
        e.damage = damage;
        const bool changed = e.light.target != requested.light || e.press.target != requested.press
            || e.position.target != requested.position;
        if (!changed && !e.active) return requested;
        const auto now = juce::Time::getMillisecondCounterHiRes();
        if (changed || direct || !c.isEnabled())
        {
            // Only query the OS on a new gesture, never on every meter frame.
            const bool snap = direct || !c.isEnabled() || !onScreen(c) || !ControlMotion::allowed();
            if (snap)
            {
                e.light.set(requested.light);
                e.press.set(requested.press);
                e.position.set(requested.position);
                e.active = false;
                if (idle) entries.erase(found);
                return requested;
            }
            e.light.headTo(requested.light, now, requested.light ? 115. : 155.);
            e.press.headTo(requested.press, now, requested.press ? 56. : 136.);
            if (e.position.target < 0 || requested.position < 0) e.position.set(requested.position);
            else e.position.headTo(requested.position, now, positionMs);
            e.active = e.moving(now);
            if (e.active) start(c);
        }
        return {e.light.at(now), e.press.at(now), e.position.at(now), e.position.trailingAt(now)};
    }
};

ControlMotion::ControlMotion() = default;
ControlMotion::~ControlMotion() = default;

ControlMotion::Pose ControlMotion::read(juce::Component& c, bool over, bool down, float position, bool direct,
                                        juce::Rectangle<int> damage, double positionMs)
{
    Pose requested {over && c.isEnabled() ? 1.f : 0.f, down && c.isEnabled() ? 1.f : 0.f, position};
    if (!driver)
    {
        if ((!over && !down && position < 0) || !c.getPeer() || !c.isShowing()) return requested;
        driver = std::make_unique<Driver>();
    }
    return driver->read(c, requested, direct, damage, positionMs);
}

bool ControlMotion::running() const noexcept { return driver && driver->scheduled(); }
}
