// MS-PL. Tests for the exact integer helper included by the virtual driver.
// Offline only: no WDK, kernel timer, audio endpoint or installed driver needed.
#include "VirtualTiming.h"
#include <array>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace aura_driver;
constexpr U64 Frequency = 10000000;
constexpr U32 Rate = 48000, Align = 8;
struct Result { std::string name; bool passed; };
std::vector<Result> results;
void check(const char* name, bool passed) { results.push_back({name, passed}); }
bool update(Clock& clock, U64 ticks, U64 packet = 64, U64 frequency = Frequency) {
    return clock.advance(ticks, frequency, Rate, Align, packet);
}

void buffersAndBoundaries() {
    U64 frames = 0, delay = 0;
    check("1024B stereo32 ring has 64 frames per half", bufferContract(1024, 2, Align, Rate, frames) && frames == 64);
    Clock clock;
    check("1.333ms half packet schedules a positive ceil delay", clock.nextDelay(Frequency, Rate, frames, delay) && delay == 13334);
    check("1ms cannot complete a 1.333ms packet", update(clock, 10000) && clock.linearFrames == 48 && clock.packets(64) == 0 && !clock.packetsPending(64));
    check("phase schedules remaining frames after early DPC", clock.nextDelay(Frequency, Rate, frames, delay) && delay == 3334);
    check("first true packet boundary has one completed packet", update(clock, 13334) && clock.linearFrames == 64 && clock.packets(64) == 1 && clock.packetsPending(64));
    clock.commitNotifications(64);
    check("boundary notification is consumed once", !clock.packetsPending(64));
    check("fractional boundary phase carries to next timer", clock.nextDelay(Frequency, Rate, frames, delay) && delay == 13333);
    check("three 1.333ms packets complete at 4ms", update(clock, 40000) && clock.linearFrames == 192 && clock.packets(64) == 3 && clock.remainder == 0);

    clock.stop();
    check("384B ring has 24 frames per half", bufferContract(384, 2, Align, Rate, frames) && frames == 24);
    check("0.5ms packet does not become a zero timer", clock.nextDelay(Frequency, Rate, frames, delay) && delay == 5000);
    check("before 0.5ms packet boundary count remains zero", update(clock, 4999, 24) && clock.linearFrames == 23 && clock.packets(24) == 0);
    check("at 0.5ms packet boundary count becomes one", update(clock, 5000, 24) && clock.linearFrames == 24 && clock.packets(24) == 1);
    check("one notification can cover whole frame-aligned ring", bufferContract(1024, 1, Align, Rate, frames) && frames == 128);
    check("reject zero notification count", !bufferContract(1024, 0, Align, Rate, frames));
    check("reject unsupported third notification", !bufferContract(1152, 3, Align, Rate, frames));
    check("reject packet split within an audio frame", !bufferContract(1032, 2, Align, Rate, frames));
    check("reject ring split with unequal packets", !bufferContract(1025, 2, Align, Rate, frames));
    check("reject empty ring", !bufferContract(0, 2, Align, Rate, frames));
    check("reject zero block alignment", !bufferContract(1024, 2, 0, Rate, frames));
    check("reject zero sample rate", !bufferContract(1024, 2, Align, 0, frames));
}

