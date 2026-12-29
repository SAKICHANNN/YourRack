#include "CaptureClockBridge.h"
#include "FixedCaptureBridge.h"
#include "CDSPResampler.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace aura
{
namespace
{
constexpr std::array<uint32_t,4> fixedInputRates{88200,96000,176400,192000};
constexpr std::array<uint32_t,4> fixedOutputRates{44100,48000,88200,96000};
constexpr bool fixedRatesCompatible(uint32_t input, uint32_t output)
{ return output <= 48000 || input == 2 * output; }
}
struct CaptureClockBridge::State
{
    std::unique_ptr<ClockBridge> original;
    std::unique_ptr<FixedCaptureBridge> fixed;
    uint32_t outputRate = 0;
};
CaptureClockBridge::CaptureClockBridge() = default;
CaptureClockBridge::~CaptureClockBridge() = default;
uint32_t CaptureClockBridge::requiredFixedPrefill(uint32_t inputRate, uint32_t outputRate,
    uint32_t maximumOutputFrames) noexcept
{
    const auto rate = std::find(fixedInputRates.begin(),fixedInputRates.end(),inputRate);
    const auto output = std::find(fixedOutputRates.begin(),fixedOutputRates.end(),outputRate);
    if (rate==fixedInputRates.end() || output==fixedOutputRates.end()
        || !fixedRatesCompatible(inputRate, outputRate)
        || !maximumOutputFrames || maximumOutputFrames>8192) return 0;
    try
    {
        // Immutable after first setup call; never used by the audio callback.
        // Exactly the same r8brain planner/packet bound as production capture.
        static const auto budgets=[]
        {
            std::array<std::array<std::array<uint32_t,33>,fixedInputRates.size()>,fixedOutputRates.size()> table{};
            for (size_t o=0;o<fixedOutputRates.size();++o)
              for (size_t r=0;r<fixedInputRates.size();++r)
            {
                const auto in=fixedInputRates[r],out=fixedOutputRates[o];
                if (!fixedRatesCompatible(in, out)) continue;
                r8b::CDSPResampler24 planner(in,out,16384);
                const uint32_t reserve=(in+99)/100;
                const uint32_t floor=std::max(512u,ClockBridge::minimumTrackingTarget(out,out,256));
                const auto lookahead=uint32_t(ClockBridge::filterLookaheadForRates(out,out));
                for (uint32_t q=1;q<=32;++q)
                {
                    const uint32_t ready=std::max(floor,uint32_t(std::ceil(q*256*1.0005))+lookahead);
                    const uint32_t target=(ready+255)/256*256;
                    table[o][r][q]=uint32_t(planner.getInputRequiredForOutput(int(target)))+reserve;
                }
            }
            return table;
        }();
        return budgets[size_t(output-fixedOutputRates.begin())][size_t(rate-fixedInputRates.begin())][(maximumOutputFrames+255)/256];
    }
    catch (...) { return 0; } // Setup failure never authorizes a smaller budget.
}
bool CaptureClockBridge::prepare(double inputRate, double outputRate, uint32_t maxInput,
    uint32_t rawTarget, bool drift, bool recovery, bool reserve, bool experimental, bool highQuality,
    bool idleRecovery, bool trimStartupSilence, bool enableSilentRetarget)
{
    state.reset(); source = {}; failure = PreparationFailure::unsupportedFormat;
    if (!supportedAudioSampleRate(inputRate) || !supportedAudioSampleRate(outputRate)) return false;
    auto next = std::make_unique<State>(); next->outputRate = uint32_t(outputRate);
    source.rawInputRate = uint32_t(inputRate); source.clockInputRate = uint32_t(inputRate);
    if (!highQuality)
    {
        next->original = std::make_unique<ClockBridge>();
        if (!next->original->prepare(inputRate,outputRate,maxInput,rawTarget,drift,recovery,reserve,experimental,0,
            idleRecovery,trimStartupSilence,enableSilentRetarget)) return false;
        const auto d = next->original->diagnostics();
        source.rawCapacityFrames = d.capacityFrames;
        source.rawFilterLookaheadFrames = uint32_t(d.filterLookaheadInputFrames);
        state = std::move(next); failure = PreparationFailure::none; return true;
    }
    // Explicit high-input conversion only. Keep48k input on the original path;
    // admitting a48k output domain does not qualify its response or runtime cost.
    if (std::find(fixedInputRates.begin(),fixedInputRates.end(),uint32_t(inputRate))==fixedInputRates.end()
        || std::find(fixedOutputRates.begin(),fixedOutputRates.end(),uint32_t(outputRate))==fixedOutputRates.end()
        || !fixedRatesCompatible(uint32_t(inputRate), uint32_t(outputRate))
        || !maxInput || maxInput > 8192
        || reserve || experimental || recovery) return false;
    if (rawTarget > 65536) { failure = PreparationFailure::bufferBudget; return false; }
    r8b::CDSPResampler24 planner(inputRate,outputRate,int(maxInput*2));
    const uint32_t packetReserve = uint32_t(std::ceil(inputRate / 100)); // One nominal10ms packet, explicit budget.
    if (rawTarget <= packetReserve) { failure = PreparationFailure::bufferBudget; return false; }
    const auto budget = rawTarget - packetReserve;
    const auto floor = std::max(512u,ClockBridge::minimumTrackingTarget(outputRate,outputRate,256));
    uint32_t low = (floor+255)/256, high = 16384/256, admitted = 0;
    while (low <= high)
    {
        const auto mid = low+(high-low)/2;
        if (uint32_t(planner.getInputRequiredForOutput(int(mid*256))) <= budget)
        { admitted = mid*256; low = mid+1; }
        else high = mid-1;
    }
    if (!admitted) { failure = PreparationFailure::bufferBudget; return false; }
    next->fixed = std::make_unique<FixedCaptureBridge>();
    FixedCaptureBridge::Config config;
    config.inputRate = uint32_t(inputRate); config.outputRate = uint32_t(outputRate);
    config.maximumPacketFrames = maxInput; config.rawTargetFrames = rawTarget;
    config.normalizedTargetFrames = admitted; config.maximumRenderFrames = 256; config.driftCorrection = drift;
    const auto prepared = next->fixed->prepare(config);
    if (!prepared.accepted) return false;
    const auto d = next->fixed->normalizedDiagnostics();
    source.fixedSrcActive = true; source.clockInputRate = uint32_t(outputRate);
    source.firstOutputRequiredRawFrames = prepared.firstOutputRequiredRawFrames;
    source.readyPrefixRawFrames = prepared.minimumRawTargetFrames;
    source.rawPacketReserveFrames = packetReserve;
    source.requiredRawTargetFrames = prepared.minimumRawTargetFrames + packetReserve;
    source.normalizedTargetFrames = admitted;
    source.rawCapacityFrames = uint32_t(std::floor(double(d.capacityFrames)*inputRate/outputRate));
    source.rawFilterLookaheadFrames = uint32_t(std::ceil(d.filterLookaheadInputFrames*inputRate/outputRate));
    state = std::move(next); failure = PreparationFailure::none; return true;
}
bool CaptureClockBridge::push(const float* const input[2], uint32_t frames) noexcept
{
    if (!state) return false;
    return state->fixed ? state->fixed->push(input,frames)==FixedCaptureBridge::Admission::accepted : state->original->push(input,frames);
}
bool CaptureClockBridge::pushCapturePacket(const float* const input[2], uint32_t frames, bool clean) noexcept
{
    if (!state) return false;
    // Preserve raw packet identity even when the fixed stage emits zero frames.
    // Dirty chronology must revoke device authority before PCM publication.
    return state->fixed ? state->fixed->pushCapturePacket(input,frames,clean)==FixedCaptureBridge::Admission::accepted
                        : state->original->pushCapturePacket(input,frames,clean);
}
ClockBridge::CaptureRepairResult CaptureClockBridge::pushCaptureRepair(const float* const gap[2], uint32_t missing,
    const float* const packet[2], uint32_t frames) noexcept
{
    using Result = ClockBridge::CaptureRepairResult;
    if (!state) return Result::faulted;
    if (state->original) return state->original->pushCaptureRepair(gap,missing,packet,frames);
    switch (state->fixed->repair(gap,missing,packet,frames))
    {
    case FixedCaptureBridge::Admission::accepted: return Result::accepted;
    case FixedCaptureBridge::Admission::invalidData: return Result::invalidData;
    case FixedCaptureBridge::Admission::noSpace: return Result::noSpace;
    case FixedCaptureBridge::Admission::bufferBudget: return Result::bufferBudget;
    default: return Result::faulted;
    }
}
bool CaptureClockBridge::render(float* const output[2], uint32_t frames, ClockBridge::SourceObservation* observation) noexcept
{
    if (!state) { if(observation)*observation={}; if(output)for(int c=0;c<2;++c)if(output[c])std::fill_n(output[c],frames,0.f); return false; }
    if (state->original) return state->original->render(output,frames,observation);
    FixedCaptureBridge::Observation normalized;
    const bool accepted = state->fixed->render(output,frames,&normalized);
    if (observation) *observation = normalized.normalized;
    return accepted;
}
bool CaptureClockBridge::requestSilentRetarget(uint32_t frames) noexcept
{
    return state && state->original && state->original->requestSilentRetarget(frames);
}
void CaptureClockBridge::cancelSilentRetarget() noexcept
{
    if (state && state->original) state->original->cancelSilentRetarget();
}
ClockBridge::Diagnostics CaptureClockBridge::diagnostics() const noexcept
{
    if (!state) return {};
    return state->fixed ? state->fixed->normalizedDiagnostics() : state->original->diagnostics();
}
ClockBridge::CapacityRejection CaptureClockBridge::capacityRejection() const noexcept
{
    return state && state->original ? state->original->capacityRejection() : ClockBridge::CapacityRejection{};
}
uint64_t CaptureClockBridge::publishedInputFrames() const noexcept
{
    if (!state) return 0;
    return state->fixed ? state->fixed->convertedFrames() : state->original->publishedInputFrames();
}
bool CaptureClockBridge::supportsOutputBurst(uint32_t frames) const noexcept
{
    if (!state || !frames || frames>8192) return false;
    const auto whole = (frames+255)/256*256;
    const auto d = diagnostics();
    const double input = source.clockInputRate, output = state->outputRate;
    const uint32_t required = std::max(ClockBridge::minimumTrackingTarget(input,output,256),
        uint32_t(std::ceil(whole*input/output*1.0005))+uint32_t(d.filterLookaheadInputFrames));
    return d.targetFrames >= required;
}
void CaptureClockBridge::observeCaptureClock(uint64_t frame, uint64_t qpc) noexcept
{
    if (!state) return;
    if (state->fixed) state->fixed->observeCaptureClock(frame,qpc);
    else state->original->observeCaptureClock(frame,qpc);
}
void CaptureClockBridge::invalidateCaptureClock() noexcept
{
    if (!state) return;
    if (state->fixed) state->fixed->invalidateCaptureClock();
    else state->original->invalidateCaptureClock();
}
void CaptureClockBridge::observeRenderClock(uint64_t position, uint64_t frequency, uint64_t qpc, bool accurate) noexcept
{
    if (!state) return;
    if (state->fixed) state->fixed->observeRenderClock(position,frequency,qpc,accurate);
    else state->original->observeRenderClock(position,frequency,qpc,accurate);
}
void CaptureClockBridge::beginRenderClockEpoch() noexcept
{
    if (state && state->original) state->original->beginRenderClockEpoch();
}
}
