#pragma once
#include "DeadlineTiming.h"
#include <cstddef>
#include <ostream>

namespace aura::transport
{
// Post-join diagnostic export only. No serializer is called on an audio thread.
inline constexpr std::size_t deadlineDiagnosticJsonLimit = 256 * 1024;
inline constexpr std::size_t sourceDiagnosticJsonLimit = 96 * 1024;

inline void writeNativeCallTiming(std::ostream& out, const NativeCallTiming& call)
{
    out << "{\"called\":" << (call.called ? "true" : "false");
    if (call.called)
        out << ",\"beginQpc\":\"" << call.begin << "\",\"endQpc\":\"" << call.end
            << "\",\"result\":" << call.result;
    out << '}';
}

inline void writeCaptureTimingRecord(std::ostream& out, const CaptureTimingTail::Record& r)
{
    constexpr const char* stages[]{"wait", "nextPacket", "getBuffer", "decode", "releaseBuffer", "publish", "sourceFeed"};
    out << "{\"stage\":\"" << stages[static_cast<uint32_t>(r.stage)] << "\",\"beginQpc\":\"" << r.begin
        << "\",\"endQpc\":\"" << r.end << "\",\"deviceFrame\":\"" << r.deviceFrame
        << "\",\"deviceQpc100ns\":\"" << r.deviceQpc100ns << "\",\"frames\":" << r.frames
        << ",\"flags\":" << r.flags << ",\"result\":" << r.result;
    if (r.stage == CaptureTimingTail::Stage::wait)
    {
        out << ",\"serviceTimerArmed\":" << (r.serviceTimerArmed ? "true" : "false")
            << ",\"waitCalls\":{\"timeoutMs\":" << r.waitCalls.timeoutMs
            << ",\"armError\":" << r.waitCalls.armError << ",\"arm\":";
        writeNativeCallTiming(out, r.waitCalls.arm);
        out << ",\"nativeWait\":"; writeNativeCallTiming(out, r.waitCalls.nativeWait); out << '}';
    }
    if (r.stage == CaptureTimingTail::Stage::sourceFeed)
    {
        const auto& s = r.sourceCalls;
        out << ",\"sourceCalls\":{\"capacity\":" << s.capacity
            << ",\"paddingKnown\":" << (s.paddingKnown ? "true" : "false");
        if (s.padding.called && s.padding.result >= 0) out << ",\"paddingFrames\":" << s.paddingFrames;
        out << ",\"requestedFrames\":" << s.requestedFrames << ",\"submittedFrames\":" << s.submittedFrames
            << ",\"padding\":"; writeNativeCallTiming(out, s.padding);
        out << ",\"getBuffer\":"; writeNativeCallTiming(out, s.getBuffer);
        out << ",\"releaseBuffer\":"; writeNativeCallTiming(out, s.releaseBuffer); out << '}';
    }
    out << '}';
}
}
