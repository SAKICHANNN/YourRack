#include "OutputLineage.h"
#include <filesystem>
#include <iomanip>
#include <sstream>

namespace aura::transport
{
namespace
{
DWORD writeNew(const std::filesystem::path& path, const void* data, size_t bytes) noexcept
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    auto* next = static_cast<const std::byte*>(data);
    while (bytes)
    {
        const auto chunk = static_cast<DWORD>(std::min<size_t>(bytes, 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(file, next, chunk, &written, nullptr) || written != chunk)
        { const auto error = GetLastError(); return error ? error : ERROR_WRITE_FAULT; }
        next += chunk; bytes -= chunk;
    }
    return FlushFileBuffers(file) ? ERROR_SUCCESS : GetLastError();
}
}
DWORD saveOutputLineage(const OutputLineage& t, const std::wstring& directory,
    uint32_t rawInputRate, uint32_t clockInputRate, bool fixedSrcActive) noexcept
{
    if (!t.requested) return ERROR_SUCCESS;
    try
    {
        LARGE_INTEGER frequency{};
        const bool qpcKnown = QueryPerformanceFrequency(&frequency) != FALSE;
        std::ostringstream j;
        j << std::boolalpha << std::setprecision(17);
        auto number = [&](auto value) { j << '"' << value << '"'; };
        j << "{\"schemaVersion\":1,\"scope\":\"WASAPI encoder and ReleaseBuffer only\","
            "\"metrologyValidated\":false,\"sourceUnits\":\"clock-input frames including SRC history\","
            "\"silenceBytes\":\"logical zeros for SILENT; not read from acquired memory\","
            "\"encodedFile\":\"output-lineage.pcm\",\"enabled\":" << t.enabled
            << ",\"flags\":" << t.flags << ",\"windowComplete\":" << t.windowComplete()
            << ",\"formatKnown\":" << t.formatKnown << ",\"qpcKnown\":" << qpcKnown << ",\"qpcFrequency\":";
        number(frequency.QuadPart);
        j << ",\"rawInputRate\":" << rawInputRate << ",\"clockInputRate\":" << clockInputRate
            << ",\"fixedSrcActive\":" << fixedSrcActive << ",\"staticSourceScopeSupported\":" << !fixedSrcActive
            << ",\"outputRate\":" << t.format.sampleRate << ",\"channels\":" << t.format.channels
            << ",\"containerBits\":" << t.format.containerBits << ",\"validBits\":" << t.format.validBits
            << ",\"blockAlign\":" << t.format.blockAlign << ",\"sampleType\":" << unsigned(t.format.type)
            << ",\"dither\":" << t.dither << ",\"frameLimit\":"; number(t.limit);
        j << ",\"successfulReleasedFrames\":"; number(t.released);
        j << ",\"encodedBytes\":"; number(t.byteCount);
        j << ",\"quantumCapacity\":" << t.quanta.size() << ",\"pieceCapacity\":" << t.pieces.size()
            << ",\"submissionCapacity\":" << t.submissions.size() << ",\"byteCapacity\":" << t.encoded.size();
        j << ",\"quanta\":[";
        for (size_t n = 0; n < t.quantumCount; ++n)
        {
            const auto& q = t.quanta[n]; const auto& s = q.source;
            const auto& h = q.identity; const auto& p = h.pipeline;
            if (n) j << ',';
            j << "{\"id\":"; number(q.id); j << ",\"streamFrame\":"; number(q.streamFrame);
            j << ",\"processed\":" << q.processed << ",\"fault\":" << q.fault << ",\"draining\":" << q.draining
                << ",\"handoffCalled\":" << h.called << ",\"transition\":" << h.transition
                << ",\"phaseBefore\":" << unsigned(h.phaseBefore) << ",\"outputPhase\":" << unsigned(h.outputPhase)
                << ",\"phaseAfter\":" << unsigned(h.phaseAfter) << ",\"inputRequest\":"; number(h.inputRequest);
            j << ",\"outputRequest\":"; number(h.outputRequest);
            j << ",\"pipelineState\":" << unsigned(p.state) << ",\"pipelineCalled\":" << p.called
                << ",\"inputPublished\":" << p.inputPublished << ",\"outputAccepted\":" << p.outputAccepted
                << ",\"inputSequence\":"; number(p.inputSequence); j << ",\"outputSequence\":"; number(p.outputSequence);
            j << ",\"source\":{\"called\":" << s.called << ",\"headAcquired\":" << s.headAcquired
                << ",\"callSucceeded\":" << s.callSucceeded << ",\"sourceBacked\":" << s.sourceBacked
                << ",\"syntheticRecovery\":" << s.syntheticRecovery << ",\"requestedFrames\":" << s.requestedFrames
                << ",\"statusBefore\":" << unsigned(s.statusBefore) << ",\"statusAfter\":" << unsigned(s.statusAfter)
                << ",\"acquiredHead\":"; number(s.acquiredHead);
            j << ",\"cursorBefore\":"; number(s.cursorBefore); j << ",\"cursorAfter\":"; number(s.cursorAfter);
            j << ",\"fractionBefore\":" << s.fractionBefore << ",\"fractionAfter\":" << s.fractionAfter
                << ",\"correctionPpmBefore\":" << s.correctionPpmBefore << ",\"correctionPpmAfter\":" << s.correctionPpmAfter
                << ",\"nominalRatio\":" << s.nominalRatio << ",\"sourceCallBeginQpc\":"; number(s.sourceCallBeginQpc);
            j << ",\"sourceCallEndQpc\":"; number(s.sourceCallEndQpc); j << "}}";
        }
        j << "],\"pieces\":[";
        for (size_t n = 0; n < t.pieceCount; ++n)
        {
            const auto& p = t.pieces[n]; if (n) j << ',';
            j << "{\"quantum\":"; number(p.quantum);
            j << ",\"bufferOffset\":" << p.bufferOffset << ",\"quantumOffset\":" << p.quantumOffset << ",\"frames\":" << p.frames
                << ",\"processed\":" << p.processed << ",\"fault\":" << p.fault << ",\"draining\":" << p.draining
                << ",\"fadeDuration\":" << p.fadeDuration << ",\"fadeBefore\":" << p.fadeBefore << ",\"fadeAfter\":" << p.fadeAfter
                << ",\"gainBefore\":" << p.gainBefore << ",\"gainAfter\":" << p.gainAfter << '}';
        }
        j << "],\"submissions\":[";
        for (size_t n = 0; n < t.submissionCount; ++n)
        {
            const auto& s = t.submissions[n]; if (n) j << ',';
            j << "{\"streamFrame\":"; number(s.streamFrame); j << ",\"byteOffset\":"; number(s.byteOffset);
            j << ",\"firstPiece\":"; number(s.firstPiece); j << ",\"pieces\":"; number(s.pieces);
            j << ",\"frames\":" << s.frames << ",\"retainedFrames\":" << s.retainedFrames << ",\"flags\":" << s.flags
                << ",\"converted\":" << s.converted << ",\"initialSilence\":" << s.initialSilence
                << ",\"submitted\":" << s.submitted << ",\"payloadStaged\":" << s.payloadStaged
                << ",\"releaseResult\":" << s.releaseResult << ",\"releaseBeginQpc\":";
            number(s.releaseBeginQpc); j << ",\"releaseEndQpc\":"; number(s.releaseEndQpc); j << '}';
        }
        j << "]}";
        const auto rawError = writeNew(std::filesystem::path(directory) / L"output-lineage.pcm", t.encoded.data(), t.byteCount);
        if (rawError) return rawError;
        const auto text = j.str();
        return writeNew(std::filesystem::path(directory) / L"output-lineage.json", text.data(), text.size());
    }
    catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}
}
