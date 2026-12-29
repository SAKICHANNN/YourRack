#pragma once
#include "audio/SampleRates.h"
#include <cstdint>
#include <limits>

namespace aura::transport
{
// One capture-thread owner. Positions are input frames, never QPC ticks.
// Inspection is read-only; only a successfully published packet is committed.
// No PCM, clock adjustment, allocation, synchronization or device calls here.
class CaptureContinuity
{
public:
    enum class RejectReason : uint32_t
    { none, unpreparedOrRate, invalidCount, timestampError, positionOverflow, backwardPosition, unmarkedGap, gapTooLarge };
    static constexpr const char* rejectName(RejectReason reason) noexcept
    {
        switch (reason)
        {
        case RejectReason::none: return "none";
        case RejectReason::unpreparedOrRate: return "unprepared-or-rate";
        case RejectReason::invalidCount: return "invalid-count";
        case RejectReason::timestampError: return "timestamp-error";
        case RejectReason::positionOverflow: return "position-overflow";
        case RejectReason::backwardPosition: return "backward-position";
        case RejectReason::unmarkedGap: return "unmarked-gap";
        case RejectReason::gapTooLarge: return "gap-too-large";
        }
        return "unknown";
    }
    struct Decision
    {
        bool accepted = false;
        uint32_t missingFrames = 0;
        bool recovery = false;
        RejectReason rejectReason = RejectReason::none;
    };

    // A stopped/new capture stream configures its one fixed nominal input rate.
    bool reset(uint32_t inputRate, uint32_t maximumMissingFrames = 0) noexcept
    {
        rate = supportedAudioSampleRate(inputRate) ? inputRate : 0;
        gapLimit = maximumMissingFrames ? maximumMissingFrames : rate / 50;
        if (gapLimit > 8192) rate = 0;
        nextPosition = 0;
        anchored = committedPacket = false;
        return rate != 0;
    }

    Decision inspect(uint64_t position, uint32_t count, bool discontinuity,
                     bool timestampValid, uint32_t inputRate) const noexcept
    {
        if (!rate || inputRate != rate || !supportedAudioSampleRate(inputRate))
            return {false, 0, false, RejectReason::unpreparedOrRate};
        if (!validCount(count)) return {false, 0, false, RejectReason::invalidCount};
        // A timestamp-error position is undefined. Before the first valid
        // timestamp, accept the PCM but do not infer a position or lost frames.
        if (!timestampValid)
            return anchored ? Decision{false, 0, false, RejectReason::timestampError}
                : Decision{true, 0, committedPacket && discontinuity};
        if (!validEnd(position, count)) return {false, 0, false, RejectReason::positionOverflow};
        if (!anchored) return {true, 0, committedPacket && discontinuity};
        if (position < nextPosition) return {false, 0, false, RejectReason::backwardPosition};
        const auto missing = position - nextPosition;
        if (missing && !discontinuity) return {false, 0, false, RejectReason::unmarkedGap};
        if (missing > gapLimit) return {false, 0, false, RejectReason::gapTooLarge};
        return {true, static_cast<uint32_t>(missing), discontinuity};
    }

    // Read-only numeric evidence; expectedPosition has meaning only with an anchor.
    bool hasAnchor() const noexcept { return anchored; }
    uint64_t expectedPosition() const noexcept { return nextPosition; }

    // Precondition: inspect accepted this exact packet and all its replacement
    // gap frames and PCM were successfully published. Do not commit on failure.
    // The marker has already been checked by inspect; it is not a new epoch.
    bool commit(uint64_t position, uint32_t count, bool timestampValid) noexcept
    {
        if (!rate || !validCount(count)) return false;
        if (timestampValid)
        {
            if (!validEnd(position, count)
                || (anchored && (position < nextPosition || position - nextPosition > gapLimit))) return false;
            nextPosition = position + count;
            anchored = true;
        }
        else if (anchored) return false;
        committedPacket = true;
        return true;
    }

private:
    static constexpr bool validCount(uint32_t count) noexcept { return count != 0 && count <= 8192; }
    static constexpr bool validEnd(uint64_t position, uint32_t count) noexcept
    { return position <= std::numeric_limits<uint64_t>::max() - count; }
    uint64_t nextPosition = 0;
    uint32_t rate = 0;
    uint32_t gapLimit = 0;
    bool anchored = false, committedPacket = false;
};
}
