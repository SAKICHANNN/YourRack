#pragma once
#include <cstdint>

namespace aura::transport
{
// Capture-thread observations only. Read after its owner joins. QPC brackets
// include preemption; called=false distinguishes an absent call from tick0.
// No Windows types, handles, allocation, synchronization or control policy.
struct NativeCallTiming
{
    std::int64_t begin = 0, end = 0, result = 0;
    bool called = false;
};
struct CaptureWaitCalls
{
    NativeCallTiming arm, nativeWait;
    std::uint32_t timeoutMs = 0, armError = 0;
};
struct SourceFeedCalls
{
    NativeCallTiming padding, getBuffer, releaseBuffer;
    std::uint32_t capacity = 0, paddingFrames = 0, requestedFrames = 0, submittedFrames = 0;
    // Successful query AND a value within capacity. An out-of-range successful
    // query retains its raw paddingFrames, but is not accepted as known padding.
    bool paddingKnown = false;
};
} // namespace aura::transport
