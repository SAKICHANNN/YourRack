#include "measurement/SavedRackLoopbackProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/ChannelAlignmentProcessor.h"
#include "session/SessionSchema.h"
#include <juce_cryptography/juce_cryptography.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace aura
{
namespace
{
using StereoBlock = std::array<std::array<float, 512>, 2>;
struct SnapshotFixture
{
    // The test alone owns this fresh temporary file. No user session is read
    // or replaced; production factory code never writes a snapshot.
    juce::TemporaryFile file{ ".aura" };
    std::string bytes, sha;
    bool ready = false;
    explicit SnapshotFixture(const juce::var& document)
        : SnapshotFixture(juce::JSON::toString(document, true).toStdString()) {}
    explicit SnapshotFixture(std::string text) : bytes(std::move(text))
    {
        sha = juce::SHA256(bytes.data(), bytes.size()).toHexString().toStdString();
        ready = file.getFile().replaceWithData(bytes.data(), bytes.size());
    }
    std::unique_ptr<measurement::LoopbackProcessor> open(std::string& error, const std::string* overrideHash = nullptr,
        measurement::DigitalLoopback::Timing timing = {48000, 512}) const
    {
        if (!ready) { error = "Fixture write failed."; return {}; }
        return measurement::makeSavedRackLoopbackProcessor(
            std::filesystem::path(file.getFile().getFullPathName().toWideCharPointer()), overrideHash ? *overrideHash : sha, timing, error);
    }
    bool unchanged() const
    {
        juce::MemoryBlock retained;
        return file.getFile().loadFileAsData(retained) && retained.getSize() == bytes.size()
            && juce::SHA256(retained.getData(), retained.getSize()).toHexString().toStdString() == sha;
    }
};
bool process(measurement::LoopbackProcessor& processor, StereoBlock& block)
{ float* channels[]{block[0].data(), block[1].data()}; return processor.process(channels, 512); }
bool silent(const StereoBlock& block)
{
    for (const auto& channel : block) for (const auto sample : channel) if (sample != 0.0f) return false;
    return true;
}
juce::var document(ProcessGraph& graph, juce::String& error)
{ return graph.session(&error); }
}

// Exported for the app's existing owner-side native checks. No driver, audio
// endpoint, default role or editor is opened by this bounded fixture suite.
juce::var runSavedRackLoopbackTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool passed)
    {
        auto* item = new juce::DynamicObject;
        item->setProperty("name", name); item->setProperty("passed", passed);
        cases.add(juce::var(item)); failed += passed ? 0 : 1;
    };
    PluginLibrary library; juce::String captureError; std::string error;

    ProcessGraph alignment;
    alignment.protection = false;
    alignment.master.gainDb = -6;
    alignment.sourceGainDb = -3;
    auto slot = library.builtin("channel-alignment");
    auto* effect = slot ? dynamic_cast<ChannelAlignmentProcessor*>(slot->processor.get()) : nullptr;
    const bool settings = effect && effect->setParameterPlain("leftDelayMs", 14.604f)
        && effect->setParameterPlain("rightDelayMs", 3.271f)
        && alignment.setOutputGuardMode(ProcessGraph::OutputGuardMode::lookahead).isEmpty();
    if (slot) alignment.lanes[0]->slots.push_back(std::move(slot));
    auto alignedDocument = document(alignment, captureError);
    check("fixed alignment/MASTER/source-trim/guard fixture serializes", settings && captureError.isEmpty() && alignedDocument.isObject());
    if (alignedDocument.isObject())
    {
        // A valid historical hint must not construct providers at that clock.
        alignedDocument["audio"].getDynamicObject()->setProperty("rate", 192000);
        alignedDocument["audio"].getDynamicObject()->setProperty("block", 1024);
        SnapshotFixture fixture(alignedDocument); auto processor = fixture.open(error);
        check("factory loads fixed saved settings with actual 48k/256 clock", processor && error.empty()
            && processor->latencyFrames() == 144 && processor->oversamplingFactor() == 1);
        if (processor)
        {
            const auto metadata = juce::JSON::parse(juce::String(processor->metadataJson()));
            check("metadata binds original bytes/hash and prepared geometry", metadata["snapshotSha256"].toString() == juce::String(fixture.sha)
                && juce::int64(metadata["snapshotBytes"]) == juce::int64(fixture.bytes.size())
                && int(metadata["preparedSampleRate"]) == 48000 && int(metadata["preparedBlockFrames"]) == 256
                && int(metadata["nativeBlockFrames"]) == 512 && int(metadata["preparedLatencyFrames"]) == 144);
            std::array<std::vector<float>, 2> rendered;
            bool accepted = true;
            for (int b = 0; b < 4; ++b)
            {
                StereoBlock block{};
                if (!b) { block[0][17] = .001f; block[1][17] = -.001f; }
                accepted &= process(*processor, block);
                for (size_t channel = 0; channel < 2; ++channel)
                    rendered[channel].insert(rendered[channel].end(), block[channel].begin(), block[channel].end());
            }
            // The deliberate per-channel tap is not compensated by PDC. The
            // final guard contributes its common 144-frame delay even OFF.
            const std::array<size_t, 2> positions{17 + 701 + 144, 17 + 157 + 144};
            const double expected = .001 * std::pow(10.0, -9.0 / 20.0);
            bool exactPosition = accepted;
            for (size_t channel = 0; channel < 2; ++channel)
                for (size_t n = 0; n < rendered[channel].size(); ++n)
                {
                    const double wanted = n == positions[channel] ? (channel ? -expected : expected) : 0.0;
                    exactPosition &= std::abs(double(rendered[channel][n]) - wanted) <= 3e-10;
                }
            check("two 256 quanta retain non-block-aligned saved stereo taps and gain", exactPosition && processor->failure().empty());
        }
        processor.reset();
        check("factory and processing never rewrite the saved snapshot", fixture.unchanged());

        auto unknown = alignedDocument.clone();
        auto unknownSlot = unknown["lanes"][0]["slots"][0];
        unknownSlot.getDynamicObject()->setProperty("builtin", "yourrack-unavailable-fixture");
        unknownSlot["identity"].getDynamicObject()->setProperty("value", "yourrack-unavailable-fixture");
        SnapshotFixture missing(unknown);
        check("missing builtin cannot silently become a bypass", !missing.open(error) && !error.empty());

        auto rejected = alignedDocument.clone();
        const std::array<std::byte, 7> invalidState{};
        juce::MemoryBlock badState(invalidState.data(), invalidState.size());
        rejected["lanes"][0]["slots"][0].getDynamicObject()->setProperty("state", badState.toBase64Encoding());
        SnapshotFixture stateFailure(rejected);
        check("valid container with rejected builtin state cannot qualify", !stateFailure.open(error) && !error.empty());
    }

    ProcessGraph oversampled; oversampled.protection = false;
    const bool selectedOs = oversampled.setOversamplingFactor(2).isEmpty();
    auto oversampledDocument = document(oversampled, captureError);
    check("oversampled fixture preserves its declared processing feature", selectedOs && captureError.isEmpty() && oversampledDocument.isObject());
    if (oversampledDocument.isObject())
    {
        // 384k historical * 2 would be unsupported if it reached loadSession;
        // production first validates the hint, then uses actual 48k instead.
        oversampledDocument["audio"].getDynamicObject()->setProperty("rate", 384000);
        SnapshotFixture fixture(oversampledDocument); auto processor = fixture.open(error);
        bool healthy = bool(processor), nonzero = false;
        const auto declaredLatency = processor ? processor->latencyFrames() : 0;
        for (int b = 0; processor && b < 8; ++b)
        {
            StereoBlock block{};
            if (!b) { block[0][31] = .00025f; block[1][31] = -.000125f; }
            healthy &= process(*processor, block);
            for (const auto& channel : block) for (const auto sample : channel)
            { healthy &= std::isfinite(sample) && std::abs(sample) <= .01f; nonzero |= sample != 0.0f; }
        }
        check("saved full-chain oversampling remains active at immutable actual geometry", processor && healthy && nonzero
            && declaredLatency > 0 && processor->latencyFrames() == declaredLatency && processor->oversamplingFactor() == 2
            && processor->failure().empty());
    }

    ProcessGraph plain; plain.protection = false;
    const auto plainDocument = document(plain, captureError);
    check("plain safety fixture serializes", captureError.isEmpty() && plainDocument.isObject());
    if (plainDocument.isObject())
    {
        SnapshotFixture fixture(plainDocument);
        const std::string wrongHash(64, '0');
        check("snapshot SHA mismatch rejects before graph use", !fixture.open(error, &wrongHash) && error.find("SHA-256") != std::string::npos);
        const std::string invalidHash = "not-a-hash";
        check("malformed hash is not treated as optional", !fixture.open(error, &invalidHash) && !error.empty());

        auto unsafe = fixture.open(error); StereoBlock block{};
        for (auto& channel : block)
        { channel.fill(.001f); std::fill(channel.begin() + 256, channel.end(), .02f); }
        check("unsafe second quantum cannot publish the valid first half", unsafe && !process(*unsafe, block)
            && silent(block) && unsafe->failure().find("0.01") != std::string::npos);
        for (auto& channel : block) channel.fill(.001f);
        check("a safety failure stays latched without retry or gain fallback", unsafe && !process(*unsafe, block) && silent(block));

        auto nonfinite = fixture.open(error); block = {};
        block[1][300] = std::numeric_limits<float>::quiet_NaN();
        check("nonfinite second-half input cannot publish either quantum", nonfinite && !process(*nonfinite, block)
            && silent(block) && !nonfinite->failure().empty());

        auto wrongGeometry = fixture.open(error); for (auto& channel : block) channel.fill(.001f);
        float* channels[]{block[0].data(), block[1].data()};
        const bool rejected = wrongGeometry && !wrongGeometry->process(channels, 511);
        bool boundedSilence = rejected;
        for (const auto& channel : block)
        {
            boundedSilence &= channel[511] == .001f;
            for (size_t n = 0; n < 511; ++n) boundedSilence &= channel[n] == 0;
        }
        check("wrong geometry fails without touching an undeclared extra frame", boundedSilence);

        auto wide = fixture.open(error, nullptr, {96000, 768});
        std::array<std::array<float, 768>, 2> wideBlock{};
        float* wideChannels[]{wideBlock[0].data(), wideBlock[1].data()};
        wideBlock[0].back() = .001f;
        wideBlock[1].back() = -.001f;
        const bool widePassed = wide && wide->process(wideChannels, 768)
            && wideBlock[0].back() == .001f && wideBlock[1].back() == -.001f;
        const auto wideMeta = wide ? juce::JSON::parse(juce::String(wide->metadataJson())) : juce::var();
        check("96 kHz saved rack processes all three 256-frame quanta", widePassed
            && int(wideMeta["preparedSampleRate"]) == 96000 && int(wideMeta["nativeBlockFrames"]) == 768);
        wideBlock[0].front() = .001f;
        wideBlock[0].back() = .02f;
        check("failure in the third quantum silences all 768 frames", wide && !wide->process(wideChannels, 768)
            && std::all_of(wideBlock[0].begin(), wideBlock[0].end(), [](float x) { return x == 0; })
            && std::all_of(wideBlock[1].begin(), wideBlock[1].end(), [](float x) { return x == 0; }));

        auto invalidHistorical = plainDocument.clone();
        invalidHistorical["audio"].getDynamicObject()->setProperty("rate", 0);
        SnapshotFixture invalidClock(invalidHistorical);
        check("invalid historical clock is rejected before override", !invalidClock.open(error) && error.find("historical") != std::string::npos);
        invalidHistorical = plainDocument.clone(); invalidHistorical.getDynamicObject()->setProperty("audio", "not-an-object");
        SnapshotFixture invalidAudio(invalidHistorical);
        check("malformed historical audio object cannot be repaired by override", !invalidAudio.open(error) && !error.empty());
    }

    ProcessGraph excluded; excluded.protection = false;
    auto unavailable = std::make_unique<Slot>();
    unavailable->description.name = "Deliberately unavailable fixture";
    unavailable->description.pluginFormatName = "VST3";
    unavailable->description.fileOrIdentifier = "/YourRack-unavailable-fixture.vst3";
    unavailable->description.uniqueId = 73;
    unavailable->identity = session::identity("VST3", "legacy-juce32", "73");
    unavailable->locator = session::locator("macos", unavailable->description.fileOrIdentifier, "");
    unavailable->offlineExcluded = true;
    excluded.lanes[0]->slots.push_back(std::move(unavailable));
    const auto excludedDocument = document(excluded, captureError);
    check("intentional external exclusion fixture serializes without loading provider", captureError.isEmpty() && excludedDocument.isObject());
    if (excludedDocument.isObject())
    {
        SnapshotFixture fixture(excludedDocument); auto processor = fixture.open(error); StereoBlock block{};
        block[0][29] = .001f; block[1][29] = -.0005f;
        const bool accepted = processor && process(*processor, block);
        const auto metadata = processor ? juce::JSON::parse(juce::String(processor->metadataJson())) : juce::var();
        check("explicit saved exclusion is retained rather than instantiated or rejected", accepted
            && block[0][29] == .001f && block[1][29] == -.0005f
            && int(metadata["intentionallyExcludedMachines"]) == 1 && int(metadata["loadedProcessors"]) == 0);
    }
    SnapshotFixture malformed(std::string("{ broken JSON"));
    check("well-hashed malformed JSON is still rejected", !malformed.open(error) && !error.empty());
    SnapshotFixture empty(std::string{});
    check("empty snapshot is rejected despite its matching SHA", !empty.open(error) && !error.empty());

    auto* result = new juce::DynamicObject;
    result->setProperty("cases", cases); result->setProperty("failed", failed);
    result->setProperty("audioStreamsStarted", false);
    // Explicit test artifact used by the separate, chartered hardware run;
    // it is not an automatic device test or a user's current unsaved session.
    result->setProperty("measurementFixtureSession", alignedDocument);
    return juce::var(result);
}
}
