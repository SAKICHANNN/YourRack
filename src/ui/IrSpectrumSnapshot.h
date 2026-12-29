#pragma once
#include "audio/IrAssetCodec.h"
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <cmath>

namespace aura
{
// Original FIR transfer samples, computed on the message thread. No window,
// normalization, truncation, processing-rate conversion or audio state access.
struct IrSpectrumSnapshot
{
    static constexpr size_t points = 512;
    std::array<double, points> frequencies{};
    std::array<std::array<float, points>, 4> magnitudes{};
    double upperDb = 0, maximumHz = 0, binHz = 0;
    bool available = false;
    bool build(const IrAsset& asset)
    {
        *this = {};
        const auto count = asset.matrix[0].size();
        if (!asset.sourceRate || count == 0 || count > MatrixConvolver::maxIrSamples) return false;
        for (const auto& path : asset.matrix)
            if (path.size() != count || std::any_of(path.begin(), path.end(), [](float v) { return !std::isfinite(v); })) return false;
        int order = 16;
        while ((size_t(1) << order) < 2 * count) ++order;
        const size_t size = size_t(1) << order;
        juce::dsp::FFT fft(order);
        std::vector<float> data(2 * size);
        maximumHz = std::min(20000.0, asset.sourceRate * .5);
        if (maximumHz <= 20) return false;
        binHz = double(asset.sourceRate) / double(size);
        std::array<size_t, points> indices{};
        for (size_t i = 0; i < points; ++i)
        {
            const double hz = 20 * std::pow(maximumHz / 20, double(i) / (points - 1));
            indices[i] = std::min(size / 2, size_t(std::llround(hz / binHz)));
            frequencies[i] = double(indices[i]) * binHz;
        }
        float largest = 0;
        for (size_t path = 0; path < 4; ++path)
        {
            std::fill(data.begin(), data.end(), 0.0f);
            std::copy(asset.matrix[path].begin(), asset.matrix[path].end(), data.begin());
            fft.performFrequencyOnlyForwardTransform(data.data(), true);
            for (size_t bin = 0; bin <= size / 2; ++bin)
            {
                if (!std::isfinite(data[bin])) { *this = {}; return false; }
                if (double(bin) * binHz >= 20 && double(bin) * binHz <= maximumHz)
                    largest = std::max(largest, data[bin]);
            }
            for (size_t i = 0; i < points; ++i)
            {
                magnitudes[path][i] = data[indices[i]];
                largest = std::max(largest, data[indices[i]]);
            }
        }
        // A sub-millidecibel FFT rounding error must not add a whole 20dB
        // grid band to an otherwise unity response. Coefficients are untouched.
        if (largest > 1) upperDb = std::max(0.0, 20 * std::ceil((20 * std::log10(double(largest)) - .001) / 20));
        available = true; return true;
    }
};
}
