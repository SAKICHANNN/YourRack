#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <chrono>
#include <vector>

namespace aura
{
// Opt-in observations for existing, stopped native UI fixtures. This never
// forces a paint and is not instantiated in a user's listening session.
struct SurfacePaintProbe final : private juce::ComponentListener
{
    static bool requested()
    {
        return juce::SystemStats::getEnvironmentVariable("YOURRACK_SURFACE_PROFILE", {}) == "1";
    }

    SurfacePaintProbe(juce::Component& panel, juce::Component& control)
        : root(panel), child(control)
    {
        frames.reserve(768);
        root.addComponentListener(this);
        child.addComponentListener(this);
    }

    ~SurfacePaintProbe() override
    {
        child.removeComponentListener(this);
        root.removeComponentListener(this);
    }

    template<typename Pump, typename Send>
    bool record(const juce::File& out, int rate, Pump&& pump, Send&& send)
    {
        const int count = rate;
        int delivered = 0;
        start = juce::Time::getMillisecondCounterHiRes();
        const auto finished = pump([&]
        {
            const auto elapsed = juce::Time::getMillisecondCounterHiRes() - start;
            if (delivered < count && elapsed >= delivered * 1000. / rate)
            {
                send(delivered, count);
                ++delivered;
            }
            return elapsed >= 1250.;
        });
        auto* object = new juce::DynamicObject;
        const juce::var report(object);
        juce::Array<juce::var> rows;
        for (const auto& frame : frames)
            rows.add(juce::Array<juce::var>{frame.completed, frame.duration, frame.isChild});
        if (auto* peer = root.getPeer())
            object->setProperty("renderer", peer->getAvailableRenderingEngines()[peer->getCurrentRenderingEngine()]);
        object->setProperty("bounds", root.getBounds().toString());
        object->setProperty("scale", juce::Component::getApproximateScaleFactorForComponent(&root));
        object->setProperty("columns", "CPU completion ms, inclusive paint ms, is child. Nested costs overlap. No GPU or display timing.");
        object->setProperty("inputs", delivered);
        object->setProperty("frames", rows);
        return out.replaceWithText(juce::JSON::toString(report)) && finished && delivered == count;
    }

private:
    struct Frame { double completed, duration; bool isChild; };
    std::vector<Frame> frames;
    juce::Component& root;
    juce::Component& child;
    double start = 0;

    void componentPainted(juce::Component& c, const juce::ComponentPaintDiagnostics& diagnostics) override
    {
        frames.push_back({juce::Time::getMillisecondCounterHiRes() - start,
                          diagnostics.totalPaintDuration.get<std::chrono::duration<double, std::milli>>(), &c == &child});
    }
};
}
