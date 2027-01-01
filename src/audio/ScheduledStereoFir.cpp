#include "ScheduledStereoFir.h"
#include "MatrixConvolver.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <limits>
#include <numbers>
#if (defined(_M_X64) && !defined(_M_ARM64EC)) || defined(__SSE2__)
#include <emmintrin.h>
#define AURA_SCHEDULED_SSE2 1
#endif

namespace aura
{
namespace
{
constexpr std::size_t hop = 2048, fftSize = 4096, ringSize = 16384;
using Complex = std::complex<double>;
using Spectrum = std::array<Complex, fftSize>;
// Both inputs and the impulse are real. Store DC through Nyquist once per
// channel and reconstruct the negative bins only at the inverse transform.
// Keeping the two histories separate preserves exact silent-channel isolation.
constexpr std::size_t storedBins = fftSize / 2 + 1;
struct Fft
{
    std::array<std::size_t, fftSize> reversed{};
    std::array<Complex, fftSize / 2> twiddles{};
    Fft() noexcept
    {
        for (std::size_t i = 0; i < fftSize; ++i)
        {
            auto v = i; std::size_t r = 0;
            for (unsigned bit = 0; bit < 12; ++bit) { r = (r << 1) | (v & 1); v >>= 1; }
            reversed[i] = r;
        }
        for (std::size_t i = 0; i < twiddles.size(); ++i)
        {
            const auto angle = -2.0 * std::numbers::pi * double(i) / double(fftSize);
            twiddles[i] = {std::cos(angle), std::sin(angle)};
        }
    }
    void transform(Spectrum& data, bool inverse) const noexcept
    {
        for (std::size_t i = 0; i < fftSize; ++i) if (reversed[i] > i) std::swap(data[i], data[reversed[i]]);
        for (std::size_t length = 2; length <= fftSize; length <<= 1)
            for (std::size_t first = 0; first < fftSize; first += length)
                for (std::size_t i = 0; i < length / 2; ++i)
                {
                    const auto coefficient = inverse ? std::conj(twiddles[i * (fftSize / length)]) : twiddles[i * (fftSize / length)];
                    const auto a = data[first + i], b = data[first + i + length / 2] * coefficient;
                    data[first + i] = a + b; data[first + i + length / 2] = a - b;
                }
        if (inverse) for (auto& value : data) value /= double(fftSize);
    }
};
float representable(double value) noexcept
{
    const auto limit = double(std::numeric_limits<float>::max());
    return std::isfinite(value) && value <= limit && value >= -limit ? float(value) : 0.0f;
}
}

struct ScheduledStereoFir::Bank::Data
{
    MatrixConvolver head;
    std::vector<std::size_t> tailPartitions;
    std::vector<Complex> tail;
    std::array<Spectrum, 2> work{};
    std::array<std::array<double, ringSize>, 2> future{};
    std::size_t length = 0;
    std::uint64_t headValidAt = 0, tailValidAt = std::numeric_limits<std::uint64_t>::max();
    bool used = false;
    void reset() noexcept
    {
        head.reset();
        for (auto& channel : work) channel.fill({});
        for (auto& channel : future) channel.fill(0.0);
        headValidAt = 0; tailValidAt = std::numeric_limits<std::uint64_t>::max();
    }
};

struct ScheduledStereoFir::State
{
    Bank owned;
    Bank* active = nullptr;
    Bank* candidate = nullptr;
    std::array<Bank*, 2> jobBanks{};
    Fft fft;
    std::array<std::vector<Complex>, 2> history;
    std::array<std::array<float, hop>, 2> input{};
    std::array<Spectrum, 2> fftWork{};
    std::size_t length = 0, partitions = 0, historyWrite = 0, jobNewest = 0;
    std::size_t fadeFrames = 0, fadePosition = 0;
    std::uint64_t counter = 0, jobOutputAt = 0;
    bool jobLive = false, fading = false;

