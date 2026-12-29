#include "transport/CaptureRecoveryPcm.h"
#include <cmath>
#include <iostream>
#include <memory>

int main()
{
    using Recorder = aura::transport::CaptureRecoveryPcm;
    auto recorder = std::make_unique<Recorder>();
    std::array<std::array<float, Recorder::maximumPacket>, 2> raw{}, shaped{}, gap{};
    const float* source[]{raw[0].data(), raw[1].data()};
    const float* processed[]{shaped[0].data(), shaped[1].data()};
    const float* replacement[]{gap[0].data(), gap[1].data()};
    int failed = 0, cases = 0;
    auto check = [&](bool accepted, const char* name)
    { ++cases; if (!accepted) { ++failed; std::cerr << "FAIL: " << name << '\n'; } };
    auto fill = [&](uint32_t count, uint32_t offset)
    {
        for (uint32_t i = 0; i < count; ++i)
            for (int c = 0; c < 2; ++c)
            {
                raw[c][i] = float(offset + i + uint32_t(c) * 20000) / 32768.0f;
                shaped[c][i] = raw[c][i] * .5f;
            }
    };
    auto publish = [&](uint32_t count, uint64_t position, bool marker, uint32_t missing = 0)
    {
        if (!recorder->stage(source, count)) return false;
        return recorder->commit(processed, count, marker, position - missing, true,
            {position, position * 200, count, marker ? 1u : 0u, missing, 0, 0, true}, replacement);
    };
    fill(4000, 0); check(publish(4000, 0, false), "ordinary successful capture feeds rolling prehistory");
    check(!recorder->present, "normal playback does not invent a recovery");
    fill(480, 9000); check(recorder->stage(source, 480), "stage raw packet without publication");
    check(!recorder->commit(nullptr, 480, true, 4000, true,
        {4000, 0, 480, 1, 0, 0, 0, true}, nullptr) && !recorder->present,
        "unpublished or invalid packet cannot establish an event");
    check(recorder->sourceIncomplete, "invalid recorder call leaves explicit evidence warning");
    check(!recorder->stage(nullptr, 0), "empty staging is a no-op");
    fill(480, 4000); gap[0][0] = .125f; gap[1][0] = -.125f;
    check(publish(480, 4339, true, 339), "first successful recovery retains gap and raw/shaped pair");
    bool preceding = recorder->beforeFrames == Recorder::beforeCapacity;
    for (uint32_t i = 0; i < recorder->beforeFrames; ++i)
        for (int c = 0; c < 2; ++c)
            preceding &= recorder->before[c][i] == float(4000 - Recorder::beforeCapacity + i + uint32_t(c) * 20000) / 32768.0f;
    check(preceding, "prehistory wraps chronologically and excludes unpublished packet");
    check(recorder->raw[0][0] == raw[0][0] && recorder->concealed[0][0] == shaped[0][0]
        && recorder->raw[0][0] != recorder->concealed[0][0], "raw is captured before in-place processing");
    check(recorder->expectedPosition == 4000 && recorder->devicePosition == 4339
        && recorder->firstGapFrames == 339 && recorder->firstGap[1][0] == -.125f,
        "first replacement gap and exact positions preserved independently");
    fill(8192, 4480); check(publish(8192, 4819, true), "marked successor appends without replacing first event");
    check(recorder->complete() && recorder->packetCount == 2
        && recorder->packets[1].frames == 8192 && recorder->packets[1].storedFrames == 7712
        && recorder->packets[1].offset == 480, "partial last packet is explicitly bounded");
    const float frozen = recorder->raw[0][0];
    check(!recorder->stage(source, 1) && recorder->raw[0][0] == frozen
        && recorder->devicePosition == 4339, "later packets cannot overwrite completed first window");
    auto shortRecorder = std::make_unique<Recorder>();
    shortRecorder->stage(source, 1);
    shortRecorder->commit(processed, 1, true, 0, false, {0, 0, 1, 1, 0, 0, 0, false}, nullptr);
    for (uint32_t i = 1; i < Recorder::packetCapacity + 2; ++i)
    {
        shortRecorder->stage(source, 1);
        shortRecorder->commit(processed, 1, false, i, true, {i, i, 1, 0, 0, 0, 0, true}, nullptr);
    }
    check(!shortRecorder->complete() && shortRecorder->metadataTruncated
        && shortRecorder->packetCount == Recorder::packetCapacity && shortRecorder->beforeFrames == 0,
        "early stop and tiny-packet metadata overflow remain explicitly incomplete");
    auto rejected = std::make_unique<Recorder>();
    check(!rejected->stage(source, Recorder::maximumPacket + 1) && rejected->sourceIncomplete,
        "oversized packet cannot silently disappear from diagnostic chronology");
    rejected = std::make_unique<Recorder>(); rejected->stage(source, 1);
    check(!rejected->commit(processed, 1, true, 0, true,
        {8193, 0, 1, 1, 8193, 0, 0, true}, replacement) && rejected->sourceIncomplete && !rejected->present,
        "gap beyond fixed storage cannot masquerade as complete event");
    std::cout << cases << " cases, " << failed << " failures\n";
    return failed ? 1 : 0;
}
