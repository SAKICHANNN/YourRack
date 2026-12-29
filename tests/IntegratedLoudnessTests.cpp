#include "audio/IntegratedLoudness.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <vector>

#ifdef AURA_INTEGRATED_TEST_STANDALONE
namespace
{
bool trackAllocations = false;
bool failNextAllocation = false;
size_t trackedAllocations = 0;
size_t trackedDeallocations = 0;
}

void* operator new(std::size_t size)
{
    if (failNextAllocation)
    {
        failNextAllocation = false;
        throw std::bad_alloc();
    }
    if (trackAllocations)
        ++trackedAllocations;
    if (void* memory = std::malloc(size == 0 ? 1 : size))
        return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept
{
    if (trackAllocations && memory != nullptr)
        ++trackedDeallocations;
    std::free(memory);
}
void operator delete[](void* memory) noexcept { ::operator delete(memory); }
void operator delete(void* memory, std::size_t) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, std::size_t) noexcept { ::operator delete(memory); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try { return ::operator new(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    try { return ::operator new[](size); } catch (...) { return nullptr; }
}
void operator delete(void* memory, const std::nothrow_t&) noexcept { ::operator delete(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { ::operator delete[](memory); }
#endif

namespace aura
{
namespace
{
struct Checks
{
    int count = 0;
    int failed = 0;

    void require(bool success, const char* description)
    {
        ++count;
        if (!success)
        {
            ++failed;
            if (failed <= 32)
                std::printf("FAIL: %s\n", description);
        }
    }
};

// Independent stored-history oracle: two complete passes, long-double sums,
// and no search tree, production helper, bins, or cached gate membership.
double reference(const std::vector<double>& history)
{
    const long double absolute = std::pow(10.0L, (-70.0L + 0.691L) / 10.0L);
    long double firstSum = 0.0L;
    uint64_t firstCount = 0;
    for (double energy : history)
    {
        if (static_cast<long double>(energy) >= absolute)
        {
            firstSum += static_cast<long double>(energy);
            ++firstCount;
        }
    }
    if (firstCount == 0)
        return -std::numeric_limits<double>::infinity();
    const long double threshold = std::max(absolute,
        (firstSum / static_cast<long double>(firstCount)) / 10.0L);
    long double secondSum = 0.0L;
    uint64_t secondCount = 0;
    for (double energy : history)
    {
        if (static_cast<long double>(energy) >= threshold)
        {
            secondSum += static_cast<long double>(energy);
            ++secondCount;
        }
    }
    return static_cast<double>(-0.691L
        + 10.0L * std::log10(secondSum / static_cast<long double>(secondCount)));
}

bool sameLoudness(double actual, double expected, double tolerance = 2.0e-11)
{
    if (std::isinf(expected))
        return actual == expected;
    return std::isfinite(actual) && std::abs(actual - expected) <= tolerance;
}

uint64_t nextRandom(uint64_t& state)
{
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * UINT64_C(2685821657736338717);
}

void checkHistory(Checks& checks, const std::vector<double>& energies, const char* description)
{
    IntegratedLoudness meter;
    checks.require(meter.prepare(energies.size()), "history preparation");
    std::vector<double> prefix;
    prefix.reserve(energies.size());
    uint64_t accepted = 0;
    const double gate = std::pow(10.0, (-70.0 + 0.691) / 10.0);
    for (size_t i = 0; i < energies.size(); ++i)
    {
        meter.addBlock(energies[i]);
        prefix.push_back(energies[i]);
        if (energies[i] >= gate)
            ++accepted;
        if (i % 7 == 0 || i + 1 == energies.size())
        {
            checks.require(meter.valid() && !meter.full(), description);
            checks.require(meter.acceptedBlocks() == accepted, "accepted count matches absolute gate");
            checks.require(sameLoudness(meter.loudness(), reference(prefix)), description);
        }
    }
}

void lifecycleAndGates(Checks& checks)
{
    IntegratedLoudness meter;
    checks.require(!meter.prepared() && !meter.valid() && !meter.full(), "initial unprepared state");
    checks.require(std::isinf(meter.loudness()) && meter.loudness() < 0.0,
        "unprepared loudness is negative infinity");
    meter.addBlock(1.0);
    meter.invalidate();
    checks.require(meter.acceptedBlocks() == 0 && !meter.valid(), "unprepared input has no history");
    checks.require(!meter.prepare(0) && !meter.prepared(), "zero capacity rejected");
    checks.require(!meter.prepare(IntegratedLoudness::defaultCapacity + 1) && !meter.prepared(),
        "oversized capacity rejected");
    checks.require(meter.prepare(8) && meter.valid(), "empty prepared state valid");
    const double gate = std::pow(10.0, (-70.0 + 0.691) / 10.0);
    meter.addBlock(0.0);
    meter.addBlock(-0.0);
    meter.addBlock(std::numeric_limits<double>::denorm_min());
    meter.addBlock(std::nextafter(gate, 0.0));
    checks.require(meter.valid() && meter.acceptedBlocks() == 0
        && meter.loudness() == -std::numeric_limits<double>::infinity(),
        "zero, subnormal, and just-below absolute gate do not count");
    meter.addBlock(gate);
    checks.require(meter.acceptedBlocks() == 1 && sameLoudness(meter.loudness(), -70.0),
        "absolute gate equality is included");
    meter.addBlock(std::nextafter(gate, std::numeric_limits<double>::infinity()));
    checks.require(meter.acceptedBlocks() == 2 && meter.valid(), "above absolute gate included");
    meter.reset();
    checks.require(meter.prepared() && meter.valid() && !meter.full()
        && meter.acceptedBlocks() == 0 && std::isinf(meter.loudness()), "reset clears history without release");
    meter.addBlock(1.0);
    checks.require(sameLoudness(meter.loudness(), -0.691), "unit energy calibration");
    meter.addBlock(1.0);
    checks.require(meter.acceptedBlocks() == 2 && sameLoudness(meter.loudness(), -0.691),
        "duplicate energies retain multiplicity");
    meter.release();
    checks.require(!meter.prepared() && !meter.valid() && !meter.full()
        && meter.acceptedBlocks() == 0 && std::isinf(meter.loudness()), "release clears ownership and observation");
    checks.require(meter.prepare(1), "prepare after release");
    meter.addBlock(0.25);
    checks.require(sameLoudness(meter.loudness(), -0.691 + 10.0 * std::log10(0.25)),
        "new preparation starts new history");
    checks.require(!meter.prepare(0) && !meter.prepared() && meter.acceptedBlocks() == 0,
        "failed reprepare does not retain previous pool or history");

    checkHistory(checks, { 1.0 / 64.0, 1.0, 1.0 / 64.0 }, "relative gate excludes quiet blocks");
    checkHistory(checks, { 1.0, 19.0 }, "relative gate equality is included");
    checkHistory(checks, { std::nextafter(1.0, 0.0), 19.0 },
        "one-ULP below relative gate is excluded");
    checkHistory(checks, { std::nextafter(1.0, 2.0), 19.0 },
        "one-ULP above relative gate is included");
    std::vector<double> reentry(65, 1.0 / 64.0);
    reentry[1] = 1.0;
    checkHistory(checks, reentry, "relative gate recomputation admits earlier quiet blocks");

    // A tiny movement around the relative gate changes membership of a large
    // population. A 0.1 LU midpoint histogram cannot stand in for this oracle.
    constexpr size_t quietCount = 1000;
    const double boundary = 0.1 / (static_cast<double>(quietCount + 1) - 0.1 * quietCount);
    for (double scale : { 1.0 - 1.0e-8, 1.0 + 1.0e-8 })
    {
        std::vector<double> history(quietCount + 1, boundary * scale);
        history.front() = 1.0;
        checkHistory(checks, history, "near-relative-gate population follows exact membership");
    }
}

void ordersAndRotations(Checks& checks)
{
    // Four minimal rotation shapes, including duplicate updates after rotation.
    for (const auto& order : std::vector<std::vector<double>> {
        { 1.0, 2.0, 3.0, 2.0 }, { 3.0, 2.0, 1.0, 2.0 },
        { 3.0, 1.0, 2.0, 1.0 }, { 1.0, 3.0, 2.0, 3.0 } })
        checkHistory(checks, order, "single and double AVL rotations preserve energy aggregates");

    std::vector<double> energies;
    energies.reserve(2048);
    uint64_t random = UINT64_C(0x9e3779b97f4a7c15);
    for (size_t i = 0; i < 2048; ++i)
    {
        const double lufs = -80.0 + static_cast<double>(nextRandom(random) % 1000000) / 10000.0;
        energies.push_back(std::pow(10.0, (lufs + 0.691) / 10.0));
    }
    checkHistory(checks, energies, "random-order independent two-pass oracle");
    std::sort(energies.begin(), energies.end());
    checkHistory(checks, energies, "ascending-order independent two-pass oracle");
    std::reverse(energies.begin(), energies.end());
    checkHistory(checks, energies, "descending-order independent two-pass oracle");
    std::vector<double> alternating;
    alternating.reserve(energies.size());
    size_t low = 0;
    size_t high = energies.size() - 1;
    while (low < high)
    {
        alternating.push_back(energies[low++]);
        alternating.push_back(energies[high--]);
    }
    checkHistory(checks, alternating, "alternating-order independent two-pass oracle");

    std::vector<double> duplicates;
    duplicates.reserve(2048);
    for (size_t i = 0; i < 2048; ++i)
        duplicates.push_back(std::pow(2.0, -static_cast<double>((i * 17) % 13)));
    checkHistory(checks, duplicates, "repeated energy populations preserve subtree multiplicity");
}

void capacityAndInvalidity(Checks& checks)
{
    for (size_t capacity : { size_t(1), size_t(2), size_t(31), size_t(257) })
    {
        IntegratedLoudness meter;
        checks.require(meter.prepare(capacity), "bounded pool preparation");
        for (size_t i = 0; i < capacity; ++i)
            meter.addBlock(0.5);
        checks.require(meter.valid() && !meter.full() && meter.acceptedBlocks() == capacity,
            "exactly capacity accepted blocks remain valid, including duplicates");
        meter.addBlock(0.0);
        checks.require(meter.valid() && !meter.full(), "below-gate blocks cannot exhaust capacity");
        meter.addBlock(0.5);
        checks.require(!meter.valid() && meter.full() && std::isnan(meter.loudness())
            && meter.acceptedBlocks() == capacity, "next accepted block latches FULL without eviction");
        meter.addBlock(1.0);
        checks.require(meter.full() && meter.acceptedBlocks() == capacity, "FULL history remains latched");
        meter.reset();
        for (size_t i = 0; i < capacity; ++i)
            meter.addBlock(0.5 + static_cast<double>(i) / static_cast<double>(capacity));
        checks.require(meter.valid() && !meter.full() && meter.acceptedBlocks() == capacity,
            "reset reuses every pool slot after FULL");
    }

    IntegratedLoudness maximum;
    checks.require(maximum.prepare(), "maximum default pool preparation");
    for (size_t i = 0; i < IntegratedLoudness::defaultCapacity; ++i)
        maximum.addBlock(0.25 + static_cast<double>(i) / IntegratedLoudness::defaultCapacity);
    checks.require(maximum.valid() && maximum.acceptedBlocks() == IntegratedLoudness::defaultCapacity,
        "144000 distinct ascending blocks fit and stay balanced");
    const double expectedMean = 0.25
        + static_cast<double>(IntegratedLoudness::defaultCapacity - 1)
            / (2.0 * static_cast<double>(IntegratedLoudness::defaultCapacity));
    checks.require(sameLoudness(maximum.loudness(), -0.691 + 10.0 * std::log10(expectedMean)),
        "maximum pool matches independent arithmetic-series mean");
    maximum.addBlock(1.0);
    checks.require(maximum.full() && !maximum.valid(), "maximum pool has explicit overflow status");
    maximum.reset();
    for (size_t i = 0; i < IntegratedLoudness::defaultCapacity; ++i)
        maximum.addBlock(1.0);
    checks.require(maximum.valid() && maximum.acceptedBlocks() == IntegratedLoudness::defaultCapacity
        && sameLoudness(maximum.loudness(), -0.691), "maximum duplicate population counts blocks, not nodes");

    for (double bad : { -1.0, -std::numeric_limits<double>::denorm_min(),
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity() })
    {
        IntegratedLoudness meter;
        checks.require(meter.prepare(8), "invalid-input pool preparation");
        meter.addBlock(0.5);
        meter.addBlock(bad);
        checks.require(!meter.valid() && !meter.full() && std::isnan(meter.loudness()),
            "negative or nonfinite input invalidates without FULL");
        meter.addBlock(1.0);
        checks.require(meter.acceptedBlocks() == 1 && !meter.valid(), "invalidity remains latched");
        meter.reset();
        meter.addBlock(1.0);
        checks.require(meter.valid() && sameLoudness(meter.loudness(), -0.691),
            "reset recovers from each invalid input");
    }
    IntegratedLoudness overflow;
    checks.require(overflow.prepare(4), "arithmetic overflow pool preparation");
    overflow.addBlock(std::numeric_limits<double>::max());
    checks.require(overflow.valid() && std::isfinite(overflow.loudness()), "finite large singleton is represented");
    overflow.addBlock(std::numeric_limits<double>::max());
    checks.require(!overflow.valid() && !overflow.full() && std::isnan(overflow.loudness()),
        "energy aggregate overflow fails closed");
    overflow.reset();
    overflow.invalidate();
    checks.require(!overflow.valid() && std::isnan(overflow.loudness()) && overflow.acceptedBlocks() == 0,
        "explicit invalidation works before first accepted block");
    overflow.reset();
    checks.require(overflow.valid() && std::isinf(overflow.loudness()), "reset clears explicit invalidation");
}

#ifdef AURA_INTEGRATED_TEST_STANDALONE
void allocationChecks(Checks& checks)
{
    IntegratedLoudness meter;
    checks.require(meter.prepare(8192), "allocation-instrumented preparation");
    trackedAllocations = 0;
    trackedDeallocations = 0;
    trackAllocations = true;
    for (size_t pass = 0; pass < 3; ++pass)
    {
        for (size_t i = 0; i < 8192; ++i)
        {
            meter.addBlock(0.125 + static_cast<double>((i * 4051) % 8192) / 8192.0);
            (void) meter.loudness();
            (void) meter.valid();
        }
        meter.reset();
    }
    meter.invalidate();
    meter.reset();
    trackAllocations = false;
    checks.require(trackedAllocations == 0 && trackedDeallocations == 0,
        "add/read/invalidate/reset allocate and free nothing");
    failNextAllocation = true;
    checks.require(!meter.prepare(8) && !meter.prepared() && !meter.valid(),
        "pool allocation failure returns false and discards previous history");
    checks.require(!failNextAllocation, "allocation-failure injection reached the pool allocation");
    checks.require(meter.prepare(8), "preparation recovers after allocation failure");
    meter.addBlock(1.0);
    checks.require(meter.valid() && sameLoudness(meter.loudness(), -0.691),
        "fresh pool functions after allocation failure");
}
#endif
}

int runIntegratedLoudnessTests()
{
    Checks checks;
    lifecycleAndGates(checks);
    ordersAndRotations(checks);
    capacityAndInvalidity(checks);
#ifdef AURA_INTEGRATED_TEST_STANDALONE
    allocationChecks(checks);
#endif
    std::printf("IntegratedLoudness checks=%d failed=%d\n", checks.count, checks.failed);
    return checks.failed;
}
}

#ifdef AURA_INTEGRATED_TEST_STANDALONE
int main()
{
    return aura::runIntegratedLoudnessTests() == 0 ? 0 : 1;
}
#endif