void chunkingAndLateDpc() {
    bool exact = true;
    for (const U64 frequency : std::array<U64, 4>{10000000, 1000003, 3000000000ULL, 3579545}) {
        Clock clock;
        U64 elapsed = 0;
        U32 random = 0x84351u;
        while (elapsed < frequency) {
            random = random * 1664525u + 1013904223u;
            U64 chunk = 1 + random % 7907;
            if (chunk > frequency - elapsed) chunk = frequency - elapsed;
            elapsed += chunk;
            exact = exact && update(clock, elapsed, 64, frequency)
                && clock.linearFrames == elapsed * Rate / frequency
                && clock.presentationFrames == clock.linearFrames
                && clock.packets(64) == clock.linearFrames / 64;
        }
        exact = exact && clock.linearFrames == Rate && clock.remainder == 0 && clock.packets(64) == 750;
    }
    check("one second disjoint QPC chunks preserves every frame at four frequencies", exact);
    Clock clock;
    check("late 10ms DPC advances twenty 0.5ms packets", update(clock, 100000, 24) && clock.linearFrames == 480 && clock.packets(24) == 20);
    const bool pending = clock.packetsPending(24);
    clock.commitNotifications(24);
    check("late packet event coalesces while retaining count", pending && clock.notifiedPackets == 20 && !clock.packetsPending(24));
    U64 delay = 0;
    check("late DPC schedules next future boundary", clock.nextDelay(Frequency, Rate, 24, delay) && delay == 5000);
    check("arming subtracts QPC time spent after updating the position",
        clock.nextDelayFrom(102700, Frequency, Rate, 24, delay) && delay == 2300 && clock.linearFrames == 480);
    check("an overdue boundary is armed immediately without consuming another notification",
        clock.nextDelayFrom(109000, Frequency, Rate, 24, delay) && delay == 1
        && clock.notifiedPackets == 20 && !clock.packetsPending(24));
    check("a backwards clock at timer arm is rejected", !clock.nextDelayFrom(99999, Frequency, Rate, 24, delay));
    check("position query can advance count without losing pending DPC event", update(clock, 110000, 24) && clock.packets(24) == 22 && clock.packetsPending(24));
}

void advertisedRateClocks() {
    for (const U32 sampleRate : std::array<U32, 6>{44100, 48000, 88200, 96000, 176400, 192000}) {
        bool exact = true;
        for (const U64 frequency : std::array<U64, 2>{10000000, 3579545}) {
            for (const U64 packetFrames : std::array<U64, 3>{24, 64, 192}) {
                Clock clock;
                U64 elapsed = 0, frames = 0, delay = 0;
                exact &= bufferContract(static_cast<U32>(packetFrames * 2 * Align), 2, Align, sampleRate, frames) && frames == packetFrames;
                while (elapsed < frequency) {
                    elapsed += (frequency - elapsed < 7907 ? frequency - elapsed : 7907);
                    const U64 expected = elapsed * sampleRate / frequency;
                    exact &= clock.advance(elapsed, frequency, sampleRate, Align, packetFrames)
                        && clock.linearFrames == expected && clock.presentationFrames == expected
                        && clock.remainder == elapsed * sampleRate % frequency
                        && clock.packets(packetFrames) == expected / packetFrames;
                    // Independent absolute next-boundary calculation, with bounded
                    // products here; do not use the producer's scale helper as oracle.
                    const U64 boundary = (expected / packetFrames + 1) * packetFrames;
                    const U64 dueTick = (boundary * frequency + sampleRate - 1) / sampleRate;
                    const U64 expectedDelay = ((dueTick - elapsed) * Frequency + frequency - 1) / frequency;
                    exact &= clock.nextDelay(frequency, sampleRate, packetFrames, delay)
                        && delay == expectedDelay && delay > 0;
                    const U64 armTick = elapsed + (dueTick - elapsed) / 2;
                    const U64 armDelay = ((dueTick - armTick) * Frequency + frequency - 1) / frequency;
                    exact &= clock.nextDelayFrom(armTick, frequency, sampleRate, packetFrames, delay) && delay == armDelay;
                    clock.commitNotifications(packetFrames);
                }
                exact &= clock.linearFrames == sampleRate && clock.remainder == 0;
            }
        }
        check(("advertised rate exact QPC frames and next packet boundary " + std::to_string(sampleRate)).c_str(), exact);
    }
}

void stateEpochs() {
    Clock clock;
    check("7ms run has not completed 10ms packet", update(clock, 70000, 480) && clock.linearFrames == 336 && clock.packets(480) == 0);
    clock.resume(90000000); // PAUSE: no advance calls; exclude paused wall time.
    check("pause resume retains seven active milliseconds", update(clock, 90030000, 480) && clock.linearFrames == 480 && clock.packets(480) == 1);
    clock.notifiedPackets = 7;
    clock.setEos(480);
    clock.failed = true;
    clock.stop();
    check("STOP resets frames all phases EOS failure and notification epoch", clock.lastTicks == 0 && clock.remainder == 0 && clock.linearFrames == 0 && clock.presentationFrames == 0 && clock.notifiedPackets == 0 && clock.eosTarget == 0 && !clock.eos && !clock.ended && !clock.failed && !clock.terminalNotified);
    clock.resume(100000000);
    check("new epoch 3ms does not reuse previous seven milliseconds", update(clock, 100030000, 480) && clock.linearFrames == 144 && clock.packets(480) == 0);
    check("new epoch eventually completes its own 10ms packet", update(clock, 100100000, 480) && clock.linearFrames == 480 && clock.packets(480) == 1);

    clock.stop();
    check("fractional QPC tick creates a retained phase", update(clock, 1) && clock.linearFrames == 0 && clock.remainder == Rate);
    clock.resume(5000000);
    check("pause retains sub-frame phase without elapsed paused time", update(clock, 5000208) && clock.linearFrames == 1 && clock.remainder == 32000);
    clock.stop();
    clock.resume(6000000);
    check("STOP discards sub-frame phase in fresh epoch", update(clock, 6000208) && clock.linearFrames == 0 && clock.remainder == 9984000);
}

