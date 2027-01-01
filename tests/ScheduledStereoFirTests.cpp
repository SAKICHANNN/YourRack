#include "audio/ScheduledStereoFir.h"
#include "audio/MatrixConvolver.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <vector>
#ifdef _MSC_VER
#include <malloc.h>
#endif

namespace allocation
{
thread_local bool watch = false;
thread_local std::size_t adds = 0, removes = 0;
thread_local int failAfter = -1;
void* get(std::size_t n)
{
    if (watch) ++adds;
    if (failAfter >= 0 && failAfter-- == 0) throw std::bad_alloc();
    if (auto* p = std::malloc(std::max(std::size_t(1), n))) return p;
    throw std::bad_alloc();
}
void put(void* p) noexcept { if (p && watch) ++removes; std::free(p); }
void* aligned(std::size_t n, std::size_t alignment)
{
    if (watch) ++adds;
#ifdef _MSC_VER
    if (auto* p = _aligned_malloc(std::max(std::size_t(1), n), alignment)) return p;
#else
    void* p = nullptr; if (posix_memalign(&p, alignment, std::max(std::size_t(1), n)) == 0) return p;
#endif
    throw std::bad_alloc();
}
void putAligned(void* p) noexcept
{
    if (p && watch) ++removes;
#ifdef _MSC_VER
    _aligned_free(p);
#else
    std::free(p);
#endif
}
}
void* operator new(std::size_t n) { return allocation::get(n); }
void* operator new[](std::size_t n) { return allocation::get(n); }
void operator delete(void* p) noexcept { allocation::put(p); }
void operator delete[](void* p) noexcept { allocation::put(p); }
void operator delete(void* p, std::size_t) noexcept { allocation::put(p); }
void operator delete[](void* p, std::size_t) noexcept { allocation::put(p); }
void* operator new(std::size_t n, std::align_val_t a) { return allocation::aligned(n, std::size_t(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return allocation::aligned(n, std::size_t(a)); }
void operator delete(void* p, std::align_val_t) noexcept { allocation::putAligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { allocation::putAligned(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { allocation::putAligned(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { allocation::putAligned(p); }

namespace
{
using Scheduled = aura::ScheduledStereoFir;
using Uniform = aura::MatrixConvolver;
using Stereo = std::array<std::vector<float>, 2>;
int checks = 0, failed = 0;
void check(const std::string& name, bool passed, double error = 0)
{
    if (checks++) std::cout << ",\n";
    failed += !passed;
    std::cout << "{\"name\":\"" << name << "\",\"passed\":" << (passed ? "true" : "false") << ",\"maxError\":" << error << "}";
}
std::vector<float> impulse(std::size_t length, int variant, bool dense = false)
{
    std::vector<float> h(length);
    if (dense)
    {
        for (std::size_t n = 0; n < length; ++n)
            h[n] = float(.04 * std::sin(double((n + 1) * std::size_t(variant + 1)) * .173) / std::sqrt(double(length)));
        // A symmetric full-length odd kernel exercises linear-phase arithmetic.
        if (length % 2) for (std::size_t n = 0; n < length / 2; ++n) h[length - 1 - n] = h[n];
    }
    else
        for (const auto n : {std::size_t(0), std::size_t(8191), std::size_t(8192), std::size_t(10239), length - 1})
            if (n < length) h[n] += float(.03 * double(variant + 1) * (n % 2 ? -1 : 1));
    return h;
}
Uniform::Matrix matrix(const std::vector<float>& h)
{
    Uniform::Matrix result;
    result[0] = result[3] = h; result[1].resize(h.size()); result[2].resize(h.size()); return result;
}
Stereo input(std::size_t total, std::size_t nonzero)
{
    Stereo result; for (auto& channel : result) channel.resize(total);
    std::uint32_t random = 0x147aa38bu;
    for (std::size_t n = 0; n < nonzero; ++n) for (auto& channel : result)
    { random = 1664525u * random + 1013904223u; channel[n] = float(double(random) / 4294967296.0 - .5); }
    result[0][19] = std::numeric_limits<float>::quiet_NaN(); result[1][23] = std::numeric_limits<float>::infinity();
    return result;
}
bool processWatched(Scheduled& core, const Stereo& x, Stereo& y, std::size_t first, std::size_t count, bool inplace)
{
    if (inplace) for (std::size_t c = 0; c < 2; ++c) std::copy_n(x[c].data() + first, count, y[c].data() + first);
    allocation::adds = allocation::removes = 0; allocation::watch = true;
    core.process(inplace ? y[0].data() + first : x[0].data() + first, inplace ? y[1].data() + first : x[1].data() + first,
                 y[0].data() + first, y[1].data() + first, count);
    allocation::watch = false; return !allocation::adds && !allocation::removes;
}
void realTailBoundaries()
{
    // A full partition of constant or alternating samples puts energy at
    // both ends of the stored spectrum. Compare an odd and an even tap
    // directly across multiple history wraps, including the partial tail.
    constexpr auto first = Scheduled::headSamples;
    constexpr auto last = first + 4097;
    constexpr auto frames = last + Scheduled::latencySamples + 17777;
    std::vector<float> impulse(last + 1);
    impulse[first] = .625f;
    impulse[last] = -.25f;
    Scheduled core;
    bool good = core.prepare(impulse), isolated = true, noAlloc = true;
    double maximum = 0;
    for (std::size_t active = 0; active < 2; ++active)
    {
        core.reset();
        Stereo x, y;
        for (auto& channel : x) channel.resize(frames);
        for (auto& channel : y) channel.resize(frames);
        for (std::size_t i = 0; i < frames; ++i)
            x[active][i] = active && (i & 1) ? -.5f : .5f;
        for (std::size_t offset = 0; offset < frames; offset += 317)
            noAlloc &= processWatched(core, x, y, offset, std::min<std::size_t>(317, frames - offset), true);
        for (std::size_t i = 0; i < frames; ++i)
        {
            double expected = 0;
            for (auto tap : {first, last})
                if (i >= tap + Scheduled::latencySamples)
                    expected += double(impulse[tap]) * x[active][i - tap - Scheduled::latencySamples];
            good &= std::isfinite(y[active][i]);
            isolated &= y[1 - active][i] == 0;
            maximum = std::max(maximum, std::abs(double(y[active][i]) - expected));
        }
    }
    check("real FIR tail retains DC and Nyquist at the exact sample delay", good && maximum <= 1e-6, maximum);
    check("real FIR tail keeps the silent channel exactly zero across reset", isolated && noAlloc);
}
void stationary(std::size_t length, bool dense, bool inplace)
{
    const auto h = impulse(length, 1, dense);
    const std::size_t nonzero = 11017, total = nonzero + length + 256 + 4096;
    const auto x = input(total, nonzero);
    Stereo actual, reference; for (auto* pair : {&actual, &reference}) for (auto& channel : *pair) channel.resize(total);
    Scheduled core; Uniform uniform;
    bool good = core.prepare(h) && uniform.prepare(matrix(h));
    uniform.process(x[0].data(), x[1].data(), reference[0].data(), reference[1].data(), total);
    const std::size_t chunks[]{1, 7, 255, 256, 257, 2048, 31, 8192};
    bool noAlloc = true; std::size_t ordinal = 0;
    for (std::size_t first = 0; first < total;)
    {
        const auto count = std::min(total - first, chunks[ordinal++ % 8]);
        noAlloc &= processWatched(core, x, actual, first, count, inplace); first += count;
    }
    double maximum = 0;
    for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < total; ++n)
        maximum = std::max(maximum, std::abs(double(actual[c][n]) - reference[c][n]));
    if (!dense)
    {
        // Independent direct oracle includes every head/tail boundary tap.
        std::vector<double> direct(total);
        for (std::size_t c = 0; c < 2; ++c)
        {
            std::fill(direct.begin(), direct.end(), 0.0);
            for (std::size_t k = 0; k < h.size(); ++k) if (h[k] != 0)
                for (std::size_t n = 0; n < nonzero; ++n)
                    direct[n + k + 256] += double(h[k]) * (std::isfinite(x[c][n]) ? double(x[c][n]) : 0.0);
            for (std::size_t n = 0; n < total; ++n) maximum = std::max(maximum, std::abs(double(actual[c][n]) - direct[n]));
        }
    }
    good &= core.preparedInputHistorySamples() >= length + 256 && core.irLength() == length;
    for (std::size_t n = 0; n < 256; ++n) good &= actual[0][n] == 0 && actual[1][n] == 0;
    check("full FIR stationary len" + std::to_string(length) + (dense ? " dense" : " sparse") + (inplace ? " inplace" : " separate"), good && maximum <= 1e-6, maximum);
    check("stationary no allocation or free len" + std::to_string(length), noAlloc);
    allocation::adds = allocation::removes = 0; allocation::watch = true; core.reset(); allocation::watch = false;
    good = !allocation::adds && !allocation::removes && core.isPrepared();
    Stereo silence; for (auto& channel : silence) channel.resize(20000);
    Stereo resetOutput; for (auto& channel : resetOutput) channel.resize(20000);
    good &= processWatched(core, silence, resetOutput, 0, 20000, false);
    for (const auto& channel : resetOutput) for (auto sample : channel) good &= sample == 0;
    check("reset clears head shared history and future rings len" + std::to_string(length), good);
}
void transitions(std::size_t length, bool dense, std::size_t request, std::size_t fade, bool inplace)
{
    const auto a = impulse(length, 0, dense), b = impulse(length, 2, dense);
    const auto fadeAt = std::max(request + 8704, (request / 2048 + 1) * 2048 + 8448);
    const auto completion = fadeAt + fade;
    const auto nonzero = completion + 4096, total = nonzero + length + 256 + 4096;
    const auto x = input(total, nonzero);
    Stereo actual, oldOutput, newOutput;
    for (auto* pair : {&actual, &oldOutput, &newOutput}) for (auto& channel : *pair) channel.resize(total);
    Scheduled core; Scheduled::Bank next;
    Uniform oldCore, newCore;
    bool good = core.prepare(a) && Scheduled::prepareBank(b, next) && oldCore.prepare(matrix(a)) && newCore.prepare(matrix(b));
    auto* initial = core.activeBank();
    oldCore.process(x[0].data(), x[1].data(), oldOutput[0].data(), oldOutput[1].data(), total);
    newCore.process(x[0].data(), x[1].data(), newOutput[0].data(), newOutput[1].data(), total);
    const std::size_t chunks[]{8192, 1, 257, 17, 2048, 255, 511};
    std::size_t ordinal = 0; bool noAlloc = true;
    for (std::size_t first = 0; first < total;)
    {
        if (first == request)
        {
            allocation::adds = allocation::removes = 0; allocation::watch = true;
            const bool accepted = core.beginTransition(next, fade), refused = !core.beginTransition(next, fade);
            core.process(x[0].data(), x[1].data(), actual[0].data(), actual[1].data(), 0);
            allocation::watch = false;
            noAlloc &= !allocation::adds && !allocation::removes;
            good &= accepted && refused && core.activeBank() == initial && core.transitionPending();
        }
        auto count = std::min(total - first, chunks[ordinal++ % 7]);
        if (first < request) count = std::min(count, request - first);
        if (first < completion) count = std::min(count, completion - first);
        noAlloc &= processWatched(core, x, actual, first, count, inplace); first += count;
        if (first > request) good &= core.activeBank() == (first >= completion ? &next : initial)
            && core.transitionPending() == (first < completion);
    }
    double maximum = 0;
    for (std::size_t c = 0; c < 2; ++c) for (std::size_t n = 0; n < total; ++n)
    {
        const double weight = n < fadeAt ? 0 : n >= completion ? 1 : double(n - fadeAt + 1) / double(fade);
        const double expected = (1 - weight) * oldOutput[c][n] + weight * newOutput[c][n];
        maximum = std::max(maximum, std::abs(double(actual[c][n]) - expected));
    }
    check("warm output fade len" + std::to_string(length) + " request" + std::to_string(request) + " fade" + std::to_string(fade), good && maximum <= 1e-6, maximum);
    check("transition callback allocation and free zero", noAlloc);
    good = !core.beginTransition(next, 1);
    Scheduled::Bank fresh; good &= Scheduled::prepareBank(a, fresh) && core.beginTransition(fresh, 960);
    allocation::adds = allocation::removes = 0; allocation::watch = true; core.reset(); allocation::watch = false;
    good &= core.activeBank() == &next && !core.transitionPending() && !allocation::adds && !allocation::removes
        && !core.beginTransition(fresh, 960);
    check("reset cancels priming retains adopted bank and enforces one shot", good);
    core.release(); check("release drops every bank and job reference", !core.isPrepared() && !core.activeBank() && !core.transitionPending());
}
void contracts()
{
    Scheduled core; Scheduled::Bank bank, wrong;
    auto h = impulse(8193, 1);
    bool good = !core.beginTransition(bank, 1) && core.prepare(h) && Scheduled::prepareBank(h, bank)
        && Scheduled::prepareBank(impulse(8194, 1), wrong) && !core.beginTransition(wrong, 1)
        && !core.beginTransition(bank, 0) && !core.beginTransition(*core.activeBank(), 1);
    auto bad = h; bad[2] = std::numeric_limits<float>::infinity();
    good &= !Scheduled::prepareBank(bad, wrong) && !wrong.isPrepared() && !core.prepare(bad) && !core.isPrepared();
    good &= !core.prepare(std::vector<float>(8192)) && !core.prepare(std::vector<float>(131073));
    check("bounded shape nonfinite refusal and failure invalidation", good);
    allocation::adds = allocation::removes = 0; allocation::watch = true;
    const bool prepared = core.prepare(h); allocation::watch = false;
    const auto count = allocation::adds;
    good = prepared && count > 0;
    for (std::size_t position = 0; position < count; ++position)
    {
        allocation::failAfter = int(position); const bool replacement = core.prepare(h); allocation::failAfter = -1;
        good &= !replacement && !core.isPrepared() && !core.activeBank() && core.prepare(h);
    }
    check("every prepare allocation failure invalidates and recovers", good);
    Uniform raw, live;
    Uniform::Matrix loud; for (auto& path : loud) path.resize(1); loud[0][0] = loud[3][0] = std::numeric_limits<float>::max() * .75f;
    good = raw.prepare(loud) && live.prepareLive(loud);
    std::array<float, 513> input{}; input.fill(2);
    std::array<double, 513> left{}, right{};
    allocation::adds = allocation::removes = 0; allocation::watch = true;
    raw.processStaticDouble(input.data(), input.data(), left.data(), right.data(), input.size()); allocation::watch = false;
    good &= left[256] > double(std::numeric_limits<float>::max()) && std::isfinite(left[256]) && !allocation::adds && !allocation::removes;
    live.processStaticDouble(input.data(), input.data(), left.data(), right.data(), input.size());
    good &= std::all_of(left.begin(), left.end(), [](double value) { return value == 0; });
    check("static double head exposes finite overfloat values and rejects live misuse", good);
    auto cancellation = std::vector<float>(8193); cancellation[0] = std::numeric_limits<float>::max() * .75f;
    cancellation[8192] = -std::numeric_limits<float>::max() * .5f;
    good = core.prepare(cancellation);
    Stereo x, y; for (auto* pair : {&x, &y}) for (auto& channel : *pair) channel.resize(18000);
    for (auto& channel : x) std::fill(channel.begin(), channel.end(), 2.0f);
    good &= processWatched(core, x, y, 0, 18000, false);
    const auto expected = 2.0 * (double(cancellation[0]) + double(cancellation[8192]));
    double relative = 0;
    for (std::size_t n = 8448; n < 18000; ++n) for (std::size_t c = 0; c < 2; ++c)
        relative = std::max(relative, std::abs(double(y[c][n]) - expected) / std::abs(expected));
    check("head tail cancellation occurs before float range sanitation", good && relative <= 1e-6, relative);
}
void repeated()
{
    constexpr std::size_t length = 32769, nonzero = 46000, total = nonzero + length + 256 + 4096;
    const auto x = input(total, nonzero);
    std::array<std::vector<float>, 3> impulses{impulse(length, 0), std::vector<float>(length), impulse(length, 2, true)};
    impulses[1][8191] = .5f; // A bank with no tail, in both transition directions.
    std::array<Stereo, 3> references;
    Stereo actual; for (auto& channel : actual) channel.resize(total);
    bool good = true;
    for (std::size_t k = 0; k < 3; ++k)
    {
        for (auto& channel : references[k]) channel.resize(total);
        Uniform core; good &= core.prepare(matrix(impulses[k]));
        core.process(x[0].data(), x[1].data(), references[k][0].data(), references[k][1].data(), total);
    }
    Scheduled core; good &= core.prepare(impulses[0]);
    auto b = std::make_unique<Scheduled::Bank>(), c = std::make_unique<Scheduled::Bank>(), a = std::make_unique<Scheduled::Bank>();
    good &= Scheduled::prepareBank(impulses[1], *b) && Scheduled::prepareBank(impulses[2], *c) && Scheduled::prepareBank(impulses[0], *a);
    std::array<Scheduled::Bank*, 3> targets{b.get(), c.get(), a.get()};
    const std::size_t requests[]{17, 14001, 28013}, identities[]{1, 2, 0};
    std::array<std::size_t, 3> starts{}, completions{};
    for (std::size_t k = 0; k < 3; ++k)
    { starts[k] = std::max(requests[k] + 8704, (requests[k] / 2048 + 1) * 2048 + 8448); completions[k] = starts[k] + 960; }
    const std::size_t chunks[]{257, 8192, 1, 511, 2048};
    std::size_t next = 0, ordinal = 0; bool noAlloc = true;
    for (std::size_t first = 0; first < total;)
    {
        if (next < 3 && first == requests[next]) { good &= core.beginTransition(*targets[next], 960); ++next; }
        auto count = std::min(total - first, chunks[ordinal++ % 5]);
        if (next < 3) count = std::min(count, requests[next] - first);
        if (next && first < completions[next - 1]) count = std::min(count, completions[next - 1] - first);
        noAlloc &= processWatched(core, x, actual, first, count, true); first += count;
        if (next && first == completions[next - 1])
        {
            good &= core.activeBank() == targets[next - 1] && !core.transitionPending();
            // Destroy the retired external bank immediately upon acknowledgement.
            // Subsequent job phases/rendering must never dereference that bank.
            if (next == 2) b.reset();
            if (next == 3) c.reset();
        }
    }
    double maximum = 0;
    for (std::size_t channel = 0; channel < 2; ++channel) for (std::size_t n = 0; n < total; ++n)
    {
        double expected = references[0][channel][n]; std::size_t previous = 0;
        for (std::size_t step = 0; step < 3; ++step)
        {
            if (n < starts[step]) break;
            const double weight = std::min(1.0, double(n - starts[step] + 1) / 960.0);
            expected = (1 - weight) * references[previous][channel][n] + weight * references[identities[step]][channel][n];
            previous = identities[step];
        }
        maximum = std::max(maximum, std::abs(double(actual[channel][n]) - expected));
    }
    check("sparse to head-only to dense to sparse keeps history and retires each bank", good && maximum <= 1e-6, maximum);
    check("repeated transition callbacks allocate and free nothing", noAlloc);
    core.release();
}
}
int main()
{
    std::cout.precision(17);
    std::cout << "{\"scope\":\"Scheduled full stereo FIR numerical and allocation contracts; no endpoint or guaranteed realtime qualification\",\"cases\":[\n";
    for (auto length : {std::size_t(8193), std::size_t(10240), std::size_t(32769)}) for (bool inplace : {false, true}) stationary(length, false, inplace);
    realTailBoundaries();
    stationary(131071, true, true); stationary(131072, true, false);
    for (auto request : {std::size_t(0), std::size_t(255), std::size_t(10017), std::size_t(20000)}) transitions(10241, false, request, 960, true);
    transitions(131071, true, 20017, 7680, true); transitions(131072, true, 1, 1, false);
    contracts();
    repeated();
    std::cout << "\n],\"checks\":" << checks << ",\"failed\":" << failed << "}\n";
    return failed ? 1 : 0;
}
