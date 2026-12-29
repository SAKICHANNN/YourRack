#pragma once
#include "GraphicEqDesign.h"
#include <optional>
#include <string_view>

namespace aura
{
class GraphicEqText final
{
public:
    static constexpr std::size_t maxTextBytes = 64 * 1024;
    static constexpr std::string_view exportHeading = "# AURA - target magnitude of one Curve EQ, not the full processing chain";
    static constexpr std::string_view exportPhasePrefix = "# AURA phase: ";
    static constexpr std::string_view exportPhaseSuffix = " (comment only; GraphicEQ does not encode FIR phase or latency)";
    // The phase comment belongs to YourRack exports only. It is an import
    // suggestion, not a GraphicEQ instruction or a persisted FIR.
    static std::optional<GraphicEqDesign::PhaseMode> exportedPhase(std::string_view source);
    // UTF-8/BOM/comments; one GraphicEQ and optional one Preamp. Sorts points,
    // rejects duplicate frequencies and every other command. No grid rounding,
    // implicit preamp, channel script, normalization or parametric-EQ fallback.
    // Source bytes belong to the caller and remain unchanged. Failure preserves output.
    static bool parse(std::string_view source, GraphicEqCurve& output, std::string& error);
    // Stopped authoring: round-trip doubles, with no implicit gain adjustment.
    // Failure preserves the caller's prior text.
    static bool format(const GraphicEqCurve&, std::string& output, std::string& error);
};
}