void eosTargets() {
    Clock clock;
    U64 target = 0, packet = 0, delay = 0;
    check("stopped stream expects packet zero", clock.expectedPacket(64, false, packet) && packet == 0);
    check("running stream writes after current packet", clock.expectedPacket(64, true, packet) && packet == 1);
    check("full second packet gives absolute end of ring", clock.packetTarget(packet, 64, 512, Align, target) && target == 128);
    clock.setEos(target);
    check("full ring EOS needs 1.333ms to first boundary", clock.nextDelay(Frequency, Rate, 64, delay) && delay == 13334);
    check("first half of full ring EOS keeps rendering", update(clock, 13334) && clock.linearFrames == 64 && !clock.ended);
    check("full ring tail EOS clamps and completes at modulo zero", update(clock, 40000) && clock.linearFrames == 128 && clock.linearFrames % 128 == 0 && clock.ended && clock.presentationFrames == 192 && clock.packets(64) == 2);
    check("presentation continues after EOS while linear count stops", update(clock, 50000) && clock.linearFrames == 128 && clock.presentationFrames == 240 && clock.packets(64) == 2);

    clock.stop();
    check("partial EOS length must be frame aligned", !clock.packetTarget(1, 64, 7, Align, target));
    check("EOS cannot exceed one packet", !clock.packetTarget(1, 64, 520, Align, target));
    check("one frame EOS has absolute future target", clock.packetTarget(1, 64, 8, Align, target) && target == 65);
    clock.setEos(target);
    check("partial EOS remains incomplete at packet start", update(clock, 13334) && !clock.ended && clock.linearFrames == 64);
    check("partial EOS schedules remaining frame", clock.nextDelay(Frequency, Rate, 64, delay) && delay == 208);
    check("partial EOS completes without counting an unrendered full packet", update(clock, 13542) && clock.ended && clock.linearFrames == 65 && clock.packets(64) == 1);
    check("past EOS target is rejected", !clock.packetTarget(0, 64, 0, Align, target));

    clock.stop();
    check("zero-length EOS at stream start is valid", clock.packetTarget(0, 64, 0, Align, target) && target == 0);
    clock.setEos(target);
    check("empty EOS is complete and requests terminal wakeup", clock.ended && clock.nextDelay(Frequency, Rate, 64, delay) && delay == 1);
    check("empty EOS adds no audio frames or packets", update(clock, 1) && clock.linearFrames == 0 && clock.packets(64) == 0 && clock.ended);

    clock.stop();
    check("zero-length future packet EOS is valid", clock.packetTarget(1, 64, 0, Align, target) && target == 64);
    clock.setEos(target);
    check("future empty EOS waits for previous packet", !clock.ended && update(clock, 13334) && clock.ended && clock.linearFrames == 64);

    clock.stop();
    clock.linearFrames = 120;
    check("ring position smaller than current frame wraps to next epoch", clock.ringTarget(16, 1024, Align, target) && target == 130);
    check("ring end equal buffer size is represented absolutely", clock.ringTarget(1024, 1024, Align, target) && target == 128);
    check("ring zero wraps to next boundary", clock.ringTarget(0, 1024, Align, target) && target == 128);
    clock.linearFrames = 128;
    check("ring end at cycle start means end of full next ring", clock.ringTarget(1024, 1024, Align, target) && target == 256);
    check("ring zero at cycle start can be immediate empty EOS", clock.ringTarget(0, 1024, Align, target) && target == 128);
    check("reject ring position beyond end", !clock.ringTarget(1032, 1024, Align, target));
    check("reject ring position within frame", !clock.ringTarget(1, 1024, Align, target));
}

