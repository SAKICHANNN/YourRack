#pragma once
#include "ClockBridge.h"
#include "DeadlinePipeline.h"
#include "GraphHandoff.h"

namespace aura::transport
{
struct RenderQuantumResult
{
    bool processedOutput = false, drain = false;
    int32_t error = 0;
};
template<class SourceBridge>
inline bool renderClockSource(SourceBridge& clock, float* const bridge[2],
    ClockBridge::SourceObservation* observation) noexcept
{
    if (!observation) return clock.render(bridge, frames);
    LARGE_INTEGER begin{}, end{};
    QueryPerformanceCounter(&begin);
    const bool succeeded = clock.render(bridge, frames, observation);
    QueryPerformanceCounter(&end);
    observation->sourceCallBeginQpc = begin.QuadPart;
    observation->sourceCallEndQpc = end.QuadPart;
    return succeeded;
}
// Actual render-thread policy, including faults while SRC is still priming.
// No waits, allocations, endpoints or control-thread state changes occur here.
template<class SourceBridge>
inline RenderQuantumResult renderQuantum(SourceBridge& clock, DeadlinePipeline& pipeline, Shared& shared,
    int32_t externalFault, int32_t captureError, bool requestedDrain,
    float* const bridge[2], const float* const input[2], float* const output[2],
    ClockBridge::SourceObservation* observation = nullptr) noexcept
{
    pipeline.clearIdentity(); // SRC priming can skip process; never expose a stale block.
    if (observation) *observation = {};
    auto abort = [&](int32_t reason) { pipeline.abort(output); return RenderQuantumResult{false, true, reason}; };
    if (FAILED(externalFault)) return abort(externalFault);
    if (FAILED(captureError)) return abort(captureError);
    if (acquire(shared.ready) != 1) return abort(HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE));
    if (requestedDrain) return abort(S_OK);
    if (!renderClockSource(clock, bridge, observation))
    {
        if (clock.diagnostics().status != ClockBridge::Status::priming) return abort(E_FAIL);
        for (int c = 0; c < 2; ++c) std::fill_n(output[c], frames, 0.0f);
        return {};
    }
    const auto before = pipeline.acceptedOutputs();
    if (!pipeline.process(input, output)) return {false, true, E_FAIL};
    return {pipeline.acceptedOutputs() > before, false, S_OK};
}
template<class SourceBridge>
inline RenderQuantumResult renderHandoffQuantum(SourceBridge& clock, GraphHandoff& pipeline,
    int32_t externalFault, int32_t captureError, bool requestedDrain,
    float* const bridge[2], const float* const input[2], float* const output[2],
    ClockBridge::SourceObservation* observation = nullptr) noexcept
{
    pipeline.clearIdentity();
    if (observation) *observation = {};
    auto abort = [&](int32_t reason) { pipeline.abort(output); return RenderQuantumResult{false, true, reason}; };
    if (FAILED(externalFault)) return abort(externalFault);
    if (FAILED(captureError)) return abort(captureError);
    if (!pipeline.activeHealthy()) return abort(HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE));
    if (requestedDrain) return abort(S_OK);
    if (!renderClockSource(clock, bridge, observation))
    {
        if (clock.diagnostics().status != ClockBridge::Status::priming) return abort(E_FAIL);
        for (int c = 0; c < 2; ++c) std::fill_n(output[c], frames, 0.0f);
        return {};
    }
    const auto before = pipeline.acceptedOutputs();
    if (!pipeline.process(input, output)) return {false, true, E_FAIL};
    return {pipeline.acceptedOutputs() > before, false, S_OK};
}
}
