#pragma once
#include "audio/GraphicEqDesign.h"
#include "audio/MatrixConvolver.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>

namespace aura
{
inline juce::String graphicEqPhaseLabel(GraphicEqDesign::PhaseMode phase)
{
    using Mode = GraphicEqDesign::PhaseMode;
    return juce::String::fromUTF8(phase == Mode::shortLinearPhase ? "短延迟线性相位"
        : phase == Mode::linearPhase ? "线性相位" : "最小相位");
}

inline void setupGraphicEqPhaseChoices(juce::ComboBox& selector, GraphicEqDesign::PhaseMode selected)
{
    using Mode = GraphicEqDesign::PhaseMode;
    selector.setTitle(juce::String::fromUTF8("曲线 EQ 相位"));
    for (const auto phase : {Mode::minimumPhase, Mode::linearPhase, Mode::shortLinearPhase})
        selector.addItem(graphicEqPhaseLabel(phase), int(phase) + 1);
    selector.setSelectedId(int(selected) + 1, juce::dontSendNotification);
}

inline juce::String graphicEqDelayBadge(double rate, GraphicEqDesign::PhaseMode phase)
{
    if (!std::isfinite(rate) || rate < 8000 || rate > 384000) return {};
    const auto budget = GraphicEqDesign::tapCount(std::uint32_t(rate), phase);
    if (!budget) return {};
    const bool linear = GraphicEqDesign::isLinearPhase(phase);
    const auto frames = MatrixConvolver::latencySamples + (linear ? (budget - 2) / 2 : 0);
    return juce::String::fromUTF8("至少 ") + juce::String(1000.0 * frames / rate, 1) + " ms";
}
inline juce::String graphicEqLatencyFloor(double rate, GraphicEqDesign::PhaseMode phase)
{
    const auto delay = graphicEqDelayBadge(rate, phase);
    return delay.isEmpty() ? juce::String() : "EQ " + delay + juce::String::fromUTF8(" · ") + juce::String(rate / 1000.0, 1) + " kHz";
}
}
