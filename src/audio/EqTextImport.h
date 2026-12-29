#pragma once

#include "GraphicEqDesign.h"
#include <juce_core/juce_core.h>
#include <string_view>

namespace aura
{
class ProcessGraph;
// Stopped authoring only. Strict bounded Equalizer APO text subset, converted
// into the existing native parametric-eq provider and standard EQP1 states.
// Explicit stereo Channel commands compile independent L/R chains with summed
// selected-channel preamps and existing mono cables; no-Channel files retain
// their legacy strict numbering, one preamp and version2 import metadata.
// Linear FIR modes retain the supported bell and shelf parameters, including Q.
// No files/devices/startup, approximation, filter reordering or gain fitting.
// A separate GraphicEQ path accepts one shared stereo curve and optional
// Preamp. It preserves the source and creates the rate-aware Curve EQ provider;
// FIR phase is selected here, outside the source text.
// Mixed GraphicEQ/parametric/Channel scripts are rejected as a whole.
juce::var makeEqTextSession(std::string_view text, const juce::String& title, juce::String& error,
                            GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase);
// Append a native EQ fragment before a unique same-source stereo input pair.
// The caller owns a stopped/released graph. Rate/block are the actual INTERNAL
// processing geometry (no second whole-chain oversampling). Existing processors
// are never reloaded/prepared; only the new fragment is prepared and released.
// Empty String means success. Rejection retains the original graph/document.
// Import provenance lives on the new lanes; existing root metadata is retained.
juce::String insertEqTextAt(ProcessGraph&, const juce::String& anchor, std::string_view text,
                           const juce::String& title, double processingRate, int processingBlock,
                           GraphicEqDesign::PhaseMode phase = GraphicEqDesign::PhaseMode::minimumPhase, int requestedPort = -1);
juce::var runEqTextImportTests();
}
