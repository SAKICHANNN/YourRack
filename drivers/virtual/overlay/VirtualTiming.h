// AURA virtual driver integer timing. Licensed under MS-PL; see LICENSE.
// Shared with offline tests. No WDK, CRT calls, allocation or floating point.
#pragma once

namespace aura_driver {
using U64 = unsigned long long;
using U32 = unsigned int;
static_assert(sizeof(U64) == 8 && sizeof(U32) == 4);
constexpr U64 Max = ~U64(0);
constexpr U64 SignedMax = Max >> 1;

inline bool add(U64 a, U64 b, U64& out) {
    if (b > Max - a) return false;
    out = a + b; return true;
}
inline bool multiply(U64 a, U64 b, U64& out) {
    if (a && b > Max / a) return false;
    out = a * b; return true;
}
// Quotient/remainder decomposition avoids overflowing a large whole duration.
// Extremely large fractional products are rejected, never silently wrapped.
inline bool scale(U64 value, U64 rate, U64 divisor, U64 carry,
                  U64& whole, U64& remainder) {
    if (!divisor || carry >= divisor) return false;
    U64 integral, fractional;
    if (!multiply(value / divisor, rate, integral)
        || !multiply(value % divisor, rate, fractional)
        || !add(fractional, carry, fractional)
        || !add(integral, fractional / divisor, whole)) return false;
    remainder = fractional % divisor; return true;
}
inline bool ceilScale(U64 value, U64 rate, U64 divisor, U64& out) {
    U64 remainder;
    return scale(value, rate, divisor, 0, out, remainder)
        && (!remainder || add(out, 1, out));
}
inline bool bufferContract(U32 bytes, U32 notifications, U32 align,
                           U32 rate, U64& packetFrames) {
    // The WaveRT DDI supports one or two equal, frame-aligned packets.
    if (!bytes || (notifications != 1 && notifications != 2) || !align || !rate
        || bytes % notifications || (bytes / notifications) % align) return false;
    packetFrames = (bytes / notifications) / align;
    return packetFrames != 0;
}

struct Clock {
    U64 lastTicks = 0, remainder = 0;
    U64 presentationFrames = 0, linearFrames = 0;
    U64 eosTarget = 0, notifiedPackets = 0;
    bool eos = false, ended = false, failed = false, terminalNotified = false;

    void stop() { *this = Clock{}; }
    // Called while callbacks are stopped. PAUSE retains frames and phase;
    // paused wall-clock time is excluded by rebasing only the QPC origin.
    void resume(U64 ticks) { lastTicks = ticks; }

    bool advance(U64 ticks, U64 frequency, U32 rate, U32 align, U64 packetFrames) {
        if (failed || ticks < lastTicks || !rate || !align) return false;
        U64 frames, carry, presentation, linear;
        if (!scale(ticks - lastTicks, rate, frequency, remainder, frames, carry)
            || !add(presentationFrames, frames, presentation)
            || presentation > Max / align) return false;
        U64 movement = frames;
        if (eos) {
            if (linearFrames > eosTarget) return false;
            if (movement > eosTarget - linearFrames) movement = eosTarget - linearFrames;
        }
        if (!add(linearFrames, movement, linear) || linear > Max / align
            || (packetFrames && linear / packetFrames > SignedMax)) return false;
        lastTicks = ticks; remainder = carry;
        presentationFrames = presentation; linearFrames = linear;
        ended = eos && linear >= eosTarget;
        return true;
    }
    U64 packets(U64 packetFrames) const { return packetFrames ? linearFrames / packetFrames : 0; }
    // Notification events coalesce if several packets elapsed before a DPC.
    // The count is still derived from the actual frame clock, never DPC count.
    bool packetsPending(U64 packetFrames) const {
        return packets(packetFrames) > notifiedPackets;
    }
    // A position query (including PAUSE) can reach EOS before its DPC runs.
    // Only an actual event emission is allowed to consume this pending state.
    bool terminalPending() const { return ended && !terminalNotified; }
    bool needsTimer() const { return !ended || terminalPending(); }
    // A terminal callback gets one attempt per RUN. If no event is registered,
    // retain pending for a later RUN but do not poll forever at one 100ns tick.
    bool rearmAfterCallback() const { return !ended; }
    void commitNotifications(U64 packetFrames) {
        notifiedPackets = packets(packetFrames);
        if (ended) terminalNotified = true;
    }

    // 32-bit wire packet numbers wrap; derive the absolute epoch from the
    // current stream count, not PacketNumber % ring slots (wrong after wrap).
    bool expectedPacket(U64 packetFrames, bool running, U64& packet) const {
        packet = packets(packetFrames);
        return packetFrames && (!running || add(packet, 1, packet));
    }
    bool packetTarget(U64 packet, U64 packetFrames, U32 lengthBytes,
                      U32 align, U64& target) const {
        U64 start;
        if (!packetFrames || !align || lengthBytes % align
            || lengthBytes / align > packetFrames
            || !multiply(packet, packetFrames, start)
            || !add(start, lengthBytes / align, target)
            || target < linearFrames || target > Max / align
            || target / packetFrames > SignedMax) return false;
        return true;
    }
    bool ringTarget(U32 positionBytes, U32 ringBytes, U32 align, U64& target) const {
        if (!ringBytes || !align || ringBytes % align
            || positionBytes > ringBytes || positionBytes % align) return false;
        const U64 ringFrames = ringBytes / align;
        const U64 cycle = linearFrames - linearFrames % ringFrames;
        if (!add(cycle, positionBytes / align, target)
            || (target < linearFrames && !add(target, ringFrames, target))) return false;
        return target <= Max / align;
    }
    void setEos(U64 target) { eosTarget = target; eos = true; ended = linearFrames >= target; }

    // One-shot high-resolution wakeup at the next exact frame boundary.
    // Ceil conversions prevent an early wakeup; QPC phase remains authoritative.
    bool nextDelay(U64 frequency, U32 rate, U64 packetFrames, U64& hns) const {
        return nextDelayFrom(lastTicks, frequency, rate, packetFrames, hns);
    }
    bool nextDelayFrom(U64 now, U64 frequency, U32 rate, U64 packetFrames, U64& hns) const {
        if (failed || !needsTimer() || !frequency || !rate || !packetFrames
            || remainder >= frequency || now < lastTicks) return false;
        // An EOS reached by a query/PAUSE still needs one terminal notification.
        if (ended) { hns = 1; return true; }
        U64 needed = packetFrames - linearFrames % packetFrames;
        if (eos && eosTarget < linearFrames) return false;
        if (eos && eosTarget - linearFrames < needed) needed = eosTarget - linearFrames;
        U64 numerator, ticks;
        if (!needed || !multiply(needed, frequency, numerator) || numerator <= remainder)
            return false;
        numerator -= remainder;
        ticks = numerator / rate;
        if (numerator % rate && !add(ticks, 1, ticks)) return false;
        // ExSetTimer takes a relative delay from the call. Account for time
        // spent signaling notifications after the position update without
        // consuming a crossed boundary until the next callback runs.
        const auto elapsed = now - lastTicks;
        if (elapsed >= ticks) { hns = 1; return true; }
        return ceilScale(ticks - elapsed, 10000000, frequency, hns) && hns && hns <= SignedMax;
    }
};
} // namespace aura_driver
