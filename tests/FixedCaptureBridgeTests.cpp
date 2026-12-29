#include "transport/FixedCaptureBridge.h"
#include <array>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <thread>
#include <atomic>
#include <chrono>

namespace { thread_local bool monitor = false; thread_local uint64_t allocations = 0; }
void* operator new(size_t n) { if (monitor) ++allocations; if (auto p = std::malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

int main()
{
    using Bridge = aura::FixedCaptureBridge;
    using Admission = Bridge::Admission;
    int checks = 0, failures = 0;
    auto check = [&](const char* name, bool pass) { ++checks; failures += !pass;
        std::cout << (pass ? "PASS " : "FAIL ") << name << '\n'; };
    Bridge actual, reference;
    Bridge::Config config;
    config.maximumPacketFrames = 1024;
    config.rawTargetFrames = 2048;
    config.driftCorrection = false;
    const auto rejected = actual.prepare(config);
    check("old2048 cannot hide fixed future support", !rejected.accepted
        && rejected.firstOutputRequiredRawFrames > 2048 && rejected.minimumRawTargetFrames > rejected.firstOutputRequiredRawFrames);
    std::cout << "firstRaw=" << rejected.firstOutputRequiredRawFrames
        << " requiredRaw=" << rejected.minimumRawTargetFrames << '\n';
    std::array<float,1024> left{}, right{}, gapLeft{}, gapRight{};
    for (size_t n = 0; n < left.size(); ++n) { left[n] = float(.1 * std::sin(double(n) * .07)); right[n] = -left[n]; }
    const float* packet[2]{left.data(),right.data()};
    const float* gap[2]{gapLeft.data(),gapRight.data()};
    check("failed prepare leaves no usable stream", actual.push(packet,1024) == Admission::unprepared);
    config.rawTargetFrames = 10000;
    const auto prepared = actual.prepare(config);
    check("explicit feasible raw and converted budgets prepare", prepared.accepted && reference.prepare(config).accepted);
    const auto normalized = actual.normalizedDiagnostics();
    check("normalized diagnostics never hide raw future in nominal startup", normalized.targetFrames == 512
        && normalized.nominalStartupSeconds == 512. / 44100 && normalized.recoveryBudgetOutputFrames == 0
        && normalized.status == aura::ClockBridge::Status::priming);
    Bridge wideQuantum;
    auto wide = config; wide.maximumRenderFrames = 441;
    check("unsupported startup quantum cannot slip through small FIFO target", !wideQuantum.prepare(wide).accepted);
    wide.normalizedTargetFrames = 1024; wide.rawTargetFrames = 13000;
    check("explicit larger ready FIFO admits441 frame quantum", wideQuantum.prepare(wide).accepted);
    bool wideSeed = true;
    for (int n=0;n<18;++n) wideSeed &= wideQuantum.push(packet,1000) == Admission::accepted;
    std::array<float,441> wideLeft{},wideRight{};
    float* wideOutput[2]{wideLeft.data(),wideRight.data()};
    check("prepared441 frame first output is actually source backed", wideSeed && wideQuantum.render(wideOutput,441));
    check("unprepared larger render rejects without consuming source", !actual.render(wideOutput,441)
        && !actual.faulted() && actual.outstandingRawFrames() == 0);
    const auto grid = actual.rawGrid(uint64_t(44100) * 86400);
    const auto fractional = actual.rawGrid(1);
    check("24hour nominal grid has no cumulative rounded drift", grid.whole == uint64_t(192000) * 86400
        && grid.remainder == 0 && fractional.whole == 4 && fractional.remainder == 52 && fractional.denominator == 147);
    bool seeded = true;
    allocations = 0; monitor = true;
    for (int n=0;n<18;++n) seeded &= actual.push(packet,1000) == Admission::accepted
        && reference.push(packet,1000) == Admission::accepted;
    monitor = false;
    check("fixed future is retained in original raw backlog", seeded && actual.outstandingRawFrames() == 18000);
    const auto accepted = actual.acceptedRawFrames(), converted = actual.convertedFrames();
    check("whole repair rejected before irreversible consumption", actual.repair(gap,1024,packet,1024) == Admission::bufferBudget
        && actual.acceptedRawFrames() == accepted && actual.convertedFrames() == converted && !actual.faulted());
    left.back() = std::numeric_limits<float>::quiet_NaN();
    check("late invalid packet cannot consume earlier gap", actual.repair(gap,1,packet,1024) == Admission::invalidData
        && actual.acceptedRawFrames() == accepted && actual.convertedFrames() == converted);
    left.back() = float(.1 * std::sin(1023. * .07));
    std::array<float,256> outLeft{},outRight{},refLeft{},refRight{};
    float* output[2]{outLeft.data(),outRight.data()};
    float* expected[2]{refLeft.data(),refRight.data()};
    bool identical = true;
    Bridge::Observation observed;
    monitor = true;
    for (int n=0;n<5;++n)
    {
        identical &= actual.render(output,256,&observed) && reference.render(expected,256);
        identical &= outLeft == refLeft && outRight == refRight;
    }
    monitor = false;
    check("both rejected calls preserve future filter PCM exactly", identical);
    check("raw ledger releases nominal content not normalized frame count",
        observed.rawGridAfter.whole == 5572 && observed.rawGridAfter.remainder == 116
        && actual.outstandingRawFrames() == 18000 - 5572);
    monitor = true;
    const auto repaired = actual.repair(gap,100,packet,900);
    std::array<float,1000> joinedLeft{}, joinedRight{};
    for (unsigned n=0;n<900;++n) { joinedLeft[n+100] = left[n]; joinedRight[n+100] = right[n]; }
    const float* ordinaryJoined[2]{joinedLeft.data(), joinedRight.data()};
    const auto independent = reference.push(ordinaryJoined,1000);
    bool repairedSame = repaired == Admission::accepted && independent == Admission::accepted;
    for (int n=0;n<3;++n)
    {
        repairedSame &= actual.render(output,256) && reference.render(expected,256);
        repairedSame &= outLeft == refLeft && outRight == refRight;
    }
    monitor = false;
    check("consumer frees real repair budget and complete batch matches reference", repairedSame);
    check("prepared push repair render use no C++ new", allocations == 0);

    Bridge crowded, crowdedReference;
    bool bounded = crowded.prepare(config).accepted && crowdedReference.prepare(config).accepted;
    unsigned admitted = 0;
    Admission blocked = Admission::accepted;
    for (;admitted<200;++admitted)
    {
        blocked = crowded.push(packet,1024);
        if (blocked != Admission::accepted) break;
        bounded &= crowdedReference.push(packet,1024) == Admission::accepted;
    }
    check("conservative ring reservation rejects without route fault", bounded && admitted < 200
        && blocked == Admission::noSpace && !crowded.faulted()
        && crowded.acceptedRawFrames() == crowdedReference.acceptedRawFrames());
    bool resumed = true;
    for (int n=0;n<4;++n)
    {
        resumed &= crowded.render(output,256) && crowdedReference.render(expected,256);
        resumed &= outLeft == refLeft && outRight == refRight;
    }
    resumed &= crowded.push(packet,1024) == Admission::accepted
        && crowdedReference.push(packet,1024) == Admission::accepted;
    resumed &= crowded.render(output,256) && crowdedReference.render(expected,256);
    resumed &= outLeft == refLeft && outRight == refRight;
    check("noSpace retry resumes exact chronology after consumer release", resumed);
    for (int n=0;n<100 && !crowded.faulted();++n) crowded.render(output,256);
    check("running source shortage is terminal no healthy silent recovery", crowded.faulted()
        && crowded.push(packet,1024) == Admission::faulted);
    check("terminal failed source cannot generate source backed output", !crowded.render(output,256)
        && outLeft == std::array<float,256>{} && outRight == std::array<float,256>{});

    Bridge largePackets, smallPackets;
    auto smaller = config; smaller.maximumPacketFrames = 256;
    bool partitioned = largePackets.prepare(config).accepted && smallPackets.prepare(smaller).accepted;
    for (uint64_t base=0;base<16384;base+=1024)
    {
        for (uint64_t n=0;n<1024;++n) { left[size_t(n)] = float(.125 * std::sin(double(base+n) * .6544984694978736)); right[size_t(n)] = float(.125 * std::cos(double(base+n) * .6544984694978736)); }
        partitioned &= largePackets.push(packet,1024) == Admission::accepted;
        for (unsigned at=0;at<1024;at+=256)
        {
            const float* part[2]{left.data()+at,right.data()+at};
            partitioned &= smallPackets.push(part,256) == Admission::accepted;
        }
    }
    for (int n=0;n<5;++n)
    {
        partitioned &= largePackets.render(output,256) && smallPackets.render(expected,256);
        partitioned &= outLeft == refLeft && outRight == refRight;
    }
    check("different capture partitions preserve exact fixed phase and stereo PCM", partitioned);

    Bridge concurrent;
    check("single ring dual callback prepare", concurrent.prepare(config).accepted);
    std::atomic<uint64_t> normalizedPublished {0};
    std::atomic<bool> stop {false}, threadFailure {false};
    std::atomic<uint64_t> producerAllocations {0};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::thread capture([&]
    {
        std::array<float,1024> inputLeft{},inputRight{};
        const float* input[2]{inputLeft.data(),inputRight.data()};
        uint64_t originalIndex = 0;
        allocations = 0; monitor = true;
        while (!stop.load(std::memory_order_acquire))
        {
            for (uint64_t n=0;n<1024;++n) { inputLeft[size_t(n)] = float(.1 * std::sin(double(originalIndex+n)*.02)); inputRight[size_t(n)] = -inputLeft[size_t(n)]; }
            const auto result = concurrent.push(input,1024);
            if (result == Admission::accepted)
            {
                originalIndex += 1024;
                normalizedPublished.store(concurrent.convertedFrames(),std::memory_order_release);
            }
            else if (result != Admission::noSpace) { threadFailure.store(true,std::memory_order_release); break; }
            if (std::chrono::steady_clock::now() > deadline) { threadFailure.store(true,std::memory_order_release); break; }
            if (result == Admission::noSpace) std::this_thread::yield();
        }
        monitor = false; producerAllocations.store(allocations,std::memory_order_release);
    });
    bool concurrentHealthy = true;
    allocations = 0; monitor = true;
    for (uint64_t block=0;block<100;++block)
    {
        // Known published normalized count, never a consumer diagnostics
        // snapshot or an unsynchronized read of producer-owned raw counters.
        while (normalizedPublished.load(std::memory_order_acquire) < block*256+768
            && !threadFailure.load(std::memory_order_acquire) && std::chrono::steady_clock::now() <= deadline)
            std::this_thread::yield();
        if (threadFailure.load(std::memory_order_acquire) || std::chrono::steady_clock::now() > deadline)
        { concurrentHealthy = false; break; }
        concurrentHealthy &= concurrent.render(output,256,&observed) && observed.normalized.sourceBacked;
        for (unsigned n=0;n<256;++n) concurrentHealthy &= std::isfinite(outLeft[n]) && outRight[n] == -outLeft[n];
        if (!concurrentHealthy) break;
    }
    monitor = false; const auto consumerAllocations = allocations;
    stop.store(true,std::memory_order_release); capture.join();
    check("real capture render threads preserve source backed stereo without fault", concurrentHealthy
        && !threadFailure.load() && !concurrent.faulted());
    check("both prepared callbacks avoid C++ new", consumerAllocations == 0 && producerAllocations.load() == 0);
    std::cout << checks << " checks, " << failures << " failed\n";
    return failures ? 1 : 0;
}