    void accumulate(Bank& bank, std::size_t first, std::size_t end) noexcept
    {
        auto& data = *bank.data;
        const auto begin = data.tailPartitions.begin();
        const auto finish = data.tailPartitions.end();
        for (auto partition = std::lower_bound(begin, finish, first); partition != finish && *partition < end; ++partition)
        {
            const auto p = *partition;
            const auto past = jobNewest >= p ? jobNewest - p : partitions - (p - jobNewest);
            const auto* kernel = data.tail.data() + std::size_t(partition - begin) * storedBins;
            const auto* left = history[0].data() + past * storedBins;
            const auto* right = history[1].data() + past * storedBins;
#if defined(AURA_SCHEDULED_SSE2)
            const auto* k = reinterpret_cast<const double*>(kernel);
            const auto* l = reinterpret_cast<const double*>(left);
            const auto* r = reinterpret_cast<const double*>(right);
            auto* yl = reinterpret_cast<double*>(data.work[0].data());
            auto* yr = reinterpret_cast<double*>(data.work[1].data());
            for (std::size_t bin = 0; bin < storedBins * 2; bin += 2)
            {
                const auto a = _mm_loadu_pd(k + bin);
                const auto re = _mm_unpacklo_pd(a, a);
                const auto im = _mm_unpackhi_pd(a, a);
                const auto multiply = [re, im](__m128d b) noexcept
                {
                    const auto cross = _mm_mul_pd(im, _mm_shuffle_pd(b, b, 1));
                    return _mm_add_pd(_mm_mul_pd(re, b), _mm_xor_pd(cross, _mm_set_pd(0.0, -0.0)));
                };
                _mm_storeu_pd(yl + bin, _mm_add_pd(_mm_loadu_pd(yl + bin), multiply(_mm_loadu_pd(l + bin))));
                _mm_storeu_pd(yr + bin, _mm_add_pd(_mm_loadu_pd(yr + bin), multiply(_mm_loadu_pd(r + bin))));
            }
#else
            for (std::size_t bin = 0; bin < storedBins; ++bin)
            {
                data.work[0][bin] += kernel[bin] * left[bin];
                data.work[1][bin] += kernel[bin] * right[bin];
            }
#endif
        }
    }
    void servicePhase() noexcept
    {
        const auto phase = std::size_t((counter / 256) % 8);
        if (phase == 0)
        {
            // The previous job completed at phase7. No input-history slot is
            // overwritten while an accumulation still reads its captured ring.
            jobNewest = historyWrite;
            for (std::size_t channel = 0; channel < 2; ++channel)
            {
                fftWork[channel].fill({});
                for (std::size_t i = 0; i < hop; ++i) fftWork[channel][i] = Complex{double(input[channel][i]), 0};
                fft.transform(fftWork[channel], false);
                std::copy_n(fftWork[channel].begin(), storedBins, history[channel].data() + historyWrite * storedBins);
            }
            if (++historyWrite == partitions) historyWrite = 0;
            jobBanks = {active, candidate};
            jobOutputAt = counter + headSamples + latencySamples - hop;
            jobLive = true;
            for (auto* bank : jobBanks) if (bank)
            {
                if (!bank->data->tail.empty())
                    for (auto& channel : bank->data->work) std::fill_n(channel.begin(), storedBins, Complex{});
                if (bank == candidate && bank->data->tailValidAt == std::numeric_limits<std::uint64_t>::max())
                    bank->data->tailValidAt = counter + headSamples + latencySamples;
            }
        }
        else if (!jobLive) return;
        else if (phase <= 4)
        {
            const auto first = partitions * (phase - 1) / 4, end = partitions * phase / 4;
            for (auto* bank : jobBanks) if (bank) accumulate(*bank, first, end);
        }
        else if (phase == 5 || phase == 6)
        {
            if (auto* bank = jobBanks[phase - 5]; bank && !bank->data->tail.empty())
                for (auto& channel : bank->data->work)
                {
                    // DC and Nyquist have no distinct conjugate partners.
                    for (std::size_t bin = 1; bin < fftSize / 2; ++bin)
                        channel[fftSize - bin] = std::conj(channel[bin]);
                    fft.transform(channel, true);
                }
        }
        else
        {
            for (auto* bank : jobBanks) if (bank && !bank->data->tail.empty())
                for (std::size_t channel = 0; channel < 2; ++channel)
                    for (std::size_t i = 0; i < fftSize; ++i)
                        bank->data->future[channel][std::size_t((jobOutputAt + i) % ringSize)] += bank->data->work[channel][i].real();
            jobBanks = {}; jobLive = false;
        }
    }
};

ScheduledStereoFir::Bank::Bank() = default;
ScheduledStereoFir::Bank::~Bank() = default;
bool ScheduledStereoFir::Bank::isPrepared() const noexcept { return data && data->length; }
std::size_t ScheduledStereoFir::Bank::irLength() const noexcept { return data ? data->length : 0; }
ScheduledStereoFir::ScheduledStereoFir() = default;
ScheduledStereoFir::~ScheduledStereoFir() = default;
bool ScheduledStereoFir::prepareBank(const std::vector<float>& impulse, Bank& bank)
{
    bank.data.reset();
    if (impulse.size() <= headSamples || impulse.size() > maxIrSamples
        || std::any_of(impulse.begin(), impulse.end(), [](float value) { return !std::isfinite(value); })) return false;
    try
    {
        auto data = std::make_unique<Bank::Data>();
        MatrixConvolver::Matrix head;
        head[0].assign(impulse.begin(), impulse.begin() + headSamples); head[3] = head[0];
        head[1].resize(headSamples); head[2].resize(headSamples);
        if (!data->head.prepare(head)) return false;
        // Retain the original indices for the input-history ring and phase
        // boundaries. Omit only blocks whose taps are exactly zero.
        for (std::size_t first = headSamples; first < impulse.size(); first += hop)
        {
            const auto* start = impulse.data() + first;
            if (std::any_of(start, start + std::min(hop, impulse.size() - first), [](float tap)
                { return (std::bit_cast<std::uint32_t>(tap) & 0x7fffffffu) != 0; }))
                data->tailPartitions.push_back((first - headSamples) / hop);
        }
        if (!data->tailPartitions.empty())
        {
            data->tail.resize(data->tailPartitions.size() * storedBins);
            const auto fft = std::make_unique<Fft>();
            for (std::size_t index = 0; index < data->tailPartitions.size(); ++index)
            {
                auto& spectrum = data->work[0]; spectrum.fill({});
                const auto first = headSamples + data->tailPartitions[index] * hop;
                for (std::size_t i = 0; i < std::min(hop, impulse.size() - first); ++i) spectrum[i] = {double(impulse[first + i]), 0};
                fft->transform(spectrum, false);
                std::copy_n(spectrum.begin(), storedBins, data->tail.data() + index * storedBins);
            }
        }
        data->length = impulse.size(); data->reset(); bank.data = std::move(data); return true;
    }
    catch (...) { return false; }
}
bool ScheduledStereoFir::prepare(const std::vector<float>& impulse)
{
    release();
    try
    {
        auto next = std::make_unique<State>();
        if (!prepareBank(impulse, next->owned)) return false;
        next->length = impulse.size(); next->partitions = (impulse.size() - headSamples + hop - 1) / hop;
        for (auto& channel : next->history) channel.resize(next->partitions * storedBins);
        next->owned.data->used = true; next->active = &next->owned;
        state = std::move(next); return true;
    }
    catch (...) { return false; }
}
void ScheduledStereoFir::release() noexcept { state.reset(); }
void ScheduledStereoFir::reset() noexcept
{
    if (!state) return;
    auto& s = *state;
    s.candidate = nullptr; s.jobBanks = {}; s.jobLive = s.fading = false;
    s.fadeFrames = s.fadePosition = s.historyWrite = s.jobNewest = 0;
    s.counter = s.jobOutputAt = 0;
    for (auto& channel : s.history) std::fill(channel.begin(), channel.end(), Complex{});
    for (auto& channel : s.input) channel.fill(0.0f);
    for (auto& channel : s.fftWork) channel.fill({});
    s.active->data->reset();
}
bool ScheduledStereoFir::isPrepared() const noexcept { return bool(state); }
std::size_t ScheduledStereoFir::irLength() const noexcept { return state ? state->length : 0; }
std::size_t ScheduledStereoFir::preparedInputHistorySamples() const noexcept
{
    // Input FFT ring plus a collecting block, the two raw output wings, and the
    // maximum future-ring lead are covered by this deliberately loose bound.
    return state ? headSamples + latencySamples + (state->partitions + 4) * hop : 0;
}
bool ScheduledStereoFir::beginTransition(Bank& bank, std::size_t frames) noexcept
{
    if (!state || !bank.isPrepared() || !frames || state->candidate || bank.data->used
        || bank.irLength() != state->length || &bank == state->active) return false;
    bank.data->used = true;
    bank.data->headValidAt = state->counter + bank.data->head.preparedInputHistorySamples() + 1;
    bank.data->tailValidAt = std::numeric_limits<std::uint64_t>::max();
    state->candidate = &bank; state->fadeFrames = frames; state->fadePosition = 0;
    return true;
}
ScheduledStereoFir::Bank* ScheduledStereoFir::activeBank() const noexcept { return state ? state->active : nullptr; }
bool ScheduledStereoFir::transitionPending() const noexcept { return state && state->candidate; }
void ScheduledStereoFir::process(const float* left, const float* right, float* outLeft, float* outRight, std::size_t frames) noexcept
{
    if (!state) { std::fill_n(outLeft, frames, 0.0f); std::fill_n(outRight, frames, 0.0f); return; }
    auto& s = *state;
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const float l = std::isfinite(left[frame]) ? left[frame] : 0.0f;
        const float r = std::isfinite(right[frame]) ? right[frame] : 0.0f;
        s.input[0][std::size_t(s.counter % hop)] = l; s.input[1][std::size_t(s.counter % hop)] = r;
        const auto slot = std::size_t(s.counter % ringSize);
        const auto response = [&](Bank& bank, double& yl, double& yr) noexcept
        {
            auto& data = *bank.data;
            data.head.processStaticDouble(&l, &r, &yl, &yr, 1);
            if (!data.tail.empty())
            {
                yl += data.future[0][slot]; yr += data.future[1][slot];
                data.future[0][slot] = data.future[1][slot] = 0.0;
            }
        };
        double yl = 0, yr = 0; response(*s.active, yl, yr);
        const auto firstLeft = representable(yl), firstRight = representable(yr);
        if (s.candidate)
        {
            double nl = 0, nr = 0; response(*s.candidate, nl, nr);
            if (!s.fading && s.counter >= std::max(s.candidate->data->headValidAt, s.candidate->data->tailValidAt)) s.fading = true;
            if (s.fading)
            {
                const auto weight = double(s.fadePosition + 1) / double(s.fadeFrames);
                yl = (1 - weight) * double(firstLeft) + weight * double(representable(nl));
                yr = (1 - weight) * double(firstRight) + weight * double(representable(nr));
                outLeft[frame] = representable(yl); outRight[frame] = representable(yr);
                if (++s.fadePosition == s.fadeFrames)
                {
                    auto* previous = s.active; s.active = s.candidate; s.candidate = nullptr;
                    for (auto*& bank : s.jobBanks) if (bank == previous) bank = nullptr;
                    s.fading = false; s.fadePosition = s.fadeFrames = 0;
                }
            }
            else { outLeft[frame] = firstLeft; outRight[frame] = firstRight; }
        }
        else { outLeft[frame] = firstLeft; outRight[frame] = firstRight; }
        ++s.counter;
        if (s.counter % 256 == 0) s.servicePhase();
    }
}
}
