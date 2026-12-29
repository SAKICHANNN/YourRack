#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace aura::comparison_state
{
template <std::size_t N> using Banks = std::array<std::array<std::uint8_t, N>, 2>;

// Owner-side machine state only. Each processor validates both legacy payloads.
template <std::size_t N>
std::array<std::uint8_t, 8 + 2 * N> encode(const char* magic, int selected, const Banks<N>& banks)
{
    std::array<std::uint8_t, 8 + 2 * N> bytes{};
    std::copy_n(magic, 4, bytes.begin()); bytes[4] = std::uint8_t(selected);
    std::copy(banks[0].begin(), banks[0].end(), bytes.begin() + 8);
    std::copy(banks[1].begin(), banks[1].end(), bytes.begin() + 8 + N);
    return bytes;
}

template <std::size_t N>
bool decode(const void* data, std::size_t size, const char* magic, Banks<N>& banks, int& selected)
{
    if (!data || size != 8 + 2 * N) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    if (!std::equal(bytes, bytes + 4, magic) || bytes[4] > 1 || bytes[5] || bytes[6] || bytes[7]) return false;
    Banks<N> candidate{};
    std::copy_n(bytes + 8, N, candidate[0].begin());
    std::copy_n(bytes + 8 + N, N, candidate[1].begin());
    banks = candidate; selected = int(bytes[4]); return true;
}
} // namespace aura::comparison_state
