#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <type_traits>

namespace aura::apo
{
struct alignas(std::max_align_t) LockedAllocationHeader
{
    std::size_t bytes;
};
// Non-RT creation/preparation/destruction only. Never adjusts the host's working
// set or falls back to pageable memory when the host cannot satisfy the request.
inline void* allocateLockedMemory(std::size_t bytes) noexcept
{
    if (!bytes || bytes > std::numeric_limits<std::size_t>::max() - sizeof(LockedAllocationHeader)) return nullptr;
    const auto total = bytes + sizeof(LockedAllocationHeader);
    auto* allocation = static_cast<LockedAllocationHeader*>(
        VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!allocation) return nullptr;
    // Each allocation owns whole pages: VirtualLock has no reference count,
    // so unlocking shared heap pages could invalidate another live owner.
    if (!VirtualLock(allocation, total))
    {
        VirtualUnlock(allocation, total);
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    new (allocation) LockedAllocationHeader{total};
    return allocation + 1;
}
inline void freeLockedMemory(void* memory) noexcept
{
    if (!memory) return;
    auto* allocation = static_cast<LockedAllocationHeader*>(memory) - 1;
    const auto total = allocation->bytes;
    VirtualUnlock(allocation, total);
    VirtualFree(allocation, 0, MEM_RELEASE);
}

template<class T> class LockedAllocator
{
public:
    static_assert(alignof(T) <= alignof(std::max_align_t));
    using value_type = T;
    using is_always_equal = std::true_type;
    LockedAllocator() noexcept = default;
    template<class U> LockedAllocator(const LockedAllocator<U>&) noexcept {}

    [[nodiscard]] T* allocate(std::size_t count)
    {
        if (!count) return nullptr;
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            throw std::bad_array_new_length();
        if (auto* memory = allocateLockedMemory(count * sizeof(T)))
            return static_cast<T*>(memory);
        throw std::bad_alloc();
    }
    void deallocate(T* memory, std::size_t) noexcept { freeLockedMemory(memory); }
    template<class U> bool operator==(const LockedAllocator<U>&) const noexcept { return true; }
};
}
