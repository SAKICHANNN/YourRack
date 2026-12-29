#pragma once
#include "ClockBridge.h"
#include "GraphHandoff.h"
#include "PcmCodec.h"
#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace aura::transport
{
// Optional single render-owner diagnostics. Prepare before streams; export only
// after join. Never feeds audio/control decisions. All callback storage is fixed.
// Sequence/request identifies the actual accepted worker packet, not the input
// published by that same call. Pieces retain that identity across native buffers.
class OutputLineage
{
public:
    enum Flag : uint32_t
    {
        allocationFailed = 1, quantumOverflow = 2, pieceOverflow = 4,
        submissionOverflow = 8, byteOverflow = 16, releaseFailed = 32,
        invalidCall = 64, unsupportedFormat = 128, acquireFailed = 256
    };
    struct Quantum
    {
        uint64_t id = 0, streamFrame = 0;
        ClockBridge::SourceObservation source;
        GraphHandoff::CallIdentity identity;
        bool processed = false, fault = false, draining = false;
    };
    struct Piece
    {
        uint64_t quantum = 0;
        uint32_t bufferOffset = 0, quantumOffset = 0, frames = 0;
        uint32_t fadeDuration = 0, fadeBefore = 0, fadeAfter = 0;
        float gainBefore = 0, gainAfter = 0;
        bool processed = false, fault = false, draining = false;
    };
    struct Submission
    {
        uint64_t streamFrame = 0, byteOffset = 0, firstPiece = 0, pieces = 0;
        uint32_t frames = 0, retainedFrames = 0, flags = 0;
        int32_t releaseResult = E_PENDING;
        int64_t releaseBeginQpc = 0, releaseEndQpc = 0;
        bool converted = false, initialSilence = false, submitted = false;
        bool payloadStaged = false;
    };

    void prepare(uint32_t seconds, uint32_t rate) noexcept
    {
        if (!seconds) return;
        requested = true;
        if (seconds > 128 || !supportedAudioSampleRate(rate))
        { flags |= invalidCall; return; }
        limit = uint64_t(seconds) * rate;
        try
        {
            const size_t records = size_t(seconds) * 2000 + 256;
            quanta.resize(records); pieces.resize(records * 2); submissions.resize(records);
            encoded.resize(size_t(limit) * 8); // Largest supported stereo format.
            enabled = true;
        }
        catch (...) { flags |= allocationFailed; }
    }
    void setFormat(PcmCodec::Format value, bool usesDither) noexcept
    {
        format = value; dither = usesDither;
        formatKnown = value.channels == 2 && value.blockAlign > 0 && value.blockAlign <= 8;
        if (requested && !formatKnown) flags |= unsupportedFormat;
    }
    bool begin(uint32_t count, bool initialSilence = false) noexcept
    {
        if (!enabled || released >= limit) return false;
        if (pending) { flags |= invalidCall; return false; }
        if (!count || !formatKnown) { flags |= invalidCall; return false; }
        stage = {}; stage.streamFrame = released; stage.frames = count;
        stage.retainedFrames = static_cast<uint32_t>(std::min<uint64_t>(count, limit - released));
        stage.byteOffset = byteCount; stage.firstPiece = pieceCount;
        firstQuantum = quantumCount;
        stage.initialSilence = initialSilence;
        pending = true; staged = false;
        return true;
    }
    bool recording() const noexcept { return pending; }
    uint64_t quantum(uint64_t bufferOffset, const ClockBridge::SourceObservation& source,
        const GraphHandoff::CallIdentity& identity, bool processed, bool fault, bool draining) noexcept
    {
        if (!pending || bufferOffset >= stage.retainedFrames) return 0;
        if (quantumCount == quanta.size()) { flags |= quantumOverflow; return 0; }
        const auto id = uint64_t(quantumCount) + 1;
        quanta[quantumCount++] = {id, stage.streamFrame + bufferOffset, source, identity, processed, fault, draining};
        return id;
    }
    Piece* piece(uint64_t quantumId, uint32_t bufferOffset, uint32_t quantumOffset,
        uint32_t count, bool processed, bool fault, bool draining,
        uint32_t fadeDuration, uint32_t fadePosition, float gain) noexcept
    {
        if (!pending || bufferOffset >= stage.retainedFrames) return nullptr;
        if (pieceCount == pieces.size()) { flags |= pieceOverflow; return nullptr; }
        if (!quantumId || quantumId > quantumCount || quantumOffset >= transport::frames
            || !count || count > transport::frames - quantumOffset)
            flags |= invalidCall;
        const auto retained = std::min(count, stage.retainedFrames - bufferOffset);
        auto& p = pieces[pieceCount++];
        p = {quantumId, bufferOffset, quantumOffset, retained, fadeDuration, fadePosition, fadePosition,
            gain, gain, processed, fault, draining};
        return &p;
    }
    // Capture the bytes intended for ReleaseBuffer, either from the acquired
    // buffer or from private staging. SILENT has no defined native payload.
    void stageEncoded(std::span<const std::byte> bytes, bool converted, uint32_t releaseFlags) noexcept
    {
        if (!pending) return;
        stage.converted = converted; stage.flags = releaseFlags;
        stage.pieces = pieceCount - stage.firstPiece;
        const auto count = size_t(stage.retainedFrames) * format.blockAlign;
        if (byteCount > encoded.size() || count > encoded.size() - byteCount)
        { flags |= byteOverflow; return; }
        if (releaseFlags & 2) std::fill_n(encoded.data() + byteCount, count, std::byte{});
        else
        {
            if (!converted || bytes.size() < count) { flags |= invalidCall; return; }
            std::memcpy(encoded.data() + byteCount, bytes.data(), count);
        }
        byteCount += count; staged = true;
    }
    void discardUnacquired() noexcept
    {
        if (!pending) return;
        quantumCount = firstQuantum;
        pieceCount = stage.firstPiece;
        byteCount = stage.byteOffset;
        flags |= acquireFailed;
        pending = false; staged = false;
    }
    // Includes failed attempts. Only native success advances the output stream.
    void commit(int32_t result, int64_t beginQpc, int64_t endQpc) noexcept
    {
        if (!pending) return;
        stage.releaseResult = result; stage.releaseBeginQpc = beginQpc; stage.releaseEndQpc = endQpc;
        stage.submitted = SUCCEEDED(result);
        stage.payloadStaged = staged;
        if (!staged || beginQpc <= 0 || endQpc < beginQpc) flags |= invalidCall;
        uint32_t end = 0;
        for (size_t n = size_t(stage.firstPiece); n < pieceCount; ++n)
        {
            const auto& p = pieces[n];
            if (p.bufferOffset != end || !p.quantum || p.quantum > quantumCount) flags |= invalidCall;
            else if (quanta[size_t(p.quantum - 1)].streamFrame + p.quantumOffset != stage.streamFrame + p.bufferOffset)
                flags |= invalidCall;
            end += p.frames;
        }
        if (stage.initialSilence ? end != 0 : end != stage.retainedFrames) flags |= invalidCall;
        if (FAILED(result)) flags |= releaseFailed;
        if (submissionCount == submissions.size()) flags |= submissionOverflow;
        else submissions[submissionCount++] = stage;
        if (stage.submitted) released += stage.frames;
        pending = false; staged = false;
    }
    // A completed prefix may still contain priming/fault/transition/unknown
    // ancestry. This is storage status only, never a metrology-valid verdict.
    bool windowComplete() const noexcept { return enabled && released >= limit; }
    bool requested = false, enabled = false, formatKnown = false, dither = false;
    uint32_t flags = 0;
    uint64_t limit = 0, released = 0;
    size_t quantumCount = 0, pieceCount = 0, submissionCount = 0, byteCount = 0;
    PcmCodec::Format format;
    std::vector<Quantum> quanta;
    std::vector<Piece> pieces;
    std::vector<Submission> submissions;
    std::vector<std::byte> encoded;
private:
    bool pending = false, staged = false;
    size_t firstQuantum = 0;
    Submission stage;
};
// Independent sidecars, CREATE_NEW; no change to the existing AURATIM1 format.
// JSON is written last. Missing JSON/raw file or nonzero error is incomplete.
DWORD saveOutputLineage(const OutputLineage&, const std::wstring& directory,
    uint32_t rawInputRate, uint32_t clockInputRate, bool fixedSrcActive) noexcept;
}
