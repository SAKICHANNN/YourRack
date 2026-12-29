#pragma once
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace aura
{
// One DSP writer, one control-thread reader. Prepare/reset only while stopped.
// Published fields can describe neighboring completed blocks; they are not a
// transactional sample. This meter never controls audio or declares a deadline.
class ProcessingTimeMeter
{
public:
    struct View
    {
        double meanPercent = 0, peakPercent = 0, lastMilliseconds = 0, blockMilliseconds = 0;
        uint64_t blocks = 0;
        uint64_t completedQpc = 0;
    };
    bool prepare(uint32_t baseRate, uint64_t counterFrequency) noexcept
    {
        current.store(false, std::memory_order_release);
        rate = baseRate; frequency = counterFrequency; recordedBlocks = 0; mean = peak = 0;
        exhausted = false;
        publishedMean.store(0); publishedPeak.store(0); publishedLast.store(0); publishedBudget.store(0);
        publishedBlocks.store(0); completedAt.store(0);
        prepared = rate >= 8000 && rate <= 384000 && frequency > 0
            && frequency <= uint64_t(std::numeric_limits<int64_t>::max());
        return prepared;
    }
    // Successful zero-duration samples are valid. Clock failure, backward
    // timestamps or unrepresentable statistics make the display unavailable;
    // the next valid completed block may restore it. Overflow requires reset.
    void record(uint32_t frames, int64_t begin, int64_t end, bool valid = true) noexcept
    {
        if (!prepared || exhausted || !valid || !frames || frames > 256 || begin < 0 || end < begin)
        { current.store(false, std::memory_order_release); return; }
        if (recordedBlocks == std::numeric_limits<uint64_t>::max())
        { exhausted = true; current.store(false, std::memory_order_release); return; }
        const double budget = double(frames) * 1000.0 / double(rate);
        const double elapsed = double(end - begin) * 1000.0 / double(frequency);
        const double percent = elapsed * 100.0 / budget;
        const double alpha = double(frames) / (0.5 * double(rate) + double(frames));
        const double nextMean = recordedBlocks ? mean + alpha * (percent - mean) : percent;
        if (!std::isfinite(percent) || !std::isfinite(nextMean) || !std::isfinite(budget)
            || !std::isfinite(elapsed) || percent < 0 || nextMean < 0 || budget <= 0 || elapsed < 0)
        { current.store(false, std::memory_order_release); return; }
        mean = nextMean; if (percent > peak) peak = percent; ++recordedBlocks;
        publishedPeak.store(peak, std::memory_order_relaxed);
        publishedMean.store(mean, std::memory_order_relaxed);
        publishedLast.store(elapsed, std::memory_order_relaxed);
        publishedBudget.store(budget, std::memory_order_relaxed);
        publishedBlocks.store(recordedBlocks, std::memory_order_relaxed);
        completedAt.store(end, std::memory_order_relaxed);
        current.store(true, std::memory_order_release);
    }
    View read(int64_t now, bool valid = true) const noexcept
    {
        if (!prepared || !valid || now < 0 || !current.load(std::memory_order_acquire)) return {};
        View result{publishedMean.load(std::memory_order_relaxed), publishedPeak.load(std::memory_order_relaxed),
            publishedLast.load(std::memory_order_relaxed), publishedBudget.load(std::memory_order_relaxed),
            publishedBlocks.load(std::memory_order_relaxed)};
        const auto end = completedAt.load(std::memory_order_relaxed);
        if (!current.load(std::memory_order_acquire) || !result.blocks || end <= 0 || now < end
            || double(now - end) / double(frequency) > 1.5
            || !std::isfinite(result.meanPercent) || !std::isfinite(result.peakPercent)
            || !std::isfinite(result.lastMilliseconds) || !std::isfinite(result.blockMilliseconds)
            || result.meanPercent < 0 || result.peakPercent < 0 || result.lastMilliseconds < 0
            || result.blockMilliseconds <= 0) return {};
        // Fields may span neighboring blocks. The mean is itself a known
        // lower bound on the lifetime peak, so retain that bound in the view.
        if (result.peakPercent < result.meanPercent) result.peakPercent = result.meanPercent;
        result.completedQpc = uint64_t(end);
        return result;
    }
#ifdef _WIN32
    bool prepareWindows(uint32_t baseRate) noexcept
    {
        LARGE_INTEGER value{};
        return prepare(baseRate, QueryPerformanceFrequency(&value) && value.QuadPart > 0 ? uint64_t(value.QuadPart) : 0);
    }
    static bool queryCounter(int64_t& ticks) noexcept
    {
        LARGE_INTEGER value{};
        const bool valid = QueryPerformanceCounter(&value) && value.QuadPart >= 0;
        ticks = valid ? value.QuadPart : 0; return valid;
    }
    View readWindows() const noexcept
    {
        if (!prepared) return {};
        int64_t now = 0; const bool valid = queryCounter(now); return read(now, valid);
    }
#endif
private:
    friend struct ProcessingTimeMeterTestAccess;
    static_assert(std::atomic<double>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free
        && std::atomic<int64_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
    uint32_t rate = 0;
    uint64_t frequency = 0, recordedBlocks = 0;
    double mean = 0, peak = 0;
    bool prepared = false, exhausted = false;
    std::atomic<double> publishedMean{0}, publishedPeak{0}, publishedLast{0}, publishedBudget{0};
    std::atomic<uint64_t> publishedBlocks{0};
    std::atomic<int64_t> completedAt{0};
    std::atomic<bool> current{false};
};
}
