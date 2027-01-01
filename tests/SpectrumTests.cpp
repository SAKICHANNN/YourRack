#include "ui/SpectrumEditor.h"
#include "ui/NativeEditorViewport.h"
#include "audio/PluginLibrary.h"
#include <algorithm>
#include <atomic>
#include <thread>
#include <cstring>
#include <limits>

namespace aura {
juce::var runSpectrumTests(const juce::File& directory) {
    directory.createDirectory(); juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const juce::String& name, bool pass) { auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", pass); cases.add(juce::var(row)); failed += !pass; };
    std::vector<float> l(SpectrumTap::capacityFrames + 1, .125f), r(l.size(), -.25f);
    std::array<float, SpectrumTap::maxReadFrames> readL{}, readR{};
    SpectrumTap tap; check("supported rate prepares passive tap", tap.prepare(48000));
    tap.process(l.data(), r.data(), 128); check("closed observation does not capture", tap.readObservation(readL.data(), readR.data(), readL.size()).frames == 0);
    check("only one observer owns capture", tap.beginObservation() && !tap.beginObservation());
    tap.process(l.data(), r.data(), 128); auto got = tap.readObservation(readL.data(), readR.data(), readL.size());
    check("first capture carries stereo samples and history boundary", got.frames == 128 && got.gap && got.sampleRate == 48000 && readL[0] == .125f && readR[127] == -.25f);
    tap.process(l.data(), r.data(), l.size()); got = tap.readObservation(readL.data(), readR.data(), readL.size());
    check("overflow discards queued stale window and reports gap", got.gap && got.frames == 0);
    l[0] = .375f; tap.process(l.data(), r.data(), 64); got = tap.readObservation(readL.data(), readR.data(), readL.size());
    check("fresh capture after overflow retains explicit gap", got.gap && got.frames == 64 && readL[0] == .375f);
    tap.process(l.data(), r.data(), 64); tap.endObservation(); check("reopen admitted", tap.beginObservation());
    got = tap.readObservation(readL.data(), readR.data(), readL.size()); check("reopen cannot replay pending old PCM", got.frames == 0 && got.gap);
    tap.process(l.data(), r.data(), 64); const auto oldGeneration = got.generation;
    tap.prepare(96000); got = tap.readObservation(readL.data(), readR.data(), readL.size());
    check("stopped lifecycle rate change rejects old stream", got.frames == 0 && got.gap && got.sampleRate == 96000 && got.generation != oldGeneration);
    tap.process(l.data(), r.data(), 64); got = tap.readObservation(readL.data(), readR.data(), readL.size());
    check("new-rate stream restarts contiguous capture", got.frames == 64 && got.gap && got.sampleRate == 96000);
    tap.release(); got = tap.readObservation(readL.data(), readR.data(), readL.size()); check("release invalidates display", got.frames == 0 && got.gap && got.sampleRate == 0); tap.endObservation();
    check("unsupported rate rejected", !tap.prepare(12345) && !tap.prepare(std::numeric_limits<double>::quiet_NaN()));
    // Real producer/consumer scheduling with overflow; pairing/order checked on
    // every returned segment. This is a stress check, not a race-detector proof.
    SpectrumTap concurrent; concurrent.prepare(384000); concurrent.beginObservation(); std::atomic<bool> done{false};
    std::thread producer([&] { std::array<float, 64> a{}, b{}; for (int block = 0; block < 25000; ++block) {
        for (int i = 0; i < 64; ++i) { a[std::size_t(i)] = float(block * 64 + i + 1); b[std::size_t(i)] = -a[std::size_t(i)]; }
        concurrent.process(a.data(), b.data(), a.size()); } done.store(true, std::memory_order_release); });
    bool consistent = true; std::size_t observed = 0; float previous = 0;
    do { const auto next = concurrent.readObservation(readL.data(), readR.data(), readL.size()); if (next.gap) previous = 0;
        for (std::size_t i = 0; i < next.frames; ++i) { consistent &= readR[i] == -readL[i] && (previous == 0 || readL[i] == previous + 1); previous = readL[i]; }
        observed += next.frames;
    } while (!done.load(std::memory_order_acquire));
    producer.join(); concurrent.endObservation(); check("concurrent stereo FIFO preserves pairing and contiguous segments", consistent && observed > 0);

    PluginLibrary library;
    for (int sampleRate : internalProcessingSampleRates) {
        auto slot = library.builtin("spectrum-analyzer"); auto* effect = dynamic_cast<SpectrumProcessor*>(slot->processor.get());
        check(juce::String(sampleRate) + " registered prepared zero-PDC instrument", effect != nullptr); if (!effect) continue;
        effect->prepareToPlay(sampleRate, 257); juce::AudioBuffer<float> audio(2, 257), original;
        for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 257; ++i) audio.setSample(ch, i, i % 2 ? float(i + ch) / 300 : -0.0f);
        audio.setSample(0, 3, std::numeric_limits<float>::quiet_NaN()); audio.setSample(1, 5, std::numeric_limits<float>::infinity()); original.makeCopyOf(audio);
        juce::MidiBuffer midi; midi.addEvent(juce::MidiMessage::noteOn(1, 60, uint8_t(80)), 1); juce::MidiBuffer originalMidi(midi);
        auto identical = [&] { const auto message = (*midi.begin()).getMessage(), originalMessage = (*originalMidi.begin()).getMessage(); return std::memcmp(audio.getReadPointer(0), original.getReadPointer(0), 257 * sizeof(float)) == 0 && std::memcmp(audio.getReadPointer(1), original.getReadPointer(1), 257 * sizeof(float)) == 0 && midi.getNumEvents() == originalMidi.getNumEvents() && message.getRawDataSize() == originalMessage.getRawDataSize() && std::memcmp(message.getRawData(), originalMessage.getRawData(), std::size_t(message.getRawDataSize())) == 0; };
        effect->processBlock(audio, midi); bool pass = identical(); effect->beginObservation();
        for (int i = 0; i < 600; ++i) effect->processBlock(audio, midi);
        pass &= identical(); effect->endObservation(); check(juce::String(sampleRate) + " closed open overflow PCM and MIDI unchanged", pass && effect->getLatencySamples() == 0 && effect->isPrepared());
    }
    SpectrumAnalysis analysis; std::array<float, SpectrumAnalysis::size> a{}, b{};
    for (int i = 0; i < SpectrumAnalysis::size; ++i) {
        a[std::size_t(i)] = float(.5 * std::sin(juce::MathConstants<double>::twoPi * 85 * i / SpectrumAnalysis::size));
        b[std::size_t(i)] = float(.125 * std::sin(juce::MathConstants<double>::twoPi * 173 * i / SpectrumAnalysis::size));
    }
    analysis.append(a.data(), b.data(), 2048); check("partial window cannot publish frequency data", !analysis.analyse());
    analysis.append(a.data() + 2048, b.data() + 2048, 2048);
    check("independent stereo bin-centred sine peak calibration", analysis.analyse() && std::abs(analysis.level(0, 85) + 6.0205999f) < .002f && std::abs(analysis.level(1, 173) + 18.0617997f) < .002f);
    analysis.clear(); a.fill(.25f); for (int i = 0; i < SpectrumAnalysis::size; ++i) b[std::size_t(i)] = i % 2 ? -.5f : .5f;
    analysis.append(a.data(), b.data(), a.size()); check("DC and Nyquist use one-sided endpoint scale", analysis.analyse() && std::abs(analysis.level(0, 0) + 12.0411998f) < .002f && std::abs(analysis.level(1, 2048) + 6.0205999f) < .002f);
    analysis.clear(); a.fill(0); b.fill(0); analysis.append(a.data(), b.data(), a.size()); check("digital silence is valid negative infinity", analysis.analyse() && std::isinf(analysis.level(0, 85)) && analysis.level(0, 85) < 0);
    a[100] = std::numeric_limits<float>::infinity(); check("nonfinite observation clears analysis history", !analysis.append(a.data(), b.data(), a.size()) && !analysis.ready());

