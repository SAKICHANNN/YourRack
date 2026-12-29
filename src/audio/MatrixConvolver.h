#pragma once

#include <array>
#include <complex>
#include <cstddef>
#include <vector>
#include <memory>

namespace aura
{
// Uniform, four-path stereo convolution. Matrix order is output-first:
// yL = LL * xL + LR * xR; yR = RL * xL + RR * xR.
//
// The owner must quiesce process() before prepare(), release(), destruction, or
// reset(). Only preparation/release/destruction allocate or free storage. This
// numerical core does not interpret sample rates, files, or session state.
class MatrixConvolver
{
public:
    static constexpr std::size_t partition = 256;
    static constexpr std::size_t maxIrSamples = 131072;
    static constexpr std::size_t latencySamples = partition;
    using Matrix = std::array<std::vector<float>, 4>;

    // Compile off the audio thread, then keep immutable and alive while a core
    // references it. Recompilation/destruction requires that owner's acknowledgement.
    class PreparedKernel
    {
    public:
        PreparedKernel() = default;
        PreparedKernel(const PreparedKernel&) = delete;
        PreparedKernel& operator=(const PreparedKernel&) = delete;
        PreparedKernel(PreparedKernel&&) = delete;
        PreparedKernel& operator=(PreparedKernel&&) = delete;
        bool isPrepared() const noexcept { return irSamples != 0; }
        std::size_t irLength() const noexcept { return irSamples; }
    private:
        friend class MatrixConvolver;
        void release() noexcept;
        // Spectra are packed in active-partition order. The original indices
        // still address input history. Diagonal kernels store only LL and RR.
        std::array<std::vector<std::complex<double>>, 4> irSpectra;
        std::vector<std::size_t> activePartitions;
        std::size_t irSamples = 0, partitions = 0;
        bool diagonal = false;
    };

    MatrixConvolver() = default;
    ~MatrixConvolver() = default;
    MatrixConvolver(const MatrixConvolver&) = delete;
    MatrixConvolver& operator=(const MatrixConvolver&) = delete;
    MatrixConvolver(MatrixConvolver&&) = delete;
    MatrixConvolver& operator=(MatrixConvolver&&) = delete;

    // All four paths must have the same nonzero length, be finite, and respect
    // maxIrSamples. Zero-valued paths (including a wholly zero matrix) are valid.
    // Failure discards the old kernel and histories rather than retaining it.
    bool prepare(const Matrix&);
    // Opt-in same-geometry updates. Retains P+1 input FFT partitions from startup;
    // default prepare retains the original P-partition history/processing contract.
    bool prepareLive(const Matrix&);
    // Non-real-time, including reuse of an unreferenced destination. Failure
    // invalidates destination. Does not touch any prepared rendering instance.
    static bool prepareKernel(const Matrix&, PreparedKernel&);
    // These methods and all status queries below belong to the SAME audio owner
    // as process(); they are not a cross-thread publication/acknowledgement API.
    // At most one pending/fading update. Identical exact IR length is required.
    // Starts after the next completed 256-frame input partition (1..256 frames),
    // then blends sanitized old/new PCM with weights (1..fadeFrames)/fadeFrames.
    // Caller retains both kernels until activeKernel() changes after completion;
    // the completed external active kernel stays referenced until another completed
    // transition or release. No allocation, free, lock or history reset occurs.
    bool beginTransition(const PreparedKernel&, std::size_t fadeFrames) noexcept;
    const PreparedKernel* activeKernel() const noexcept { return currentKernel; }
    const PreparedKernel* transitionTarget() const noexcept { return pendingKernel ? pendingKernel : fadingKernel; }
    bool transitionPending() const noexcept { return pendingKernel || fadingKernel; }
    void release() noexcept;
    // Quiescent owner: cancels pending/fading requests, keeps the last COMPLETED
    // active kernel (including its external lifetime), and zeros signal history.
    void reset() noexcept;
    bool isPrepared() const noexcept { return ready; }
    std::size_t irLength() const noexcept { return irSamples; }
    // Conservative oldest input dependency in the stored FFT/output overlap,
    // for equally aligned partition phases. This includes rounded zero-padded
    // bins; it is distinct from ideal IR support and computational latency.
    std::size_t preparedInputHistorySamples() const noexcept
    { return ready ? (historyPartitions + 2) * partition - 1 : 0; }

    // Buffers must be valid for frames samples. Corresponding input/output
    // buffers may alias; both inputs are read before either output is written.
    // An unprepared core writes silence. Nonfinite input samples and outputs
    // outside finite float representation become zero; this is not a limiter.
    // frames may be zero or any positive size, independently of partition.
    void process(const float* left, const float* right,
                 float* outLeft, float* outRight, std::size_t frames) noexcept;
    // Default prepare only: expose the finite double response before float-range
    // sanitation, for summing disjoint FIR stages. Float inputs and double outputs
    // must not overlap. Live/unprepared misuse writes zero without advancing state.
    void processStaticDouble(const float* left, const float* right,
                             double* outLeft, double* outRight, std::size_t frames) noexcept;

private:
    using Complex = std::complex<double>;
    static constexpr std::size_t fftSize = partition * 2;
    static constexpr unsigned fftOrder = 9;
    using Spectrum = std::array<Complex, fftSize>;
    using Samples = std::array<double, partition>;
    struct TransitionScratch
    {
        std::array<Samples, 2> output{}, overlap{};
    };

    void buildFftTables() noexcept;
    void transform(Spectrum&, bool inverse) const noexcept;
    bool compileKernel(const Matrix&, PreparedKernel&);
    bool prepareInternal(const Matrix&, bool live);
    void accumulate(const PreparedKernel&, std::size_t newest) noexcept;
    void renderKernel(const PreparedKernel&, std::array<Samples, 2>& output,
                      std::array<Samples, 2>& tail) noexcept;
    void processPartition() noexcept;
    static float representableOutput(double) noexcept;

    std::array<std::size_t, fftSize> reversed{};
    std::array<Complex, fftSize / 2> twiddles{};
    PreparedKernel ownedKernel;
    const PreparedKernel* currentKernel = nullptr;
    const PreparedKernel* pendingKernel = nullptr;
    const PreparedKernel* fadingKernel = nullptr;
    std::array<std::vector<Complex>, 2> inputSpectra;
    std::array<Spectrum, 2> work{};
    std::array<Samples, 2> inputBlock{}, outputBlock{}, overlap{};
    // Live-only storage: ordinary matrix/room processors pay neither its8KiB
    // object footprint nor a preparation allocation. Never allocated by process.
    std::unique_ptr<TransitionScratch> transitionScratch;
    std::size_t irSamples = 0, partitions = 0, historyPartitions = 0;
    std::size_t fadeLength = 0, fadePosition = 0;
    std::size_t phase = 0, historyWrite = 0;
    bool ready = false, transitionsEnabled = false;
};
} // namespace aura
