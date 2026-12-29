#include "transport/CaptureContinuity.h"
#include "transport/CaptureGapConcealment.h"
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using aura::transport::CaptureContinuity;
struct Result { std::string name; bool passed; };
std::vector<Result> results;
void check(std::string name, bool passed) { results.push_back({std::move(name), passed}); }
bool exact(const CaptureContinuity::Decision& d, uint32_t missing = 0, bool recovery = false)
{ return d.accepted && d.missingFrames == missing && d.recovery == recovery
    && d.rejectReason == CaptureContinuity::RejectReason::none; }
bool rejected(const CaptureContinuity::Decision& d)
{ return !d.accepted && d.missingFrames == 0 && !d.recovery; }

void startupAndTransactions()
{
    CaptureContinuity timeline;
    check("default object requires a fixed rate", rejected(timeline.inspect(0, 256, false, true, 48000)));
    check("configure supported rate", timeline.reset(48000));
    check("startup marker accepted without recovery", exact(timeline.inspect(1000, 256, true, true, 48000)));
    check("inspection does not anchor another position", exact(timeline.inspect(3, 1, false, true, 48000)));
    check("commit first accepted packet", timeline.commit(1000, 256, true));
    check("exact next position accepted", exact(timeline.inspect(1256, 256, false, true, 48000)));
    check("inspected packet not committed still leaves prior end", exact(timeline.inspect(1256, 1, false, true, 48000)));
    check("unpublished inspected packet is not timeline advancement", rejected(timeline.inspect(1512, 256, false, true, 48000)));
    check("zero gap marker triggers recovery", exact(timeline.inspect(1256, 256, true, true, 48000), 0, true));
    check("zero gap marker commit advances packet only", timeline.commit(1256, 256, true)
        && exact(timeline.inspect(1512, 1, false, true, 48000)));
    check("reset clears committed position and startup marker status", timeline.reset(48000)
        && exact(timeline.inspect(1, 1, true, true, 48000)));

    constexpr auto Max = std::numeric_limits<uint64_t>::max();
    check("invalid startup timestamp ignores undefined position", exact(timeline.inspect(Max, 256, true, false, 48000)));
    check("invalid startup timestamp commit remains unanchored", timeline.commit(Max, 256, false)
        && exact(timeline.inspect(42, 256, false, true, 48000)));
    check("later invalid timestamp before anchor remains unanchored", exact(timeline.inspect(0, 1, false, false, 48000))
        && timeline.commit(0, 1, false) && exact(timeline.inspect(7, 1, false, true, 48000)));
    check("later marker before anchor reports recovery without guessed gap", exact(timeline.inspect(42, 256, true, true, 48000), 0, true));
    check("first valid timestamp establishes end", timeline.commit(42, 256, true)
        && exact(timeline.inspect(298, 1, false, true, 48000)));
    check("timestamp error after anchor rejects even with marker", rejected(timeline.inspect(298, 256, true, false, 48000)));
    check("timestamp error cannot discard committed anchor", !timeline.commit(0, 256, false)
        && exact(timeline.inspect(298, 1, false, true, 48000)));
}

void ratesAndGapLimits()
{
    for (const auto rate : aura::audioSampleRates)
    {
        CaptureContinuity timeline;
        const auto suffix = " at " + std::to_string(rate);
        const auto cap = rate / 50;
        check("supported rate configures" + suffix, timeline.reset(rate));
        check("nonzero first position is a valid startup anchor" + suffix,
            exact(timeline.inspect(10000, 256, true, true, rate)) && timeline.commit(10000, 256, true));
        const uint64_t next = 10256;
        check("exact timeline no marker" + suffix, exact(timeline.inspect(next, 256, false, true, rate)));
        check("one missing frame with marker" + suffix, exact(timeline.inspect(next + 1, 256, true, true, rate), 1, true));
        check("gap exactly 20ms accepted" + suffix, exact(timeline.inspect(next + cap, 256, true, true, rate), cap, true));
        check("gap above 20ms rejected" + suffix, rejected(timeline.inspect(next + cap + 1, 256, true, true, rate)));
        check("unmarked gap rejected" + suffix, rejected(timeline.inspect(next + 1, 256, false, true, rate)));
        check("backward position rejected despite marker" + suffix, rejected(timeline.inspect(next - 1, 256, true, true, rate)));
        check("rejected inspection does not alter position" + suffix, exact(timeline.inspect(next, 256, false, true, rate)));
        check("accepted recovery advances to packet end" + suffix, timeline.commit(next + cap, 256, true)
            && exact(timeline.inspect(next + cap + 256, 8192, false, true, rate)));
        const auto otherRate = rate == 44100 ? 48000u : 44100u;
        check("supported rate change rejected" + suffix, rejected(timeline.inspect(next + cap + 256, 256, false, true, otherRate)));
        check("unsupported inspected rate rejected" + suffix, rejected(timeline.inspect(next + cap + 256, 256, false, true, 32000)));
    }
    for (const uint32_t rate : {0u, 32000u, 44099u, 768000u, UINT32_MAX})
    {
        CaptureContinuity timeline;
        check("unsupported reset leaves timeline unusable " + std::to_string(rate), !timeline.reset(rate)
            && rejected(timeline.inspect(0, 256, false, true, rate)) && !timeline.commit(0, 256, true));
    }
}