    ProcessGraph graph; graph.protection = false; graph.master.slots.push_back(library.builtin("spectrum-analyzer"));
    juce::String error; auto saved = graph.session(&error); ProcessGraph restored;
    check("ordinary graph saved identity reload and zero PDC", error.isEmpty() && restored.loadSession(saved, library).isEmpty() && restored.prepare(48000, 256).isEmpty() && restored.pdcLatency == 0 && dynamic_cast<SpectrumProcessor*>(restored.master.slots[0]->processor.get())); restored.stop();
    auto bad = saved.clone(); bad["master"]["slots"][0].getDynamicObject()->setProperty("state", ""); ProcessGraph missing;
    const auto missingError = missing.loadSession(bad, library);
    check("missing state cannot silently restore measurement machine", (missingError.isNotEmpty() || (!missing.master.slots.empty() && !missing.master.slots[0]->processor && missing.master.slots[0]->error.contains("restore failed"))));
    const std::array<uint8_t, 8> invalidState{'S','P','A','2',0,0,0,0};
    bad["master"]["slots"][0].getDynamicObject()->setProperty("state", juce::MemoryBlock(invalidState.data(), invalidState.size()).toBase64Encoding());
    ProcessGraph invalid; const auto invalidError = invalid.loadSession(bad, library);
    check("valid encoded but unsupported state retained as missing machine", invalidError.isEmpty() && !invalid.master.slots.empty() && !invalid.master.slots[0]->processor && invalid.master.slots[0]->error.contains("restore failed") && invalid.session()["master"]["slots"][0]["state"] == bad["master"]["slots"][0]["state"]);
    SpectrumProcessor effect; effect.prepareToPlay(48000, 4096); std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditor());
    auto* native = dynamic_cast<SpectrumEditor*>(editor.get()); juce::MemoryBlock before, after; effect.getStateInformation(before);
    check("spectrum hides the destructive action while there is no reference", native
        && !native->clearReference.isVisible() && !native->clearReference.isEnabled() && native->remember.isVisible());
    check("native awaiting audio hardware screen", native && native->screenshot(directory.getChildFile("spectrum-waiting.png")).isEmpty());
    juce::AudioBuffer<float> audio(2, 4096); juce::MidiBuffer midi;
    for (int ch = 0; ch < 2; ++ch) for (int i = 0; i < 4096; ++i) audio.setSample(ch, i, float((ch ? .125 : .5) * std::sin(juce::MathConstants<double>::twoPi * (ch ? 173 : 85) * i / 4096)));
    effect.processBlock(audio, midi); check("native spectrum from actual processor PCM", native && native->screenshot(directory.getChildFile("spectrum-live.png")).isEmpty());
    // Refresh actual processor PCM without a PNG encode between freshness and
    // numeric assertions; slow screenshot storage must not determine liveness.
    effect.processBlock(audio, midi); if (native) native->refresh();
    const auto time = juce::Time::getCurrentTime();
    auto move = [&](double hz) {
        const auto plot = native->plotBounds();
        const auto rate = native->displayedRate();
        const double lower = std::max(20., rate / 4096.), upper = std::min(20000., rate * .49);
        const juce::Point<float> point(plot.getX() + float(std::log(hz / lower) / std::log(upper / lower)) * plot.getWidth(),
                                       plot.getCentreY());
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point, {}, 1, 0, 0, 0, 0, native, native, time, point, time, 0, false);
    };
    if (native) native->mouseMove(move(996.09375));
    const auto leftProbe = native ? native->probeReading() : std::nullopt;
    check("screen probe reads exact measured left bin not interpolated cursor Hz", leftProbe && leftProbe->bin == 85 && leftProbe->frequency == 996.09375 && std::abs(leftProbe->leftDb + 6.0205999f) < .002f);
    if (native) native->mouseMove(move(2030));
    const auto rightProbe = native ? native->probeReading() : std::nullopt;
    check("screen probe rounds to actual right bin and retains independent level", rightProbe && rightProbe->bin == 173 && rightProbe->frequency == 2027.34375 && std::abs(rightProbe->rightDb + 18.0617997f) < .002f);
    check("probe channel readings remain independent", leftProbe && rightProbe && leftProbe->rightDb < -100 && rightProbe->leftDb < -100);
    if (native) native->mouseMove(move(28.9));
    const auto lowProbe = native ? native->probeReading() : std::nullopt;
    check("low-frequency probe chooses nearest log-screen bin", lowProbe && lowProbe->bin == 3 && lowProbe->frequency == 35.15625);
    if (native) native->mouseExit(move(28.9));
    check("leaving the screen clears the probe", native && !native->probeReading());
    if (native) native->mouseMove(move(996.09375));
    check("native left-bin probe screen", native && native->screenshot(directory.getChildFile("spectrum-probe-left.png")).isEmpty());
    juce::Thread::sleep(270);
    check("unheld probe rejects an expired but uncleared window", native && native->valid && !native->probeReading());
    effect.processBlock(audio, midi); if (native) native->refresh();
    effect.releaseResources();
    check("release without hold immediately rejects old probe", native && !native->probeReading());
    effect.prepareToPlay(48000, 4096); effect.processBlock(audio, midi); if (native) native->refresh();
    if (native) for (auto* component : native->getChildren()) if (component->getComponentID() == "spectrum-hold") if (auto* button = dynamic_cast<juce::TextButton*>(component)) button->onClick();
    effect.prepareToPlay(96000, 4096); if (native) native->refresh();
    const auto changedRateProbe = native ? native->probeReading() : std::nullopt;
    check("held probe keeps old measurement clock across new processing rate", changedRateProbe && changedRateProbe->frequency == 996.09375);
    effect.releaseResources(); check("held spectrum remains explicitly frozen after source stops", native && native->screenshot(directory.getChildFile("spectrum-held.png")).isEmpty());
    check("holding a spectrum requests one display update and no recurring redraw at rest",
        native && native->refreshDisplay() && !native->refreshDisplay());
    if (native) native->mouseMove(move(996.09375));
    const auto heldProbe = native ? native->probeReading() : std::nullopt;
    check("frozen probe retains its captured clock after release", heldProbe && heldProbe->frequency == 996.09375 && std::abs(heldProbe->leftDb + 6.0205999f) < .002f);
    if (native) for (auto* component : native->getChildren()) if (component->getComponentID() == "spectrum-hold") if (auto* button = dynamic_cast<juce::TextButton*>(component)) button->onClick();
    check("native stopped instrument has no old trace", native && native->screenshot(directory.getChildFile("spectrum-stopped.png")).isEmpty());
    check("stopped probe cannot expose stale measurements", native && !native->probeReading());
    check("stopping clears the displayed trace and settles without recurring redraw",
        native && native->refreshDisplay() && !native->refreshDisplay());

    auto click = [&](const juce::String& id) {
        if (native) for (auto* component : native->getChildren())
            if (component->getComponentID() == id) if (auto* button = dynamic_cast<juce::TextButton*>(component)) {
                if (!button->isEnabled() || !button->onClick) return false;
                button->onClick(); return true;
            }
        return false;
    };
    check("stopped or incomplete measurement cannot become a reference", native && !native->canRememberReference()
        && !native->rememberReference() && !effect.spectrumReference());
    effect.prepareToPlay(48000, 4096); effect.processBlock(audio, midi); if (native) native->refresh();
    check("physical remember button captures the measured stereo bins", click("spectrum-remember-reference")
        && effect.spectrumReference() && effect.spectrumReference()->sampleRate == 48000
        && std::abs(effect.spectrumReference()->levels[0][85] + 6.0205999f) < .002f
        && std::abs(effect.spectrumReference()->levels[1][173] + 18.0617997f) < .002f);
    const float quieter = float(std::pow(10.0, -6.0 / 20));
    for (int i = 0; i < 4096; ++i) audio.setSample(0, i, audio.getSample(0, i) * quieter);
    juce::AudioBuffer<float> comparedOriginal; comparedOriginal.makeCopyOf(audio);
    midi.addEvent(juce::MidiMessage::noteOn(1, 60, uint8_t(80)), 17); const juce::MidiBuffer comparedMidi(midi);
    effect.processBlock(audio, midi); if (native) { native->refresh(); native->mouseMove(move(996.09375)); }
    const auto currentMessage = (*midi.begin()).getMessage(), savedMessage = (*comparedMidi.begin()).getMessage();
    check("reference-present processing keeps PCM bits MIDI and zero latency", std::memcmp(audio.getReadPointer(0), comparedOriginal.getReadPointer(0), 4096 * sizeof(float)) == 0
        && std::memcmp(audio.getReadPointer(1), comparedOriginal.getReadPointer(1), 4096 * sizeof(float)) == 0
        && midi.getNumEvents() == comparedMidi.getNumEvents() && currentMessage.getRawDataSize() == savedMessage.getRawDataSize()
        && std::memcmp(currentMessage.getRawData(), savedMessage.getRawData(), std::size_t(savedMessage.getRawDataSize())) == 0
        && effect.getLatencySamples() == 0);
    auto comparison = native ? native->probeReading() : std::nullopt;
    check("left reference delta measures the actual minus-six-dB PCM change", comparison && comparison->leftReferenceDb
        && comparison->leftDifferenceDb && std::abs(*comparison->leftDifferenceDb + 6.0f) < .002f
        && std::abs(*comparison->leftReferenceDb + 6.0205999f) < .002f);
    check("native reference overlay and probe screen", native
        && native->screenshot(directory.getChildFile("spectrum-reference.png")).isEmpty());
    if (native) {
        auto fit = [&](int width, int height) {
            if (!NativeEditorViewport::fitOwnedEditor(*native, {width, height}, 14)
                || native->getWidth() != width || native->getHeight() != height) return false;
            auto area = native->getLocalBounds();
            const auto glass = native->screenBounds();
            if (!area.contains(glass) || !glass.toFloat().contains(native->plotBounds())
                || native->plotBounds().getHeight() < 120.f) return false;
            int edge = 135;
            for (auto* key : {&native->clearReference, &native->remember, &native->hold, &native->range}) {
                if (!key->isVisible() || !key->getWantsKeyboardFocus() || key->getX() < edge
                    || key->getWidth() < 80 || key->getBottom() >= glass.getY() || !area.contains(key->getBounds())) return false;
                edge = key->getRight();
            }
            return true;
        };
        check("compact spectrum fits the scale and all four physical controls", fit(680, 330));
        effect.processBlock(audio, midi); native->refresh(); native->mouseMove(move(996.09375));
        auto reading = native->probeReading();
        check("compact frequency probe retains calibrated reference difference", reading && reading->bin == 85
            && reading->leftDifferenceDb && std::abs(*reading->leftDifferenceDb + 6.0f) < .002f);
        check("compact reference comparison renders", native->screenshot(directory.getChildFile("spectrum-compact.png")).isEmpty());
        check("wide spectrum grows in both dimensions", fit(3040, 676));
        effect.processBlock(audio, midi); native->refresh(); native->mouseMove(move(18000));
        reading = native->probeReading();
        juce::Image surface(juce::Image::RGB, 3040, 676, false);
        juce::Graphics g(surface);
        native->paint(g);
        const auto idx = native->binColumns[1536];
        const auto expected = native->plotBounds().getWidth() * float(std::log(900.) / std::log(1000.));
        check("18 kHz peak and probe stay aligned beyond 2048 pixels", reading && reading->bin == 1536
            && idx >= 0 && idx < native->plotColumnCount && expected > 2048
            && std::abs(float(native->columnX[std::size_t(idx)]) - expected) <= .51f
            && native->currentTraces[0].getBounds().getRight() > native->plotBounds().getRight() - 2.f);
        check("reference survives resizing back to the natural face", fit(880, 480) && effect.spectrumReference());
        effect.processBlock(audio, midi); native->refresh(); native->mouseMove(move(996.09375));
        juce::Image scaled(juce::Image::RGB, 1100, 600, false);
        juce::Graphics dpi(scaled);
        dpi.addTransform(juce::AffineTransform::scale(1.25f));
        native->paint(dpi);
        check("fractional DPI reuses a single device-sized face and grid",
              native->panel.cachedImage().getBounds() == scaled.getBounds());
    }
    std::array<double, 32> referencePaintMs{};
    if (native) {
        juce::Image pixels(juce::Image::RGB, native->getWidth(), native->getHeight(), false);
        for (auto& elapsed : referencePaintMs) {
            effect.processBlock(audio, midi);
            native->refresh();
            juce::Graphics g(pixels);
            const double started = juce::Time::getMillisecondCounterHiRes();
            native->paint(g);
            elapsed = juce::Time::getMillisecondCounterHiRes() - started;
        }
        std::sort(referencePaintMs.begin(), referencePaintMs.end());
    }
    effect.processBlock(audio, midi); if (native) native->refresh();
    if (native) native->mouseMove(move(2027.34375));
    comparison = native ? native->probeReading() : std::nullopt;
    check("unchanged right tone retains its independent zero-dB difference", comparison && comparison->rightReferenceDb
        && comparison->rightDifferenceDb && std::abs(*comparison->rightDifferenceDb) < .002f);
    effect.prepareToPlay(48000, 4096); // Same clock is still a different lifecycle.
    comparison = native ? native->probeReading() : std::nullopt;
    check("same-rate reprepare immediately rejects old live delta and capture", native && !native->canRememberReference()
        && (!comparison || (!comparison->leftDifferenceDb && !comparison->rightDifferenceDb)));
    effect.processBlock(audio, midi); if (native) native->refresh();
    check("hold retains historical levels but cannot claim a live difference", click("spectrum-hold")
        && native->probeReading() && native->probeReading()->rightReferenceDb
        && !native->probeReading()->leftDifferenceDb && !native->probeReading()->rightDifferenceDb);
    effect.releaseResources();
    check("released held data cannot claim a current difference", native && native->probeReading()
        && !native->probeReading()->leftDifferenceDb && !native->probeReading()->rightDifferenceDb);
    editor.reset(); native = nullptr;
    const bool observerReleased = effect.beginObservation(); if (observerReleased) effect.endObservation();
    editor.reset(effect.createEditor()); native = dynamic_cast<SpectrumEditor*>(editor.get());
    effect.prepareToPlay(48000, 4096); effect.processBlock(audio, midi);
    if (native) { native->refresh(); native->mouseMove(move(996.09375)); }
    comparison = native ? native->probeReading() : std::nullopt;
    check("closing releases observation and reopening the same instance retains reference", observerReleased && comparison
        && comparison->leftDifferenceDb && std::abs(*comparison->leftDifferenceDb + 6.0f) < .002f);
    effect.prepareToPlay(96000, 4096); effect.processBlock(audio, midi);
    if (native) { native->refresh(); native->mouseMove(move(996.09375)); }
    comparison = native ? native->probeReading() : std::nullopt;
    check("different-rate current data cannot compare mismatched frequency bins", comparison && effect.spectrumReference()
        && effect.spectrumReference()->sampleRate == 48000 && !comparison->leftReferenceDb && !comparison->rightReferenceDb
        && !comparison->leftDifferenceDb && !comparison->rightDifferenceDb);
    effect.prepareToPlay(48000, 4096); audio.clear(); effect.processBlock(audio, midi);
    if (native) native->refresh();
    comparison = native ? native->probeReading() : std::nullopt;
    check("digital silence cannot replace a reference or manufacture a finite delta", native && native->valid
        && !native->canRememberReference() && !native->rememberReference() && effect.spectrumReference()
        && std::abs(effect.spectrumReference()->levels[0][85] + 6.0205999f) < .002f
        && comparison && !comparison->leftDifferenceDb && !comparison->rightDifferenceDb);
    if (native) native->refreshDisplay();
    effect.processBlock(audio, midi);
    check("another valid silent window needs no redraw while the live status stays current",
        native && !native->refreshDisplay() && native->currentMeasurementIsLive());
    audio.setSample(0, SpectrumAnalysis::size / 2, .25f); effect.processBlock(audio, midi);
    check("incoming signal wakes a settled trace", native && native->refreshDisplay() && native->analysis.hasSignal());
    audio.clear(); effect.processBlock(audio, midi);
    check("silence after nonzero PCM redraws the previous signal away", native && native->refreshDisplay() && !native->analysis.hasSignal());
    bool invalidReferencesRejected = false;
    if (effect.spectrumReference()) {
        auto invalidReference = *effect.spectrumReference(); invalidReference.levels[0][85] = std::numeric_limits<float>::quiet_NaN();
        const bool nanRejected = !effect.rememberSpectrumReference(invalidReference);
        invalidReference.levels[0][85] = std::numeric_limits<float>::infinity();
        const bool infinityRejected = !effect.rememberSpectrumReference(invalidReference);
        invalidReference = *effect.spectrumReference(); invalidReference.sampleRate = 12345;
        invalidReferencesRejected = nanRejected && infinityRejected && !effect.rememberSpectrumReference(invalidReference);
    }
    check("invalid reference values or clocks cannot overwrite the previous reference", invalidReferencesRejected);
    effect.getStateInformation(after); check("display hold and analysis do not alter saved machine identity", before == after && before.getSize() == 8);
    SpectrumProcessor reloaded; reloaded.setStateInformation(after.getData(), int(after.getSize()));
    check("SPA1 stays exact and does not reload a transient reference", before == after && after.getSize() == 8
        && std::memcmp(after.getData(), "SPA1\0\0\0\0", 8) == 0 && reloaded.stateWasAccepted() && !reloaded.spectrumReference());
    check("physical clear button removes only the transient reference", click("spectrum-clear-reference")
        && !effect.spectrumReference() && native && !native->clearReference.isVisible()
        && native->probeReading() && !native->probeReading()->leftReferenceDb);
    auto* result = new juce::DynamicObject(); result->setProperty("count", cases.size()); result->setProperty("failed", failed); result->setProperty("emptyStateError", missingError); result->setProperty("audioStreamsStarted", false); result->setProperty("cases", juce::var(cases));
    if (native) {
        result->setProperty("referencePaintMedianMs", (referencePaintMs[15] + referencePaintMs[16]) / 2);
        result->setProperty("referencePaintP95Ms", referencePaintMs[30]);
    }
    return juce::var(result);
}
}
