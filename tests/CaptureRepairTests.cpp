#include "transport/ClockBridge.h"
#include "transport/CaptureContinuity.h"
#include "transport/CaptureGapConcealment.h"
#include <array>
#include <cmath>
#include <iostream>
#include <limits>

int main()
{
    using Bridge = aura::ClockBridge;
    using Result = Bridge::CaptureRepairResult;
    int count = 0, failed = 0;
    auto check = [&](const char* name, bool passed) { ++count; if (!passed) ++failed;
        std::cout << (passed ? "PASS " : "FAIL ") << name << '\n'; };
    std::array<float, 8192> left{}, right{}, gapLeft{}, gapRight{};
    left.fill(.125f); right.fill(-.25f);
    const float* pcm[2]{left.data(), right.data()};
    float* mutablePcm[2]{left.data(), right.data()};
    float* mutableGap[2]{gapLeft.data(), gapRight.data()};
    const float* gap[2]{gapLeft.data(), gapRight.data()};
    aura::transport::CaptureContinuity timeline;
    check("default short budget still rejects actual larger gap", timeline.reset(48000)
        && timeline.commit(11432219,480,true) && !timeline.inspect(11435739,480,true,true,48000).accepted);
    check("selected prefill permits exact actual marked gap", timeline.reset(48000,4096)
        && timeline.commit(11432219,480,true)
        && timeline.inspect(11435739,480,true,true,48000).missingFrames == 3040);
    check("accepted actual gap can commit unchanged device chronology", timeline.commit(11435739,480,true)
        && timeline.expectedPosition() == 11436219);
    check("larger-than-selected gap still rejected", !timeline.inspect(11440316,480,true,true,48000).accepted);
    check("oversized capture-array budget cannot configure", !timeline.reset(48000,8193));
    Bridge actual, reference;
    check("prepare unchanged SRC and budget", actual.prepare(48000,48000,8192,4096,false)
        && reference.prepare(48000,48000,8192,4096,false));
    check("seed actual event's conservative occupancy", actual.push(pcm,4635) && reference.push(pcm,4635));
    aura::transport::CaptureGapConcealment fade;
    fade.processPacket(mutablePcm,480,false);
    const bool bridged = fade.renderGap(mutableGap,3040,48000,pcm);
    fade.processPacket(mutablePcm,480,!bridged);
    check("long recorded gap contains both fades while retaining the first intact sample",
        bridged && gapLeft[64] == 0 && gapRight[2975] == 0
        && gapLeft[3039] > .124f && gapRight[3039] < -.248f
        && left[0] == .125f && right[0] == -.25f);
    check("actual3040+480 repair is admitted under two prefill budgets",
        actual.pushCaptureRepair(gap,3040,pcm,480) == Result::accepted);
    check("independent ordinary concatenation reference", reference.push(gap,3040) && reference.push(pcm,480));
    const auto published = actual.diagnostics().pushedFrames;
    check("repeat gap cannot accumulate beyond repair queue budget",
        actual.pushCaptureRepair(gap,50,pcm,480) == Result::bufferBudget
        && actual.diagnostics().pushedFrames == published);
    std::array<float,512> outL{},outR{},refL{},refR{};
    float* output[2]{outL.data(),outR.data()}; float* expected[2]{refL.data(),refR.data()};
    bool same = true;
    for (int block=0; block<14; ++block)
    {
        same &= actual.render(output,512) && reference.render(expected,512);
        same &= outL == refL && outR == refR;
    }
    check("repaired source timeline produces exact ordinary SRC reference PCM",same);
    left[479] = std::numeric_limits<float>::quiet_NaN();
    check("invalid late packet sample never partially publishes gap",
        actual.pushCaptureRepair(gap,50,pcm,480) == Result::invalidData
        && actual.diagnostics().pushedFrames == published);
    left[479] = .125f;
    check("consumer release makes repair room without resetting SRC",
        actual.pushCaptureRepair(gap,50,pcm,480) == Result::accepted);
    check("gap exceeds selected target even if storage exists",
        actual.pushCaptureRepair(gap,4097,pcm,480) == Result::invalidData);
    check("oversized packet cannot enter joined publication",
        actual.pushCaptureRepair(gap,1,pcm,8193) == Result::invalidData);
    Bridge full;
    check("small-target capacity setup",full.prepare(48000,48000,8192,512,false));
    const auto capacity = full.diagnostics().capacityFrames;
    uint32_t fill = capacity - 127;
    bool seeded = true;
    while(fill) { const auto n=std::min(fill,8192u); seeded &= full.push(pcm,n); fill-=n; }
    check("whole repair preflights physical storage independently", seeded
        && full.pushCaptureRepair(gap,1,pcm,1) == Result::noSpace
        && full.diagnostics().pushedFrames == capacity-127);
    Bridge faulted;
    faulted.prepare(48000,48000,8192,512,false); faulted.push(pcm,512);
    const bool first = faulted.render(output,256); const bool under = !faulted.render(output,256);
    check("already latched SRC shortage cannot be repaired in place",first && under
        && faulted.pushCaptureRepair(gap,1,pcm,480) == Result::faulted);
    bool fixedFrames = true;
    for (const auto rate : {44100u,48000u,88200u,96000u,176400u,192000u})
    {
        fixedFrames &= timeline.reset(rate,4096) && timeline.commit(0,480,true);
        const auto decision = timeline.inspect(3520,480,true,true,rate);
        fixedFrames &= decision.accepted && decision.missingFrames == 3040 && timeline.commit(3520,480,true);
    }
    check("selected input-frame budget stays correct across six nominal rates",fixedFrames);
    for (const auto rates : {std::array<unsigned,2>{44100,192000},std::array<unsigned,2>{192000,44100}})
    {
        Bridge converted, ordinary;
        bool identical = converted.prepare(rates[0],rates[1],8192,4096,false)
            && ordinary.prepare(rates[0],rates[1],8192,4096,false)
            && converted.push(pcm,4635) && ordinary.push(pcm,4635)
            && converted.pushCaptureRepair(gap,3040,pcm,480) == Result::accepted
            && ordinary.push(gap,3040) && ordinary.push(pcm,480);
        for (int block=0;block<2;++block)
        {
            identical &= converted.render(output,512) && ordinary.render(expected,512);
            identical &= outL == refL && outR == refR;
        }
        check("joined repair matches ordinary PCM at extreme conversion ratio",identical);
    }
    Bridge wrapped, wrappedReference;
    bool wrappedSame = wrapped.prepare(48000,48000,8192,4096,false)
        && wrappedReference.prepare(48000,48000,8192,4096,false)
        && wrapped.push(pcm,4635) && wrappedReference.push(pcm,4635);
    for(int iteration=0;iteration<100;++iteration)
    {
        wrappedSame &= wrapped.pushCaptureRepair(gap,300,pcm,480) == Result::accepted
            && wrappedReference.push(gap,300) && wrappedReference.push(pcm,480);
        for(const auto frames : {512u,268u})
        {
            wrappedSame &= wrapped.render(output,frames) && wrappedReference.render(expected,frames);
            for(uint32_t i=0;i<frames;++i) wrappedSame &= outL[i] == refL[i] && outR[i] == refR[i];
        }
    }
    check("repeated repairs preserve PCM across circular storage wraps",wrappedSame);
    {
        left.fill(.125f); right.fill(-.25f);
        aura::transport::CaptureGapConcealment shortGap;
        std::array<float, 64> tailLeft{}, tailRight{};
        tailLeft.fill(-.375f); tailRight.fill(.625f);
        float* tail[2]{tailLeft.data(), tailRight.data()};
        for (const auto rate : {44100u, 48000u, 96000u})
        {
            shortGap.processPacket(tail, 64, false);
            const auto originalLeft = left, originalRight = right;
            const auto missing = rate / 2000;
            const bool interpolated = shortGap.renderGap(mutableGap, missing, rate, pcm);
            shortGap.processPacket(mutablePcm, 480, !interpolated);
            bool bounded = interpolated;
            for (uint32_t frame = 0; frame < missing; ++frame)
            {
                const auto weight = float(frame + 1) / float(missing + 1);
                bounded &= std::abs(gapLeft[frame] - (-.375f + weight * .5f)) < 1.e-6f
                    && std::abs(gapRight[frame] - (.625f - weight * .875f)) < 1.e-6f;
            }
            check("half-millisecond stereo gap preserves the entire following packet",
                bounded && left == originalLeft && right == originalRight);
        }
        shortGap.processPacket(mutablePcm, 1, true);
        check("a short gap cannot skip an incomplete recovery fade", !shortGap.renderGap(mutableGap,1,48000,pcm));
    }
    {
        using Concealment = aura::transport::CaptureGapConcealment;
        bool intact = true, smooth = true;
        for (const auto rate : {44100u, 48000u, 96000u})
        {
            for (uint32_t missing = rate / 2000 + 1; missing < 2 * Concealment::rampFrames; ++missing)
            {
                Concealment concealment;
                left.fill(.25f); right.fill(-.625f);
                concealment.processPacket(mutablePcm, 480, false);
                for (uint32_t i = 0; i < 480; ++i)
                {
                    left[i] = i % 2 ? -.5f : .5f;
                    right[i] = i % 3 ? .625f : -.25f;
                }
                const auto originalLeft = left, originalRight = right;
                const bool contained = concealment.renderGap(mutableGap, missing, rate, pcm, 480);
                concealment.processPacket(mutablePcm, 480, !contained);
                intact &= contained && left == originalLeft && right == originalRight;
                for (uint32_t i = 0; i < missing; ++i)
                    smooth &= gapLeft[i] > .25f && gapLeft[i] < .5f
                        && gapRight[i] > -.625f && gapRight[i] < -.25f
                        && (i == 0 || (gapLeft[i] > gapLeft[i - 1] && gapRight[i] > gapRight[i - 1]));
                smooth &= gapLeft[0] - .25f < .002f && .5f - gapLeft[missing - 1] < .002f
                    && gapRight[0] + .625f < .002f && -.25f - gapRight[missing - 1] < .002f;
            }
        }
        check("short confirmed gaps preserve every sample of the recovered stereo transient", intact);
        check("short confirmed gaps have bounded monotonic channel-specific transitions", smooth);
    }
    {
        // A confirmed 284-frame WASAPI gap preceded the next intact packet.
        // Preserve its independent stereo transient, including the first sample.
        constexpr uint32_t missing = 284, packetFrames = 80;
        using Concealment = aura::transport::CaptureGapConcealment;
        Concealment concealment;
        left.fill(.125f); right.fill(-.25f);
        concealment.processPacket(mutablePcm, packetFrames, false);
        for (uint32_t i = 0; i < packetFrames; ++i)
        {
            left[i] = (i % 7 < 3 ? -.5f : .25f);
            right[i] = (i % 5 < 2 ? .375f : -.125f);
        }
        const auto originalLeft = left, originalRight = right;
        const bool preserved = concealment.renderGap(mutableGap, missing, 48000, pcm);
        concealment.processPacket(mutablePcm, packetFrames, !preserved);
        bool bounded = true, quietMiddle = true;
        for (uint32_t i = 0; i < missing; ++i)
        {
            bounded &= gapLeft[i] >= -.5f && gapLeft[i] <= .125f
                && gapRight[i] >= -.25f && gapRight[i] <= .375f;
            if (i >= Concealment::rampFrames && i < missing - Concealment::rampFrames)
                quietMiddle &= gapLeft[i] == 0.f && gapRight[i] == 0.f;
        }
        check("284-frame gap keeps both recovered channels byte-identical", preserved
            && left == originalLeft && right == originalRight);
        check("both sides of the gap approach the correct channel with bounded smooth ramps",
            bounded && quietMiddle && std::abs(gapLeft[0] - .125f) < .001f
            && std::abs(gapRight[0] + .25f) < .001f
            && std::abs(gapLeft[missing - 1] + .5f) < .001f
            && std::abs(gapRight[missing - 1] - .375f) < .001f);
        concealment.processPacket(mutablePcm, 1, true);
        check("incomplete recovery still takes the conservative path for a long gap",
            !concealment.renderGap(mutableGap, missing, 48000, pcm));
    }
    {
        constexpr uint32_t period = 32, missing = 698, packet = 480;
        using Concealment = aura::transport::CaptureGapConcealment;
        const auto leftAt = [](uint32_t n) { return float((n % period) * 3 % period) / 64 - .25f; };
        const auto rightAt = [](uint32_t n) { return float((n % period) * 5 % period) / 64 - .125f; };
        for (const int alteration : {0, 1, 2, 3, 4})
        {
            Concealment concealment;
            constexpr uint32_t onset = 7 * packet;
            for (uint32_t off = 0; off < onset; off += packet)
            {
                for (uint32_t n = 0; n < packet; ++n)
                {
                    left[n] = leftAt(off + n);
                    right[n] = rightAt(off + n);
                }
                concealment.processPacket(mutablePcm, packet, false, off != 0 && alteration != 4);
            }
            for (uint32_t n = 0; n < packet; ++n)
            {
                left[n] = leftAt(onset + missing + n + (alteration == 1 ? 1 : 0));
                right[n] = rightAt(onset + missing + n);
            }
            if (alteration == 2) right[period + 7] += .01f;
            const auto followingLeft = left, followingRight = right;
            bool waveform = false;
            const auto gap = alteration == 3 ? 961u : missing;
            const auto following = alteration == 4 ? 32u : packet;
            const bool contained = concealment.renderGap(mutableGap, gap, 48000, pcm, following, &waveform);
            concealment.processPacket(mutablePcm, packet, !contained);
            if (alteration == 0)
            {
                bool exact = waveform;
                for (uint32_t n = 0; n < missing; ++n)
                    exact &= gapLeft[n] == leftAt(onset + n) && gapRight[n] == rightAt(onset + n);
                check("exact repeat fills a 698-frame gap across history wrap without touching real samples",
                    exact && contained && left == followingLeft && right == followingRight);
            }
            else check("phase changes, stereo changes, overlong losses and short context retain the fade",
                !waveform && contained && gapLeft[gap / 2] == 0 && gapRight[gap / 2] == 0
                && left == followingLeft && right == followingRight);
        }
    }
    std::cout << count << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