void eosNotificationEpochs() {
    Clock clock;
    U64 target = 0, delay = 0;
    check("terminal regression target is frame65", clock.packetTarget(1, 64, 8, Align, target) && target == 65);
    clock.setEos(target);
    check("first EOS DPC has ordinary packet pending but no terminal", update(clock, 13334) && clock.linearFrames == 64 && clock.packetsPending(64) && !clock.terminalPending());
    clock.commitNotifications(64); // Production calls this only after KeSetEvent.
    check("ordinary emission keeps the one-frame EOS timer", !clock.packetsPending(64) && !clock.terminalNotified && clock.rearmAfterCallback() && clock.nextDelay(Frequency, Rate, 64, delay) && delay == 208);
    check("PAUSE advances to EOS without consuming terminal notification", update(clock, 13542) && clock.ended && clock.terminalPending() && clock.notifiedPackets == 1);
    clock.resume(5000000);
    check("RUN after PAUSE at EOS arms pending terminal callback", clock.needsTimer() && clock.nextDelay(Frequency, Rate, 64, delay) && delay == 1);
    check("pending terminal can emit without another full packet", update(clock, 5000001) && clock.terminalPending() && !clock.packetsPending(64));
    clock.commitNotifications(64);
    check("terminal emission is consumed once and timer stops", !clock.terminalPending() && clock.terminalNotified && !clock.needsTimer() && !clock.rearmAfterCallback());
    clock.resume(7000000);
    check("repeated RUN after terminal emission does not rearm", !clock.needsTimer() && !clock.nextDelay(Frequency, Rate, 64, delay));
    check("later position query does not revive notified EOS", update(clock, 7100000) && clock.ended && !clock.terminalPending() && clock.linearFrames == 65);

    clock.stop();
    check("STOP clears terminal delivered state", !clock.terminalNotified && !clock.terminalPending() && clock.needsTimer());
    check("query-first EOS target set", clock.packetTarget(1, 64, 8, Align, target));
    clock.setEos(target);
    check("position query first to EOS preserves ordinary and terminal pending", update(clock, 13542) && clock.packetsPending(64) && clock.terminalPending() && clock.notifiedPackets == 0);
    check("reading pending state never consumes it", clock.terminalPending() && clock.terminalPending() && clock.packetsPending(64) && clock.packetsPending(64));
    clock.commitNotifications(64);
    check("one callback emission can commit ordinary and terminal together", clock.notifiedPackets == 1 && !clock.packetsPending(64) && !clock.terminalPending() && !clock.needsTimer());

    clock.stop();
    clock.setEos(0);
    check("zero EOS is reached but initially undelivered", clock.ended && clock.terminalPending() && !clock.terminalNotified);
    clock.resume(100000);
    check("zero EOS still has exactly one terminal wakeup", clock.needsTimer() && clock.nextDelay(Frequency, Rate, 64, delay) && delay == 1);
    check("empty notification list keeps pending without terminal busy rearm", clock.terminalPending() && !clock.rearmAfterCallback() && clock.notifiedPackets == 0);
    clock.resume(200000); // Later valid RUN gets one fresh terminal attempt.
    check("undelivered zero EOS survives later RUN", clock.needsTimer() && clock.terminalPending() && clock.nextDelay(Frequency, Rate, 64, delay) && delay == 1);
    clock.commitNotifications(64);
    check("zero EOS event delivery adds no packet and prevents duplicate", !clock.terminalPending() && clock.notifiedPackets == 0 && !clock.needsTimer());
    clock.stop();
    clock.setEos(0);
    check("STOP starts a fresh zero EOS notification epoch", !clock.terminalNotified && clock.terminalPending() && clock.needsTimer());

    clock.stop();
    check("ordinary PAUSE query leaves packet cursor pending", update(clock, 13334) && clock.packetsPending(64) && clock.notifiedPackets == 0);
    clock.resume(1000000);
    check("ordinary pending survives resume and position queries", update(clock, 1000001) && clock.packetsPending(64) && !clock.terminalPending() && clock.needsTimer());
    clock.commitNotifications(64);
    check("ordinary pending is consumed only after event delivery", !clock.packetsPending(64) && clock.notifiedPackets == 1 && !clock.terminalNotified && clock.rearmAfterCallback());
}

