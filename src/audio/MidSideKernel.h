#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace aura {
enum class MidSideMode : uint8_t { encode = 1, decode = 2 };

// Left=M/right=S in the encoded domain. Half-sum encoding bounds each output
// peak by the input maximum; the unity inverse can have up to twice an arbitrary
// M/S input peak. Double arithmetic, float storage: not a bit-exact roundtrip.
struct MidSideKernel {
    static constexpr bool valid(MidSideMode mode) noexcept {
        return mode == MidSideMode::encode || mode == MidSideMode::decode;
    }
    static bool process(MidSideMode mode, float* left, float* right, std::size_t frames) noexcept {
        if (!valid(mode) || (frames && (!left || !right || left == right))) return false;
        bool success = true;
        for (std::size_t i = 0; i < frames; ++i) {
            const double l = left[i], r = right[i];
            const double scale = mode == MidSideMode::encode ? .5 : 1.;
            const double a = (l + r) * scale, b = (l - r) * scale;
            if (!std::isfinite(a) || !std::isfinite(b)
                || std::abs(a) > std::numeric_limits<float>::max() || std::abs(b) > std::numeric_limits<float>::max()) {
                left[i] = right[i] = 0; success = false;
            } else { left[i] = float(a); right[i] = float(b); }
        }
        return success;
    }
};
}