void countsAndOverflow()
{
    constexpr auto Max = std::numeric_limits<uint64_t>::max();
    CaptureContinuity timeline;
    timeline.reset(48000);
    for (const uint32_t count : {0u, 8193u, UINT32_MAX})
        check("invalid packet count rejects " + std::to_string(count), rejected(timeline.inspect(0, count, false, true, 48000))
            && rejected(timeline.inspect(Max, count, true, false, 48000)) && !timeline.commit(0, count, true));
    for (const uint32_t count : {1u, 64u, 256u, 8192u})
    {
        timeline.reset(48000);
        check("finite packet count accepted " + std::to_string(count), exact(timeline.inspect(0, count, false, true, 48000))
            && timeline.commit(0, count, true) && exact(timeline.inspect(count, 1, false, true, 48000)));
    }
    timeline.reset(48000);
    check("position plus count overflow rejected before first anchor", rejected(timeline.inspect(Max - 3, 4, true, true, 48000))
        && !timeline.commit(Max - 3, 4, true));
    check("last representable end position accepted", exact(timeline.inspect(Max - 1, 1, false, true, 48000))
        && timeline.commit(Max - 1, 1, true));
    check("position at max cannot wrap end", rejected(timeline.inspect(Max, 1, true, true, 48000))
        && !timeline.commit(Max, 1, true));
    check("failed overflowing commit preserves high anchor", rejected(timeline.inspect(Max - 1, 1, false, true, 48000)));
    timeline.reset(48000);
    timeline.commit(1000, 256, true);
    check("invalid backward commit preserves prior anchor", !timeline.commit(1000, 1, true)
        && exact(timeline.inspect(1256, 1, false, true, 48000)));
    check("over-cap commit cannot jump timeline", !timeline.commit(1256 + 961, 1, true)
        && exact(timeline.inspect(1256, 1, false, true, 48000)));
}

void rejectionEvidence()
{
    using Reject = CaptureContinuity::RejectReason;
    auto classified = [](const auto& decision, Reject reason)
    { return rejected(decision) && decision.rejectReason == reason; };
    CaptureContinuity timeline;
    check("unprepared rejection is classified", classified(timeline.inspect(0, 1, false, true, 48000), Reject::unpreparedOrRate));
    timeline.reset(48000);
    check("unanchored numeric evidence is explicitly unanchored", !timeline.hasAnchor() && timeline.expectedPosition() == 0);
    check("invalid count classification", classified(timeline.inspect(0, 8193, false, true, 48000), Reject::invalidCount));
    check("position overflow classification", classified(timeline.inspect(UINT64_MAX, 1, false, true, 48000), Reject::positionOverflow));
    timeline.commit(1000, 256, true);
    check("committed end is exposed without changing timeline", timeline.hasAnchor() && timeline.expectedPosition() == 1256);
    check("rate mismatch classification", classified(timeline.inspect(1256, 256, false, true, 44100), Reject::unpreparedOrRate));
    check("timestamp error classification", classified(timeline.inspect(UINT64_MAX, 256, true, false, 48000), Reject::timestampError));
    check("backward position classification", classified(timeline.inspect(1255, 256, true, true, 48000), Reject::backwardPosition));
    check("unmarked gap classification", classified(timeline.inspect(1257, 256, false, true, 48000), Reject::unmarkedGap));
    check("over 20ms marked gap classification", classified(timeline.inspect(2217, 256, true, true, 48000), Reject::gapTooLarge));
    check("rejection evidence never advances committed end", timeline.hasAnchor() && timeline.expectedPosition() == 1256
        && exact(timeline.inspect(1256, 256, false, true, 48000)));
    bool names = true;
    for (const auto reason : {Reject::none, Reject::unpreparedOrRate, Reject::invalidCount, Reject::timestampError,
            Reject::positionOverflow, Reject::backwardPosition, Reject::unmarkedGap, Reject::gapTooLarge})
        names &= std::string(CaptureContinuity::rejectName(reason)) != "unknown";
    check("every declared rejection has a bounded status label", names);
    check("reset clears diagnostic anchor together with timeline", timeline.reset(48000)
        && !timeline.hasAnchor() && timeline.expectedPosition() == 0);
}