void wireWrapAndOverflow() {
    Clock clock;
    U64 packet = 0, target = 0, value = 0, remainder = 0;
    clock.linearFrames = U64(0xffffffffu) * 64;
    clock.presentationFrames = clock.linearFrames;
    check("wire UINT32 wrap retains absolute packet epoch", clock.expectedPacket(64, true, packet) && packet == 0x100000000ULL && static_cast<U32>(packet) == 0);
    check("EOS after wire wrap targets later absolute audio", clock.packetTarget(packet, 64, 512, Align, target) && target == 0x100000001ULL * 64);
    clock.setEos(target);
    check("frame advancement crosses wire wrap without reset", update(clock, 40000) && clock.ended && clock.linearFrames == target && clock.packets(64) == 0x100000001ULL);
    check("reject zero QPC divisor", !scale(1, Rate, 0, 0, value, remainder));
    check("reject invalid fractional carry", !scale(1, Rate, Frequency, Frequency, value, remainder));
    check("large integral duration avoids unnecessary multiply overflow", scale(Max, 1, Max, 0, value, remainder) && value == 1 && remainder == 0);
    check("reject actual integral scale overflow", !scale(Max, 2, 1, 0, value, remainder));
    check("reject fractional intermediate overflow", !scale(Max - 1, Max, Max, 0, value, remainder));
    check("reject checked addition overflow", !add(Max, 1, value));
    check("reject checked multiplication overflow", !multiply(Max, 2, value));

    clock.stop();
    clock.resume(10);
    check("reject backwards QPC without mutating phase", !update(clock, 9) && clock.lastTicks == 10 && clock.linearFrames == 0);
    check("reject zero frequency without mutating state", !update(clock, 11, 64, 0) && clock.lastTicks == 10);
    clock.stop();
    clock.presentationFrames = Max / Align;
    check("reject frame-to-byte position overflow transactionally", !update(clock, 10000) && clock.linearFrames == 0 && clock.presentationFrames == Max / Align && clock.lastTicks == 0);
    clock.stop();
    clock.linearFrames = Max;
    check("reject absolute expected packet overflow", !clock.expectedPacket(1, true, packet));
    clock.stop();
    check("reject EOS absolute product overflow", !clock.packetTarget(Max, 64, 0, Align, target));
    check("reject EOS byte position overflow", !clock.packetTarget(Max / Align, 1, Align, Align, target));
    check("reject timer boundary multiply overflow", !clock.nextDelay(Max, Rate, 64, value));
    check("reject timer unsupported parameters", !clock.nextDelay(Frequency, Rate, 0, value) && !clock.nextDelay(0, Rate, 64, value) && !clock.nextDelay(Frequency, 0, 64, value));
    clock.failed = true;
    check("latched arithmetic fault blocks progression and timer", !update(clock, 10000) && !clock.nextDelay(Frequency, Rate, 64, value));
}
} // namespace

int main(int argc, char** argv) {
    buffersAndBoundaries(); chunkingAndLateDpc(); advertisedRateClocks(); stateEpochs(); eosTargets(); eosNotificationEpochs(); wireWrapAndOverflow();
    std::size_t failures = 0;
    for (const auto& result : results) {
        failures += result.passed ? 0u : 1u;
        std::cout << (result.passed ? "PASS " : "FAIL ") << result.name << '\n';
    }
    if (argc > 1) {
        std::ofstream report(argv[1]);
        if (!report) { std::cerr << "Cannot write test report\n"; return 2; }
        report << "{\"offlineOnly\":true,\"kernelExecuted\":false,\"checks\":" << results.size()
               << ",\"failures\":" << failures << ",\"results\":[";
        for (std::size_t i = 0; i < results.size(); ++i) {
            if (i) report << ',';
            report << "{\"name\":\"" << results[i].name << "\",\"passed\":" << (results[i].passed ? "true" : "false") << '}';
        }
        report << "]}\n";
    }
    std::cout << results.size() << " offline integer timing checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
