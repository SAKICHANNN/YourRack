#include "transport/OutputLineage.h"
#include <filesystem>
#include <fstream>
#include <iostream>

namespace aura { int runOutputLineageNativeProbe(const std::wstring&); }
int wmain(int argc, wchar_t** argv)
{
    using namespace aura;
    using namespace aura::transport;
    if (argc != 2 || !std::filesystem::is_directory(argv[1])) return 2;
    unsigned checks = 0, failures = 0;
    auto check = [&](const char* name, bool ok) { ++checks; failures += !ok; std::cerr << (ok ? "PASS " : "FAIL ") << name << '\n'; };
    const PcmCodec::Format format{48000,2,32,32,8,PcmCodec::Type::float32,3};
    auto prepare = [&](OutputLineage& t) { t.prepare(1,48000); t.setFormat(format,false); };
    auto onePiece = [&](OutputLineage& t)
    {
        const auto id = t.quantum(0,{}, {},false,false,false);
        return t.piece(id,0,0,16,false,false,false,80,0,0);
    };
    std::array<std::byte,128> bytes{}; bytes.fill(std::byte{0x35});
    {
        OutputLineage t; t.prepare(128,48000); t.setFormat(format,false);
        check("explicit128s capacity covers post-minute output", t.enabled && t.flags==0
            && t.limit==6144000 && t.encoded.size()==49152000 && t.quanta.size()==256256);
        (void)t.begin(16); (void)onePiece(t); t.stageEncoded(bytes,true,0); t.commit(S_OK,10,11);
        check("short stop retains complete submission without claiming filled128s window",t.flags==0
            && t.released==16 && t.byteCount==128 && !t.windowComplete()
            && t.submissionCount==1 && t.submissions[0].retainedFrames==16);
    }
    {
        OutputLineage t; t.prepare(129,48000);
        check("duration above128s refuses allocation", !t.enabled && t.flags==OutputLineage::invalidCall
            && t.encoded.empty() && t.quanta.empty());
    }
    {
        OutputLineage t; check("disabled diagnostic does not start or allocate", !t.begin(16) && t.encoded.empty());
        prepare(t); check("begin before fill",t.begin(16)); check("actual piece retained",onePiece(t)!=nullptr);
        t.stageEncoded(bytes,true,0); bytes.fill(std::byte{0xcc});
        t.commit(E_FAIL,10,11);
        check("failed release retains staged bytes without advancing submission", t.released==0 && t.submissionCount==1
            && !t.submissions[0].submitted && t.submissions[0].payloadStaged
            && t.encoded[0]==std::byte{0x35} && t.flags==OutputLineage::releaseFailed);
    }
    {
        OutputLineage t; prepare(t); check("initial SILENT prepared",t.begin(16,true));
        t.stageEncoded({},false,2); t.commit(S_OK,10,11);
        check("SILENT has logical zeros and distinct origin, no payload read",t.flags==0 && t.released==16
            && t.submissions[0].initialSilence && t.submissions[0].flags==2 && t.pieceCount==0
            && std::all_of(t.encoded.begin(),t.encoded.begin()+128,[](auto b){return b==std::byte{};}));
    }
    {
        OutputLineage t; prepare(t);
        (void)t.begin(16); (void)onePiece(t); t.stageEncoded(bytes,true,0); t.commit(S_OK,10,11);
        (void)t.begin(16); (void)onePiece(t); t.stageEncoded(bytes,true,0);
        t.discardUnacquired();
        check("failed acquisition leaves the submitted prefix intact and hides the unacquired block",
            t.flags == OutputLineage::acquireFailed && !t.recording() && t.released == 16
            && t.submissionCount == 1 && t.quantumCount == 1 && t.pieceCount == 1 && t.byteCount == 128
            && t.submissions[0].submitted && t.encoded[127] == bytes.back());
    }
    for (unsigned mode=0; mode<7; ++mode)
    {
        OutputLineage t; prepare(t);
        if (mode==2) t.quanta.clear();
        if (mode==3) t.pieces.clear();
        if (mode==4) t.submissions.clear();
        if (mode==5) t.encoded.clear();
        (void)t.begin(16);
        if (mode!=0) (void)onePiece(t);
        if (mode==1) (void)onePiece(t);
        t.stageEncoded(bytes,true,0); t.commit(S_OK,mode==6 ? 0 : 10,11);
        check("missing/duplicate/overflow/bad brackets invalidate storage",t.flags!=0);
    }
    {
        OutputLineage t; prepare(t); (void)t.begin(16); (void)onePiece(t);
        t.commit(S_OK,10,11);
        check("missing encoded payload cannot masquerade as a recorded submission",t.flags & OutputLineage::invalidCall);
    }
    // One native callback extends beyond the bounded prefix. The retained piece
    // and encoded bytes stop at the same frame; the actual submission does not.
    {
        OutputLineage t; prepare(t); t.limit=7; (void)t.begin(16); (void)onePiece(t);
        t.stageEncoded(bytes,true,0); t.commit(S_OK,10,11);
        check("prefix completion differs from overflow",t.flags==0 && t.windowComplete() && t.released==16
            && t.byteCount==56 && t.pieces[0].frames==7 && t.submissions[0].retainedFrames==7 && !t.begin(16));
    }
    const auto backendExit = runOutputLineageNativeProbe(argv[1]);
    check("actual private Backend fill/SRC/pipe/fade/codec dataflow",backendExit==0);
    std::ofstream report(std::filesystem::path(argv[1])/L"recorder-results.json");
    report << "{\"checks\":" << checks << ",\"failures\":" << failures << ",\"backendExit\":" << backendExit << '}';
    return failures || !report ? 1 : 0;
}
