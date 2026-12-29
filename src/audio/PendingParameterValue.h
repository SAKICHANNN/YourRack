#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>

namespace aura
{
// One UI target and its pending flag share a publication. An incoming plugin
// report must not overwrite a UI edit waiting for the audio thread to send it.
class PendingParameterValue
{
public:
    static_assert(std::atomic<uint64_t>::is_always_lock_free, "LV2 parameter publication requires lock-free 64-bit atomics");
    void set(float value, bool pending) noexcept
    { word.store(encode(value) | (pending ? pendingBit : 0), std::memory_order_release); }
    float get() const noexcept { return decode(word.load(std::memory_order_acquire)); }
    bool pending() const noexcept { return (word.load(std::memory_order_acquire) & pendingBit) != 0; }
    bool fromProcessor(float value) noexcept
    {
        auto previous = word.load(std::memory_order_acquire);
        if (previous & pendingBit) return false;
        return word.compare_exchange_strong(previous, encode(value), std::memory_order_acq_rel);
    }
    // One attempt only: a competing UI write is sent on the next audio block.
    bool take(float& value) noexcept
    {
        auto previous = word.load(std::memory_order_acquire);
        if (!(previous & pendingBit)) return false;
        if (!word.compare_exchange_strong(previous, previous & ~pendingBit, std::memory_order_acq_rel)) return false;
        value = decode(previous); return true;
    }
private:
    static constexpr uint64_t pendingBit = uint64_t{1} << 32;
    static uint64_t encode(float value) noexcept
    { uint32_t bits = 0; static_assert(sizeof(value) == sizeof(bits)); std::memcpy(&bits, &value, sizeof(bits)); return bits; }
    static float decode(uint64_t value) noexcept
    { const auto bits = uint32_t(value); float result = 0; std::memcpy(&result, &bits, sizeof(result)); return result; }
    std::atomic<uint64_t> word{0};
};
}
