// Compiled only by AuraOutputLineageTests, inside WasapiBackend.cpp so this
// fixture exercises the actual private fillRenderPcm and submission policy.
// Source, worker peer and native ReleaseBuffer result are synthetic; no device.
#include <cstdio>
#include <source_location>

namespace aura
{
struct OutputLineageNativeProbe
{
    using State = WasapiBackend::State;
    static void initialise(transport::Shared& s, uint32_t owner, uint32_t rate)
    {
        s.ownerPid = owner; s.sampleRate = s.preparedSampleRate = rate;
        s.historyKind = transport::HistoryKind::finite;
        InterlockedExchange(&s.ready, 1);
    }
    static int run(const std::wstring& directory)
    {
        using namespace transport;
        unsigned checks = 0, failures = 0;
        auto check = [&](bool ok, std::source_location where = std::source_location::current())
        {
            ++checks;
            if (!ok) { ++failures; std::fprintf(stderr, "Native render check failed at line %u\n", unsigned(where.line())); }
        };
        {
            WasapiBackend backend;
            auto& s = *backend.state;
            State::RenderCursor cursor;
            std::array<float, 128> signal{};
            const float* submitted[2]{signal.data(), signal.data()};
            const auto publish = [&](float level)
            {
                signal.fill(level);
                s.recordRenderSubmission(cursor, submitted, uint32_t(signal.size()), true, {});
            };
            publish(2.0f);
            for (size_t i = 0; i < signal.size(); ++i)
                signal[i] = 2.0f * float(signal.size() - 1 - i) / float(signal.size() - 1);
            s.recordRenderSubmission(cursor, submitted, uint32_t(signal.size()), true, {});
            const auto loud = backend.diagnostics();
            publish(0.0f);
            const auto silence = backend.diagnostics();
            publish(1.10f);
            const auto mild = backend.diagnostics();
            check(loud.renderRecentEstimatedOverload && loud.renderLatestOverloadPeak >= 2.0);
            check(silence.renderLatestOverloadPeak == loud.renderLatestOverloadPeak);
            check(mild.renderRecentEstimatedOverload && mild.renderLatestOverloadPeak > 1.0
                && mild.renderLatestOverloadPeak < 1.3 && mild.renderEstimatedPeak == loud.renderEstimatedPeak);
            const auto now = GetTickCount64();
            s.lastEstimatedOverloadTick.store(now > 2000 ? now - 2000 : 0);
            const auto expired = backend.diagnostics();
            check(!expired.renderRecentEstimatedOverload && expired.renderLatestOverloadPeak == 0
                && expired.renderEstimatedPeak == loud.renderEstimatedPeak);
        }
        const uint32_t rate = 48000;
        const std::array<uint32_t, 8> callbacks{63, 480, 257, 511, 129, 512, 37, 1024};
        const std::array<PcmCodec::Format, 3> formats{{
            {rate,2,32,32,8,PcmCodec::Type::float32,3},
            {rate,2,24,24,6,PcmCodec::Type::signedInteger,3},
            {rate,2,32,24,8,PcmCodec::Type::signedInteger,3}}};
        bool exported = false;
        for (const auto& format : formats)
        {
            std::vector<std::byte> baseline;
            for (int traceMode : {0, 1, 2})
            {
                const bool tracing = traceMode != 0;
                const bool shortTrace = traceMode == 2;
                WasapiBackend backend; auto& s = *backend.state;
                auto shared = std::make_unique<Shared>();
                initialise(*shared, GetCurrentProcessId(), rate);
                check(s.pipeline.prepare(*shared, 3, rate));
                check(s.startupFade.prepare(rate));
                ClockBridge reference;
                check(reference.prepare(rate, rate, 8192, 1024, false)
                    && s.clock.prepare(rate, rate, 8192, 1024, false));
                std::array<std::vector<float>, 2> original;
                for (auto& c : original) c.resize(6144);
                for (size_t n = 0; n < original[0].size(); ++n)
                {
                    original[0][n] = float(.15 * std::sin(.031 * double(n)) + .03);
                    original[1][n] = float(.11 * std::cos(.047 * double(n)) - .02);
                }
                const float* source[2]{original[0].data(), original[1].data()};
                check(reference.push(source, 6144) && s.clock.push(source, 6144));
                std::array<std::array<std::array<float, frames>, 2>, 12> expectedInput{};
                std::array<ClockBridge::SourceObservation, 12> expectedSource{};
                for (size_t q = 0; q < expectedInput.size(); ++q)
                {
                    float* channels[2]{expectedInput[q][0].data(), expectedInput[q][1].data()};
                    check(reference.render(channels, frames, &expectedSource[q]));
                    Packet packet; packet.sequence = q + 1; packet.count = frames;
                    for (uint32_t n = 0; n < frames; ++n)
                    {
                        packet.audio[0][n] = channels[0][n] * .5f + channels[1][n] * .125f;
                        packet.audio[1][n] = channels[1][n] * -.375f + channels[0][n] * .0625f;
                    }
                    check(push(shared->output, packet));
                }
                if (tracing) s.outputLineage.prepare(1, rate);
                constexpr uint32_t shortLimit = 900; // Cuts through a faded DSP block.
                if (shortTrace) s.outputLineage.limit = shortLimit;
                const bool dither = format.type == PcmCodec::Type::signedInteger;
                s.outputLineage.setFormat(format, dither);
                s.pipeline.enableIdentity(tracing);
                PcmCodec codec; check(codec.prepare(format, dither ? PcmCodec::Dither::tpdf : PcmCodec::Dither::off, 1, 8192));
                State::RenderCursor cursor;
                std::vector<std::byte> emitted;
                OutputStartupFade expectedFade; check(expectedFade.prepare(rate));
                uint64_t emittedFrames = 0;
                bool correctPcm = true;
                bool split = false, delayed = false, allPublished = true, allPieces = true, allSource = true;
                size_t publications = 0;
                for (const auto count : callbacks)
                {
                    const bool active = s.outputLineage.begin(count);
                    std::array<std::array<float,8192>,2> pcm{};
                    float* output[2]{pcm[0].data(), pcm[1].data()};
                    const auto filled = s.fillRenderPcm(cursor, output, count, false, false);
                    check(!filled.fault);
                    // Independently assemble the older transformed worker block
                    // in stream coordinates. A current-input/old-output swap or
                    // wrong cursor split changes these actual sample bytes.
                    for (uint32_t n = 0; n < count; ++n)
                    {
                        const auto q = size_t((emittedFrames + n) / frames);
                        const auto offset = size_t((emittedFrames + n) % frames);
                        float left = 0, right = 0;
                        if (q >= 3)
                        {
                            const auto a = expectedInput[q - 3][0][offset], b = expectedInput[q - 3][1][offset];
                            left = a * .5f + b * .125f; right = b * -.375f + a * .0625f;
                        }
                        expectedFade.apply(left, right, q >= 3);
                        correctPcm &= std::bit_cast<uint32_t>(left) == std::bit_cast<uint32_t>(pcm[0][n])
                            && std::bit_cast<uint32_t>(right) == std::bit_cast<uint32_t>(pcm[1][n]);
                    }
                    emittedFrames += count;
                    std::vector<std::byte> bytes(size_t(count) * format.blockAlign);
                    const bool converted = codec.encode({pcm[0].data(),count}, {pcm[1].data(),count}, bytes);
                    check(converted);
                    emitted.insert(emitted.end(), bytes.begin(), bytes.end());
                    if (active) s.outputLineage.stageEncoded(bytes, converted, 0);
                    // Emulate loss of the acquired buffer after ReleaseBuffer.
                    std::fill(bytes.begin(), bytes.end(), std::byte{0xcc});
                    s.outputLineage.commit(S_OK, 101, 102);
                    const float* submitted[2]{pcm[0].data(), pcm[1].data()};
                    s.recordRenderSubmission(cursor, submitted, count, converted, filled);
                    Packet input;
                    while (pop(shared->input, input))
                    {
                        allPublished &= input.sequence == publications + 1 && input.count == frames
                            && publications < expectedInput.size();
                        if (publications < expectedInput.size())
                            allPublished &= std::memcmp(input.audio.data(), expectedInput[publications].data(), 2 * frames * sizeof(float)) == 0;
                        ++publications;
                    }
                }
                check(allPublished && publications == expectedInput.size());
                check(correctPcm);
                if (!tracing) baseline = emitted;
                else if (shortTrace)
                {
                    auto& t = s.outputLineage;
                    check(emitted == baseline && t.flags == 0 && t.windowComplete() && t.pieceCount > 0
                        && t.byteCount == size_t(shortLimit) * format.blockAlign
                        && std::memcmp(t.encoded.data(), emitted.data(), t.byteCount) == 0);
                    if (t.pieceCount)
                    {
                        const auto& last = t.pieces[t.pieceCount - 1];
                        const auto faded = shortLimit - 3 * frames;
                        check(last.fadeAfter == faded && last.gainAfter == float(faded - 1) / float(rate / 100 - 1));
                    }
                }
                else
                {
                    auto& t = s.outputLineage;
                    check(emitted == baseline);
                    check(t.flags == 0 && t.submissionCount == callbacks.size()
                        && t.quantumCount == expectedInput.size() && t.byteCount == emitted.size());
                    check(std::memcmp(t.encoded.data(), emitted.data(), emitted.size()) == 0);
                    for (size_t q = 0; q < t.quantumCount; ++q)
                    {
                        const auto& identity = t.quanta[q].identity.pipeline;
                        const auto& observed = t.quanta[q].source; const auto& expected = expectedSource[q];
                        allSource &= observed.sourceBacked && observed.cursorBefore == expected.cursorBefore
                            && observed.cursorAfter == expected.cursorAfter && observed.fractionBefore == expected.fractionBefore
                            && observed.fractionAfter == expected.fractionAfter && observed.correctionPpmAfter == expected.correctionPpmAfter;
                        if (identity.inputSequence == 4 && identity.outputSequence == 1 && identity.outputAccepted) delayed = true;
                    }
                    for (size_t b = 0; b < t.submissionCount; ++b)
                    {
                        const auto& submission = t.submissions[b]; uint32_t end = 0;
                        for (uint64_t n = submission.firstPiece; n < submission.firstPiece + submission.pieces; ++n)
                        {
                            const auto& p = t.pieces[size_t(n)];
                            allPieces &= p.bufferOffset == end && p.quantum && p.quantum <= t.quantumCount;
                            end += p.frames; split |= p.quantumOffset != 0;
                            if (p.processed && p.quantum && p.quantum <= t.quantumCount)
                            {
                                const auto& identity = t.quanta[size_t(p.quantum - 1)].identity.pipeline;
                                allPieces &= identity.outputAccepted && identity.outputSequence + 3 == identity.inputSequence;
                            }
                        }
                        allPieces &= end == submission.frames;
                    }
                    check(split && delayed && allPieces && allSource);
                    if (!exported) { check(saveOutputLineage(t, directory, rate, rate, false) == ERROR_SUCCESS); exported = true; }
                }
            }
        }
        // Drive the production render cursor across a split worker block.
        // Nonconstant stereo samples distinguish a programme fade from a hold.
        for (const auto stopRate : audioSampleRates)
        for (const bool failing : {false, true})
        {
            WasapiBackend backend; auto& s = *backend.state;
            auto shared = std::make_unique<Shared>(); initialise(*shared, GetCurrentProcessId(), stopRate);
            constexpr uint32_t delay = 3;
            constexpr uint32_t warm = 20 * frames + 31;
            const uint32_t fade = stopRate / 100;
            check(s.pipeline.prepare(*shared, delay, stopRate) && s.startupFade.prepare(stopRate));
            s.stopFade.prepare(stopRate);
            check(s.clock.prepare(stopRate, stopRate, 16384, 1024, false));
            std::vector<float> zeros(12288);
            const float* input[2]{zeros.data(), zeros.data()};
            check(s.clock.push(input, uint32_t(zeros.size())));
            const auto programme = [](uint32_t channel, uint32_t frame)
            { return float(channel + 1) * .002f * float(int(frame % 211) - 105); };
            for (uint32_t q = 0; q < 40; ++q)
            {
                Packet p; p.sequence = q + 1; p.count = frames;
                for (uint32_t c = 0; c < 2; ++c)
                    for (uint32_t n = 0; n < frames; ++n) p.audio[c][n] = programme(c, q * frames + n);
                check(push(shared->output, p));
            }
            State::RenderCursor cursor;
            std::array<std::vector<float>, 2> samples{std::vector<float>(warm), std::vector<float>(warm)};
            float* out[2]{samples[0].data(), samples[1].data()};
            check(!s.fillRenderPcm(cursor, out, warm, false, false).fault);
            check(samples[0][warm - 1] == programme(0, warm - 1 - delay * frames));
            s.renderStarted = true;
            backend.requestDrain();
            constexpr uint32_t prefix = frames - warm % frames;
            const auto weight = [fade](uint32_t n)
            {
                const double x = double(n) / double(fade - 1);
                return n < fade ? float(1.0 - x * x * (3.0 - 2.0 * x)) : 0.0f;
            };
            const auto expected = [&](uint32_t channel, uint32_t n)
            { return programme(channel, warm - delay * frames + n) * weight(n); };
            const auto first = s.fillRenderPcm(cursor, out, prefix, false, false);
            check(!first.fault && first.dspFrames == prefix && !s.stopCapture.load());
            bool correct = true;
            for (uint32_t c = 0; c < 2; ++c)
                for (uint32_t n = 0; n < prefix; ++n)
                    correct &= std::abs(samples[c][n] - expected(c, n)) < 2.0e-7f;
            if (failing) s.externalFault = E_FAIL;
            const auto tail = fade - prefix + frames;
            const auto last = s.fillRenderPcm(cursor, out, tail, false, false);
            check(last.fault && last.reason == (failing ? E_FAIL : S_OK) && s.stopCapture.load());
            check(last.dspFrames == (failing ? 0 : fade - prefix));
            for (uint32_t c = 0; c < 2; ++c)
                for (uint32_t n = 0; n < tail; ++n)
                {
                    const float target = failing ? expected(c, prefix - 1) * (1.0f - float(std::min(n + 1, 64u)) / 64.0f)
                        : expected(c, prefix + n);
                    correct &= std::abs(samples[c][n] - target) < 2.0e-7f;
                    if (target == 0) correct &= samples[c][n] == 0;
                }
            check(correct);
            const auto drained = s.fillRenderPcm(cursor, out, frames, true, false);
            check(!drained.fault && !drained.dspFrames
                && std::all_of(out[0], out[0] + frames, [](float value) { return value == 0; })
                && std::all_of(out[1], out[1] + frames, [](float value) { return value == 0; }));
        }
        // Actual SRC priming skips the pipe: the prior call identity is cleared.
        {
            WasapiBackend backend; auto& s = *backend.state;
            auto shared = std::make_unique<Shared>(); initialise(*shared, GetCurrentProcessId(), rate);
            check(s.pipeline.prepare(*shared,3,rate)); s.pipeline.enableIdentity(true);
            check(s.clock.prepare(rate,rate,8192,1024,false)); check(s.startupFade.prepare(rate));
            s.outputLineage.prepare(1,rate); s.outputLineage.setFormat(formats[0],false);
            State::RenderCursor cursor; std::array<std::array<float,256>,2> pcm{};
            float* out[2]{pcm[0].data(),pcm[1].data()};
            check(s.outputLineage.begin(frames));
            check(!s.fillRenderPcm(cursor,out,frames,false,false).fault);
            check(s.outputLineage.quantumCount == 1 && !s.outputLineage.quanta[0].identity.called
                && !s.outputLineage.quanta[0].identity.pipeline.inputPublished && !s.outputLineage.quanta[0].processed);
        }
        std::ostringstream report; report << "{\"checks\":" << checks << ",\"failures\":" << failures
            << ",\"hardwareStreamsStarted\":false,\"releaseResultIsSynthetic\":true}";
        std::ofstream output(std::filesystem::path(directory) / L"backend-results.json"); output << report.str();
        return failures || !output ? 1 : 0;
    }
};
int runOutputLineageNativeProbe(const std::wstring& directory) { return OutputLineageNativeProbe::run(directory); }
}
