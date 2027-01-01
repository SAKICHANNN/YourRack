#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace aura::hifi
{
// Paint only. The command, indicator and hit area always belong to the real
// control. No pose is sampled from (or sent to) an audio thread.
class ControlMotion final
{
public:
    struct Pose { float light = 0, press = 0, position = -1, trailing = position; };

    // Finite travel with a quick pickup and a soft landing. Time is in ms,
    // independent of refresh rate. A reversal starts at the visible pose.
    struct Travel
    {
        float from = 0, target = 0;
        double start = 0, duration = 0;

        float at(double now) const noexcept
        {
            if (!moving(now)) return target;
            const auto t = float(juce::jlimit(0., 1., (now - start) / duration));
            const auto rest = 1.f - t;
            return target + (from - target) * (rest * rest * rest * (1.f + 2.f * t));
        }
        bool moving(double now) const noexcept { return duration > 0 && now < start + duration; }
        void set(float value) noexcept { from = target = value; duration = 0; }
        void headTo(float value, double now, double span, float minimumDistance = 0.f) noexcept
        {
            if (value == target) return;
            from = at(now);
            target = value;
            start = now;
            const auto distance = juce::jmax(minimumDistance, std::abs(target - from));
            duration = distance < .002f ? 0. : span * (.5 + .5 * juce::jmin(1.f, distance));
        }
    };

    // A light bar has a leading and a following edge. They share one
    // deadline and one damaged region. Reversing mid-flight picks up
    // both visible edges instead of collapsing the bar to its centre.
    struct IndicatorTravel : Travel
    {
        float tailFrom = 0;
        float trailingAt(double now) const noexcept
        {
            if (!moving(now)) return target;
            const auto t = float(juce::jlimit(0., 1., (now - start) / duration));
            return tailFrom + (target - tailFrom) * (t * t * (3.f - 2.f * t));
        }
        void set(float value) noexcept { Travel::set(value); tailFrom = value; }
        void headTo(float value, double now, double span) noexcept
        {
            if (value == target) return;
            tailFrom = trailingAt(now);
            // The leading edge may already be at the new stop when
            // the user selects the middle tab during a two-tab jump.
            Travel::headTo(value, now, span, std::abs(tailFrom - value));
        }
    };

    ControlMotion();
    ~ControlMotion();
    static bool allowed();
    Pose read(juce::Component&, bool over, bool down, float position = -1.f, bool direct = false,
              juce::Rectangle<int> damage = {}, double positionMs = 168.);
    bool running() const noexcept;

private:
    struct Driver;
    std::unique_ptr<Driver> driver;
};
}
