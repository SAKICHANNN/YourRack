#include "transport/CaptureClockBridge.h"
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <vector>

namespace { thread_local bool monitoring = false; thread_local uint64_t newCalls = 0; }
void* operator new(size_t n) { if (monitoring) ++newCalls; if (auto p = std::malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

// Whole production converter, analytic input independent of converter kernels.
// Emits complete finite output for an independent frequency-domain oracle.
int main(int argc, char** argv)
{
    if (argc != 2 || !std::filesystem::is_directory(argv[1])) return 2;
    const std::filesystem::path directory(argv[1]);
    const auto result = directory / "converter.json";
    if (std::filesystem::exists(result)) return 2;
    std::ofstream report(result, std::ios::binary);
    report << "{\"outputRate\":48000,\"warmupFrames\":96000,\"analysisFrames\":96000,\"runs\":[";
    int failures = 0, index = 0;
    constexpr double pi = 3.1415926535897932384626433832795;
    constexpr uint32_t outputRate = 48000, quantum = 256, totalOutput = 192000;
    for (uint32_t inputRate : {96000u, 192000u})
    {
        const auto pcm = directory / (std::to_string(inputRate) + "-48000.f32");
        if (std::filesystem::exists(pcm)) return 2;
        aura::CaptureClockBridge converter;
        const bool prepared = converter.prepare(inputRate, outputRate, 8192, 16384, false, false, false, false, true);
        if (!prepared) return 3;
        const auto metadata = converter.metadata();
        const uint32_t packet = inputRate / outputRate * quantum;
        std::array<std::vector<float>, 2> input, output;
        for (auto& c : input) c.resize(size_t(inputRate) * 5);
        for (auto& c : output) c.resize(totalOutput);
        for (size_t n = 0; n < input[0].size(); ++n)
        {
            const auto sine = [&](double hz) { return std::sin(2 * pi * hz * double(n) / inputRate); };
            input[0][n] = float(.01 + .02 * (sine(997) + sine(10007) + sine(19997) + sine(26003) + sine(33001) + sine(47011)));
            input[1][n] = float(-.02 + .03 * (sine(1501) + sine(17003)));
        }
        uint32_t raw = 0;
        bool accepted = true;
        newCalls = 0;
        size_t packetIndex = 0;
        const std::array<uint32_t,5> varied{1,7,509,960,8192};
        const uint64_t ready = converter.diagnostics().targetFrames + 128;
        // Occupancy telemetry is consumer-published. The producer counter is
        // also used for irregular packets, without borrowing UI snapshots.
        const auto fillTo = [&](uint64_t needed)
        {
            while (accepted && converter.publishedInputFrames() < needed)
            {
                const uint32_t frames = inputRate == 96000 ? varied[packetIndex++ % varied.size()] : packet;
                if (raw + frames > input[0].size()) { accepted = false; break; }
                const float* next[2]{input[0].data() + raw, input[1].data() + raw};
                monitoring = true; const bool ok = converter.pushCapturePacket(next, frames); monitoring = false;
                accepted &= ok; raw += frames;
            }
        };
        fillTo(ready);
        const auto seed = raw;
        std::array<double, totalOutput / quantum> processingUs{};
        for (uint32_t frame = 0; frame < totalOutput && accepted; frame += quantum)
        {
            float* destination[2]{output[0].data() + frame, output[1].data() + frame};
            const auto begin = std::chrono::steady_clock::now();
            fillTo(ready + frame + quantum);
            monitoring = true;
            const bool rendered = accepted && converter.render(destination, quantum);
            monitoring = false;
            const auto end = std::chrono::steady_clock::now();
            processingUs[frame / quantum] = std::chrono::duration<double, std::micro>(end - begin).count();
            accepted &= rendered;
        }
        std::ofstream samples(pcm, std::ios::binary);
        for (uint32_t n = 0; n < totalOutput; ++n)
            for (int c = 0; c < 2; ++c) samples.write(reinterpret_cast<const char*>(&output[c][n]), sizeof(float));
        samples.close();
        const auto diagnostics = converter.diagnostics();
        const bool passed = accepted && samples.good() && newCalls == 0
            && diagnostics.underruns == 0 && diagnostics.overflows == 0
            && diagnostics.renderedFrames == totalOutput && metadata.fixedSrcActive;
        failures += !passed;
        if (index++) report << ',';
        report << "{\"inputRate\":" << inputRate << ",\"prepared\":true,\"passed\":" << (passed ? "true" : "false")
               << ",\"renderedFrames\":" << diagnostics.renderedFrames << ",\"seedRawFrames\":" << seed
               << ",\"configuredRawPrefillFrames\":16384,\"requiredRawTargetFrames\":" << metadata.requiredRawTargetFrames
               << ",\"fixedFirstOutputRequiredRawFrames\":" << metadata.firstOutputRequiredRawFrames
               << ",\"normalizedTargetFrames\":" << metadata.normalizedTargetFrames
               << ",\"callbackNewCalls\":" << newCalls << ",\"underruns\":" << diagnostics.underruns
               << ",\"overflows\":" << diagnostics.overflows << ",\"callbackWallUs\":[";
        for (size_t n = 0; n < processingUs.size(); ++n) { if (n) report << ','; report << processingUs[n]; }
        report << "]}";
        std::cout << inputRate << " -> 48000 " << (passed ? "PASS" : "FAIL") << '\n';
    }
    report << "],\"failed\":" << failures << ",\"scope\":\"Whole converter with drift correction disabled; C++ new/new[] counter only, not a malloc tracer. Wall service time includes scheduler effects, not CPU usage or deadline qualification. No audio devices.\"}";
    return report.good() ? (failures ? 1 : 0) : 3;
}