void concealmentPcm()
{
    using aura::transport::CaptureGapConcealment;
    std::array<float, 80> left{}, right{};
    float* channels[]{left.data(), right.data()};
    CaptureGapConcealment normal;
    for (size_t i = 0; i < left.size(); ++i)
    { left[i] = i == 0 ? -0.0f : float(int(i) - 40) / 64.0f; right[i] = float(i) / 128.0f; }
    const auto originalLeft = left, originalRight = right;
    normal.processPacket(channels, static_cast<uint32_t>(left.size()), false);
    bool bitExact = true;
    for (size_t i = 0; i < left.size(); ++i)
        bitExact &= std::bit_cast<uint32_t>(left[i]) == std::bit_cast<uint32_t>(originalLeft[i])
            && std::bit_cast<uint32_t>(right[i]) == std::bit_cast<uint32_t>(originalRight[i]);
    check("normal PCM packet is bit exact including signed zero", bitExact);

    CaptureGapConcealment gap;
    left[0] = 1; right[0] = -1;
    gap.processPacket(channels, 1, false);
    gap.renderGap(channels, static_cast<uint32_t>(left.size()));
    bool rampToZero = true;
    for (size_t i = 0; i < left.size(); ++i)
    {
        const auto expected = i < 64 ? 1.0f - float(i + 1) / 64.0f : 0.0f;
        rampToZero &= left[i] == expected && right[i] == -expected;
    }
    check("gap uses 64 sample tail ramp then exact silence", rampToZero);
    left.fill(1); right.fill(-1);
    gap.processPacket(channels, static_cast<uint32_t>(left.size()), true);
    bool fadeFromZero = true;
    for (size_t i = 0; i < left.size(); ++i)
    {
        const auto expected = i < 64 ? float(i + 1) / 64.0f : 1.0f;
        fadeFromZero &= left[i] == expected && right[i] == -expected;
    }
    check("post gap packet fades from zero for 64 samples", fadeFromZero);

    CaptureGapConcealment marker;
    left[0] = 1; right[0] = -1;
    marker.processPacket(channels, 1, false);
    left.fill(-1); right.fill(1);
    marker.processPacket(channels, static_cast<uint32_t>(left.size()), true);
    bool convex = true, bounded = true;
    for (size_t i = 0; i < left.size(); ++i)
    {
        const auto expected = i < 64 ? 1.0f - 2.0f * float(i + 1) / 64.0f : -1.0f;
        convex &= left[i] == expected && right[i] == -expected;
        bounded &= std::isfinite(left[i]) && std::isfinite(right[i])
            && std::abs(left[i]) <= 1 && std::abs(right[i]) <= 1;
    }
    check("unknown-continuity marker performs a 64 sample convex crossfade", convex);
    check("opposite full scale tails and packet cannot overshoot", bounded);

    CaptureGapConcealment continuous;
    left[0] = 1; right[0] = -1;
    continuous.processPacket(channels, 1, false);
    left = originalLeft; right = originalRight;
    continuous.processPacket(channels, static_cast<uint32_t>(left.size()), true, true);
    bool firstMarkerExact = true;
    for (size_t i = 0; i < left.size(); ++i)
        firstMarkerExact &= std::bit_cast<uint32_t>(left[i]) == std::bit_cast<uint32_t>(originalLeft[i])
            && std::bit_cast<uint32_t>(right[i]) == std::bit_cast<uint32_t>(originalRight[i]);
    check("first position-continuous marker preserves every sample bit including signed zero", firstMarkerExact);

    CaptureGapConcealment shortPackets;
    left[0] = 1; right[0] = -1;
    shortPackets.processPacket(channels, 1, false);
    left.fill(-1); right.fill(1);
    shortPackets.processPacket(channels, 32, true);
    bool acrossPackets = true;
    for (uint32_t i = 0; i < 32; ++i)
    {
        const auto expected = 1.0f - 2.0f * float(i + 1) / 64.0f;
        acrossPackets &= left[i] == expected && right[i] == -expected;
    }
    // A zero length recovery must not restart the in-progress ramp either.
    shortPackets.processPacket(nullptr, 0, true);
    left.fill(-1); right.fill(1);
    shortPackets.processPacket(channels, 48, false);
    for (uint32_t i = 0; i < 48; ++i)
    {
        const auto expected = i < 32 ? 1.0f - 2.0f * float(i + 33) / 64.0f : -1.0f;
        acrossPackets &= left[i] == expected && right[i] == -expected;
    }
    check("64 sample crossfade spans two short packets without restarting", acrossPackets);

    CaptureGapConcealment empty;
    left[0] = .5f; right[0] = -.5f;
    empty.processPacket(channels, 1, false);
    empty.renderGap(nullptr, 0);
    empty.processPacket(nullptr, 0, true);
    empty.processPacket(nullptr, 0, false);
    left.fill(.25f); right.fill(-.25f);
    empty.processPacket(channels, static_cast<uint32_t>(left.size()), false);
    bool unchanged = true;
    for (size_t i = 0; i < left.size(); ++i) unchanged &= left[i] == .25f && right[i] == -.25f;
    check("zero length calls change no PCM or future ramp state", unchanged);

    CaptureGapConcealment markedRun;
    left[0] = 1; right[0] = -1;
    markedRun.processPacket(channels, 1, false);
    left.fill(-1); right.fill(1);
    markedRun.processPacket(channels, 32, true, true);
    markedRun.processPacket(nullptr, 0, false, false);
    left.fill(-1); right.fill(1);
    markedRun.processPacket(channels, 48, true, true);
    bool continued = true;
    for (uint32_t i = 0; i < 48; ++i)
    {
        continued &= left[i] == -1 && right[i] == 1;
    }
    check("contiguous marked short packets start no ramp despite empty call", continued);
    left.fill(.25f); right.fill(-.25f);
    markedRun.processPacket(channels, 80, true, true);
    check("completed marked run leaves contiguous following PCM unchanged",
        std::all_of(left.begin(), left.end(), [](float x) { return x == .25f; })
        && std::all_of(right.begin(), right.end(), [](float x) { return x == -.25f; }));

    // A real new gap in the same marked run must still fade from silence.
    markedRun.renderGap(channels, 10);
    left.fill(1); right.fill(-1);
    markedRun.processPacket(channels, 80, true, false);
    check("new gap within marked run restarts protective fade", left[0] == 1.0f / 64 && right[0] == -1.0f / 64);
    left.fill(-1); right.fill(1);
    markedRun.processPacket(channels, 80, true);
    check("unknown continuity retains conservative fade", left[0] == 1.0f - 2.0f / 64 && right[0] == -left[0]);
    left.fill(.5f); right.fill(-.5f);
    markedRun.processPacket(channels, 80, false, true);
    left.fill(-.5f); right.fill(.5f);
    markedRun.processPacket(channels, 80, true, true);
    check("new position-continuous marker after clean packet starts no fade",
        std::all_of(left.begin(), left.end(), [](float x) { return x == -.5f; })
        && std::all_of(right.begin(), right.end(), [](float x) { return x == .5f; }));

    CaptureGapConcealment realGap;
    left[0] = 1; right[0] = -1;
    realGap.processPacket(channels, 1, false);
    realGap.renderGap(channels, 3);
    bool gapContinues = true;
    uint32_t rampAt = 0;
    for (const auto count : {8u, 16u, 40u})
    {
        left.fill(1); right.fill(-1);
        realGap.processPacket(channels, count, rampAt < 24, rampAt != 0);
        for (uint32_t i = 0; i < count; ++i)
            gapContinues &= left[i] == float(rampAt + i + 1) / 64.0f && right[i] == -left[i];
        rampAt += count;
    }
    check("real-gap ramp finishes across continuous marked and clean short packets", gapContinues);

    CaptureGapConcealment unknown;
    left[0] = 1; right[0] = -1;
    unknown.processPacket(channels, 1, false);
    bool unknownContinues = true;
    rampAt = 0;
    for (const auto count : {8u, 32u, 24u})
    {
        left.fill(-1); right.fill(1);
        unknown.processPacket(channels, count, rampAt < 40, rampAt != 0);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto expected = 1.0f - 2.0f * float(rampAt + i + 1) / 64.0f;
            unknownContinues &= left[i] == expected && right[i] == -expected;
        }
        rampAt += count;
    }
    check("unknown-boundary ramp finishes across continuous marked and clean short packets", unknownContinues);
}
}

static_assert(std::is_trivially_copyable_v<CaptureContinuity>);
static_assert(noexcept(std::declval<const CaptureContinuity&>().inspect(0, 1, false, true, 48000)));
static_assert(noexcept(std::declval<CaptureContinuity&>().commit(0, 1, true)));
static_assert(noexcept(std::declval<CaptureContinuity&>().reset(48000)));

int main()
{
    startupAndTransactions(); ratesAndGapLimits(); countsAndOverflow(); rejectionEvidence(); concealmentPcm();
    unsigned failed = 0;
    for (const auto& result : results) if (!result.passed) ++failed;
    std::cout << "{\n  \"failed\": " << failed << ",\n  \"cases\": [\n";
    for (size_t i = 0; i < results.size(); ++i)
        std::cout << "    {\"name\": \"" << results[i].name << "\", \"passed\": "
                  << (results[i].passed ? "true" : "false") << "}" << (i + 1 < results.size() ? "," : "") << "\n";
    std::cout << "  ],\n  \"claimLimit\": \"Portable single-owner timeline and synthetic PCM concealment; no reconstruction of missing sound, audio endpoint, concurrent-thread or sustained-playback claim.\"\n}\n";
    return failed ? 1 : 0;
}
