#include "audio/IntuitiveProcessor.h"
#include "audio/ParametricEqProcessor.h"
#include "audio/PluginLibrary.h"
#include "ui/IntuitiveEditor.h"
#include "ui/ListeningControlSearch.h"
#include "NativeEditorClick.h"
#include <algorithm>
#include <cmath>
#include <memory>

namespace aura
{
juce::var runIntuitiveComparisonTests(const juce::File& directory)
{
    const auto u = [](const char* text) { return juce::String::fromUTF8(text); };
    juce::Array<juce::var> cases; int failed = 0;
    const auto check = [&](const juce::String& name, bool ok)
    {
        auto* item = new juce::DynamicObject(); item->setProperty("name", name);
        item->setProperty("passed", ok); cases.add(juce::var(item)); failed += !ok;
    };
    const auto apply = [](IntuitiveProcessor& p, const IntuitiveProcessor::Settings& s)
    {
        const auto& descriptors = IntuitiveKernel::descriptors(); bool ok = true;
        for (size_t n = 0; n < s.size(); ++n) ok &= p.setParameterPlain(descriptors[n].id, s[n]);
        return ok;
    };
    IntuitiveProcessor::Settings first{}, second{};
    for (size_t n = 0; n < first.size(); ++n)
    { first[n] = float(int(n % 13) - 6) * .037f; second[n] = float(int(n % 11) - 5) * .029f; }
    first = IntuitiveKernel::canonical(first); second = IntuitiveKernel::canonical(second);
    auto owner = std::make_unique<IntuitiveProcessor>(); auto& effect = *owner;
    check("set distinct targets across all six pages", apply(effect, first) && effect.settings() == first);
    check("first A selection starts from existing actual settings", effect.voicingComparisonSelection() == 0 && effect.settings() == first);
    check("initial B copies A without resetting any target", effect.selectVoicingComparison(1) && effect.settings() == first);
    apply(effect, second);
    check("A recalls every target and remembers edited B", effect.selectVoicingComparison(0) && effect.settings() == first);
    check("B recalls all48 including hidden pages", effect.selectVoicingComparison(1) && effect.settings() == second);
    auto edited = second; edited.back() = .731f; apply(effect, edited);
    check("same-bank click preserves newest external parameter edits", effect.selectVoicingComparison(1) && effect.settings() == edited);
    check("invalid bank rejects without modifying targets or selection", !effect.selectVoicingComparison(-1)
        && !effect.selectVoicingComparison(2) && effect.voicingComparisonSelection() == 1 && effect.settings() == edited);
    check("invalid request preserves inactive A", effect.selectVoicingComparison(0) && effect.settings() == first);
    effect.copyVoicingComparison();
    check("copy overwrites other memory without switching or changing sound", effect.voicingComparisonSelection() == 0
        && effect.settings() == first && effect.selectVoicingComparison(1) && effect.settings() == first);
    apply(effect, second); effect.selectVoicingComparison(0);
    check("editing copied B does not alias A", effect.settings() == first);
    effect.selectVoicingComparison(1); effect.copyVoicingComparison();
    check("reverse copy also leaves current B selected", effect.voicingComparisonSelection() == 1 && effect.settings() == second);
    check("reverse copy replaces all of A", effect.selectVoicingComparison(0) && effect.settings() == second);
    apply(effect, first); effect.selectVoicingComparison(1);

    juce::MemoryBlock bytes; effect.getStateInformation(bytes);
    std::array<std::uint8_t, IntuitiveKernel::stateSize> expected{}; IntuitiveKernel::encodeState(second, expected);
    check("meaningful A/B memory saves as a full machine state", effect.stateSaveSucceeded() && bytes.getSize() == 400);
    for (int damage = 0; bytes.getSize() == 400 && damage < 7; ++damage)
    {
        auto corrupt = bytes; auto* raw = static_cast<std::uint8_t*>(corrupt.getData());
        if (damage == 0) { raw[12] = 0; raw[13] = 0; raw[14] = 0xc0; raw[15] = 0x7f; } // Inactive A NaN.
        if (damage == 1) raw[4] = 2;
        if (damage == 2) raw[5] = 1;
        if (damage == 3) raw[0] = 'E';
        if (damage == 4) corrupt.setSize(corrupt.getSize() - 1);
        if (damage == 5) corrupt.append("x", 1);
        if (damage == 6) raw[8 + 196] = '?'; // Selected B legacy payload magic.
        effect.setStateInformation(corrupt.getData(), int(corrupt.getSize()));
        const bool refused = !effect.stateWasAccepted(); juce::MemoryBlock retained; effect.getStateInformation(retained);
        check("invalid comparison state atomically preserves targets selection and inactive bank / " + juce::String(damage),
            refused && retained == bytes && effect.voicingComparisonSelection() == 1 && effect.settings() == second);
    }
    effect.setStateInformation(bytes.getData(), int(bytes.getSize()));
    check("full state restores selected B and current targets", effect.stateWasAccepted()
        && effect.voicingComparisonSelection() == 1 && effect.settings() == second);
    check("full state recalls saved inactive A", effect.selectVoicingComparison(0) && effect.settings() == first);
    check("full state recalls independent B again", effect.selectVoicingComparison(1) && effect.settings() == second);
    {
        auto current = std::make_unique<IntuitiveProcessor>();
        current->setStateInformation(bytes.getData(), int(bytes.getSize())); apply(*current, edited);
        juce::MemoryBlock latest; current->getStateInformation(latest);
        auto reopened = std::make_unique<IntuitiveProcessor>(); reopened->setStateInformation(latest.getData(), int(latest.getSize()));
        check("save captures latest selected-bank edits without requiring another A/B click", reopened->stateWasAccepted()
            && reopened->voicingComparisonSelection() == 1 && reopened->settings() == edited
            && reopened->selectVoicingComparison(0) && reopened->settings() == first);
        auto same = std::make_unique<IntuitiveProcessor>(); apply(*same, first); same->selectVoicingComparison(1);
        same->getStateInformation(latest); reopened->setStateInformation(latest.getData(), int(latest.getSize()));
        check("same-valued B preserves selected letter across state load", reopened->stateWasAccepted()
            && reopened->voicingComparisonSelection() == 1 && reopened->settings() == first);
        auto legacy = std::make_unique<IntuitiveProcessor>(); apply(*legacy, second); legacy->getStateInformation(latest);
        check("untouched machine keeps exact legacy current-target bytes", latest.getSize() == expected.size()
            && std::equal(expected.begin(), expected.end(), static_cast<const std::uint8_t*>(latest.getData())));
    }
    effect.setStateInformation(expected.data(), int(expected.size()));
    check("legacy state starts A at actual loaded targets", effect.stateWasAccepted() && effect.voicingComparisonSelection() == 0 && effect.settings() == second);
    check("legacy state starts B at same loaded targets", effect.selectVoicingComparison(1) && effect.settings() == second);
    auto separate = std::make_unique<IntuitiveProcessor>();
    check("comparison memory is isolated per machine", separate->voicingComparisonSelection() == 0 && separate->settings() == IntuitiveProcessor::Settings{});
    {
        auto undoOwner = std::make_unique<IntuitiveProcessor>();
        undoOwner->setStateInformation(bytes.getData(), int(bytes.getSize()));
        const auto overwritten = undoOwner->copyVoicingComparison();
        check("B to A copy records undo only when it overwrites a different tuning", overwritten
            && undoOwner->canUndoVoicingCopy(*overwritten) && !undoOwner->copyVoicingComparison()
            && !separate->undoVoicingCopy(*overwritten) && undoOwner->voicingComparisonSelection() == 1
            && undoOwner->settings() == second);
        juce::MemoryBlock undone;
        const bool restored = overwritten && undoOwner->undoVoicingCopy(*overwritten);
        undoOwner->getStateInformation(undone);
        check("copy undo restores the exact full machine state without selecting the other tuning", restored
            && !undoOwner->undoVoicingCopy(*overwritten) && undone == bytes && undoOwner->settings() == second);
        const auto superseded = undoOwner->copyVoicingComparison();
        undoOwner->setStateInformation(bytes.getData(), int(bytes.getSize()));
        check("loading another comparison makes the previous copy undo stale", superseded
            && !undoOwner->undoVoicingCopy(*superseded) && undoOwner->selectVoicingComparison(0) && undoOwner->settings() == first);
        const auto auditioned = undoOwner->copyVoicingComparison();
        check("switching to the copied tuning clears the previous copy undo", auditioned
            && undoOwner->selectVoicingComparison(1) && !undoOwner->undoVoicingCopy(*auditioned)
            && undoOwner->settings() == first);
    }

    apply(effect, first); effect.selectVoicingComparison(0); apply(effect, second); effect.selectVoicingComparison(1);
    effect.prepareToPlay(48000, 256); const int latency = effect.getLatencySamples(); effect.reset();
    check("prepare/reset keep selected comparison and targets", effect.isPrepared() && effect.voicingComparisonSelection() == 1 && effect.settings() == first);
    effect.selectVoicingComparison(0);
    check("prepare/reset preserve other comparison without rebuilding", effect.isPrepared() && effect.settings() == second && effect.getLatencySamples() == latency);

    {
        auto switched = std::make_unique<IntuitiveProcessor>(), manual = std::make_unique<IntuitiveProcessor>();
        apply(*switched, first); switched->voicingComparisonSelection(); switched->selectVoicingComparison(1); apply(*switched, second); switched->selectVoicingComparison(0);
        apply(*manual, first); switched->prepareToPlay(48000, 256); manual->prepareToPlay(48000, 256);
        juce::MidiBuffer midi; double worst = 0; bool healthy = switched->isPrepared() && manual->isPrepared();
        std::optional<IntuitiveProcessor::VoicingCopyUndo> copyUndo;
        for (int block = 0; block < 100; ++block)
        {
            if (block == 20 || block == 70) { switched->selectVoicingComparison(1); apply(*manual, second); }
            if (block == 50) { switched->selectVoicingComparison(0); apply(*manual, first); }
            if (block == 30) { copyUndo = switched->copyVoicingComparison(); healthy &= copyUndo.has_value(); }
            if (block == 40) healthy &= copyUndo && switched->undoVoicingCopy(*copyUndo);
            juce::AudioBuffer<float> x(2, 256), y(2, 256);
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
                x.setSample(c, n, float(.013 * std::sin((c ? .071 : .119) * (block * 256 + n))));
            y.makeCopyOf(x); switched->processBlock(x, midi); manual->processBlock(y, midi);
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
            {
                healthy &= std::isfinite(x.getSample(c,n)) && std::isfinite(y.getSample(c,n));
                worst = std::max(worst, std::abs(double(x.getSample(c,n)) - y.getSample(c,n)));
            }
            healthy &= !switched->processingFailed() && switched->getLatencySamples() == latency;
        }
        check("A/B switches, copy and undo match manual target PCM without reset or PDC change", healthy && worst < 2e-6);
    }

    // Run a block from the 24th parameter notification. This forces a read
    // in the middle of the owner write without relying on thread timing.
    struct MidRecall final : juce::AudioProcessorParameter::Listener
    {
        std::function<void()> render;
        void parameterValueChanged(int, float) override { render(); }
        void parameterGestureChanged(int, bool) override {}
    };
    auto* overlap = new juce::DynamicObject();
    const juce::var overlapReport(overlap);
    const auto exerciseRecall = [&](const char* name, const auto& recall, const IntuitiveProcessor::Settings& after)
    {
        auto target = std::make_unique<IntuitiveProcessor>(), reference = std::make_unique<IntuitiveProcessor>();
        apply(*target, first); apply(*reference, first);
        target->selectVoicingComparison(1); apply(*target, second); target->selectVoicingComparison(0);
        target->prepareToPlay(48000, 256); reference->prepareToPlay(48000, 256);
        juce::MidiBuffer midi;
        juce::AudioBuffer<float> x(2, 256), y(2, 256);
        int block = 0, during = 0;
        double peak = 0;
        bool healthy = target->isPrepared() && reference->isPrepared();
        const auto compareBlock = [&]
        {
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
                x.setSample(c, n, float(.16 * std::sin((c ? .071 : .119) * (block * 256 + n))));
            ++block;
            y.makeCopyOf(x); target->processBlock(x, midi); reference->processBlock(y, midi);
            double error = 0;
            for (int c = 0; c < 2; ++c) for (int n = 0; n < 256; ++n)
            {
                healthy &= std::isfinite(x.getSample(c,n)) && std::isfinite(y.getSample(c,n));
                peak = std::max(peak, std::abs(double(y.getSample(c,n))));
                error = std::max(error, std::abs(double(x.getSample(c,n)) - y.getSample(c,n)));
            }
            return error;
        };
        for (int n = 0; n < 8; ++n) healthy &= compareBlock() == 0;
        MidRecall hook;
        double midError = 0, tailError = 0;
        hook.render = [&] { ++during; midError = compareBlock(); };
        auto* middle = target->getParameters()[23];
        middle->addListener(&hook);
        const bool changed = recall(*target);
        middle->removeListener(&hook);
        apply(*reference, after);
        for (int n = 0; n < 20; ++n) tailError = std::max(tailError, compareBlock());
        auto* row = new juce::DynamicObject();
        row->setProperty("reads", during); row->setProperty("midBlockMaxAbs", midError);
        row->setProperty("followingMaxAbs", tailError); row->setProperty("referencePeak", peak);
        overlap->setProperty(juce::Identifier(name), juce::var(row));
        check(juce::String(name) + " retains the prior DSP state during publication and the full new target on the next block",
            healthy && changed && during == 1 && target->settings() == after && !target->processingFailed()
            && !reference->processingFailed() && target->getLatencySamples() == latency && peak > .01
            && midError == 0 && tailError == 0);
    };
    exerciseRecall("switchAB", [](IntuitiveProcessor& p) { return p.selectVoicingComparison(1); }, second);
    exerciseRecall("neutral", [](IntuitiveProcessor& p) { return p.recallVoicing({}); }, {});
    exerciseRecall("loadState", [&](IntuitiveProcessor& p)
    {
        std::array<std::uint8_t, IntuitiveKernel::stateSize> bytes{};
        if (!IntuitiveKernel::encodeState(second, bytes)) return false;
        p.setStateInformation(bytes.data(), int(bytes.size()));
        return p.stateWasAccepted();
    }, second);

    effect.selectVoicingComparison(0); apply(effect, first); effect.selectVoicingComparison(1); apply(effect, second);
    auto editor = std::make_unique<IntuitiveEditor>(effect);
    editor->addToDesktop(0);
    editor->setVisible(true);
    std::function<juce::Component*(juce::Component&, const juce::String&)> find = [&](juce::Component& component, const juce::String& id) -> juce::Component*
    {
        if (component.getComponentID() == id) return &component;
        for (auto* child : component.getChildren()) if (auto* match = find(*child, id)) return match;
        return nullptr;
    };
    auto* a = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareA"));
    auto* b = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareB"));
    auto* copy = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareCopy"));
    auto* zero = dynamic_cast<juce::TextButton*>(find(*editor, "voicingNeutral"));
    auto* state = dynamic_cast<juce::Label*>(find(*editor, "voicingState"));
    auto* tools = dynamic_cast<juce::TextButton*>(find(*editor, "voicingComparisonTools"));
    auto* initialReview = dynamic_cast<juce::TextButton*>(find(*editor, "voicingReview"));
    auto* initialMenu = dynamic_cast<juce::ComboBox*>(find(*editor, "voicingResults"));
    auto* initialQuery = dynamic_cast<juce::TextEditor*>(find(*editor, "voicingSearch"));
    auto* depthStrip = find(*editor, "voicing-fader:depth");
    const auto pairBefore = effect.voicingComparisonTargets();
    editor->setSize(800, 350);
    const auto depthBefore = depthStrip ? depthStrip->getBounds() : juce::Rectangle<int>();
    const auto keyBefore = tools ? tools->getBounds() : juce::Rectangle<int>();
    check("everyday face keeps one comparison key, omits inactive controls and identifies a saved B",
        tools && tools->isShowing() && tools->getWantsKeyboardFocus() && state && state->getText().contains("B")
        && a && !a->isShowing() && b && !b->isShowing() && copy && !copy->isVisible() && zero && !zero->isVisible()
        && initialMenu && !initialMenu->isShowing() && initialReview && initialReview->isShowing()
        && editor->screenshot(directory.getChildFile("daily-controls.png")).isEmpty());
    if (initialQuery && initialReview && tools && initialMenu && depthStrip && zero)
    {
        // A change of bank moves the available faders to their final
        // hit areas immediately. Inactive banks retain their last layout.
        auto* firstPage = find(*editor, "voicingBank0");
        auto* lastPage = find(*editor, "voicingBank5");
        auto* lastStrip = find(*editor, "voicing-fader:liveliness");
        const auto dormant = lastStrip ? lastStrip->getBounds() : juce::Rectangle<int>();
        editor->setSize(1040, 550);
        const bool stable = lastStrip && !lastStrip->isShowing() && lastStrip->getBounds() == dormant;
        if (firstPage) firstPage->grabKeyboardFocus();
        auto* peer = editor->getPeer();
        const auto arrow = [&](int code) { return peer && peer->handleKeyPress(juce::KeyPress(code)); };
        const bool left = stable && lastPage && arrow(juce::KeyPress::leftKey) && lastPage->hasKeyboardFocus(false)
            && lastStrip->isShowing() && editor->selectedBank() == 5 && lastStrip->getBounds() == depthStrip->getBounds();
        editor->setSize(800, 350);
        const auto reached = left && arrow(juce::KeyPress::rightKey) && firstPage && firstPage->hasKeyboardFocus(false)
            && editor->selectedBank() == 0 && !lastStrip->isShowing() && depthStrip->getBounds() == depthBefore;
        check("left and right on the bank keys wrap both ways without laying out hidden faders or changing sound",
            reached && effect.voicingComparisonTargets() == pairBefore);
        if (!reached) editor->showBank(0);
        const auto click = [&](juce::TextButton& item) { return item.isShowing() && item.isEnabled() && editor_test::click(item); };
        const bool reviewed = click(*initialReview) && initialMenu->isShowing() && zero->isShowing()
            && initialReview->getButtonText() == u("返回") && click(*initialReview)
            && !initialMenu->isShowing() && !zero->isShowing() && depthStrip->getBounds() == depthBefore;
        check("one click isolates edited strips and return restores the same page without changing either tuning",
            reviewed && effect.voicingComparisonTargets() == pairBefore);
        initialQuery->setText(u("低音轰头"), false); initialQuery->onTextChange();
        auto* weight = find(*editor, "voicing-fader:weight");
        const auto rail = weight ? weight->getBounds() : juce::Rectangle<int>();
        const bool simple = weight && weight->isShowing() && !initialMenu->isShowing() && initialMenu->getNumItems() == 1
            && editor->screenshot(directory.getChildFile("daily-weight.png")).isEmpty();
        auto* lower = dynamic_cast<juce::TextButton*>(find(*editor, "voicingStepDown"));
        auto* raise = dynamic_cast<juce::TextButton*>(find(*editor, "voicingStepUp"));
        auto* restore = dynamic_cast<juce::TextButton*>(find(*editor, "voicingStepRestore"));
        const auto shown = [&](juce::Component* key)
        {
            return key && key->isShowing() && editor->getLocalBounds().contains(key->getBounds())
                && editor->getComponentAt(key->getBounds().getCentre()) == key;
        };
        std::size_t slot = 0;
        for (const auto& descriptor : IntuitiveKernel::descriptors())
        {
            if (std::string_view(descriptor.id) == "weight") break;
            ++slot;
        }
        const bool controls = slot < second.size() && simple && shown(lower) && shown(raise) && restore && !restore->isShowing()
            && lower->getButtonText().contains(u("低频轻")) && raise->getButtonText().contains(u("低频重"))
            && !lower->getBounds().intersects(raise->getBounds()) && !lower->getBounds().intersects(rail);
        check("a single daily match offers its two audible directions beside the real fader", controls);
        if (controls)
        {
            struct StepListener final : juce::AudioProcessorParameter::Listener
            {
                int begins = 0, ends = 0, changes = 0;
                void parameterGestureChanged(int, bool start) override { if (start) ++begins; else ++ends; }
                void parameterValueChanged(int, float) override { ++changes; }
            } observer;
            auto* parameter = effect.getParameters()[int(slot)];
            const auto only = [&](float offset)
            {
                if (!parameter) return false;
                auto stepped = pairBefore;
                stepped[1][slot] += offset;
                stepped[1] = IntuitiveKernel::canonical(stepped[1]);
                return effect.voicingComparisonTargets() == stepped && effect.voicingComparisonSelection() == 1;
            };
            if (parameter) parameter->addListener(&observer);
            const bool one = click(*lower) && only(-.02f) && shown(restore)
                && !restore->getBounds().intersects(lower->getBounds())
                && observer.begins == 1 && observer.ends == 1 && observer.changes == 1;
            if (parameter) parameter->removeListener(&observer);
            check("each directional press is one bounded host gesture on only the displayed B fader", one);
            const bool several = one && click(*lower) && only(-.04f) && click(*raise) && only(-.02f)
                && weight->getBounds() == rail && editor->screenshot(directory.getChildFile("daily-weight-step.png")).isEmpty();
            check("one return key restores the exact nonzero starting point of a series of small edits",
                several && click(*restore) && !restore->isShowing() && effect.voicingComparisonTargets() == pairBefore);
            initialQuery->setText(u("人声听不清"), false);
            if (lower->onClick) lower->onClick();
            check("unprocessed search text never nudges the previous fader", effect.voicingComparisonTargets() == pairBefore);
            initialQuery->setText(u("低音轰头"), false); initialQuery->onTextChange();
            const bool bounded = effect.setParameterPlain("weight", .994f) && click(*raise)
                && !raise->isEnabled() && only(1.f - second[slot]);
            if (restore->onClick) restore->onClick();
            check("a partial last step stops at the endpoint and can return to the original tenth",
                bounded && only(.994f - second[slot]));
            const bool moved = click(*lower) && shown(restore) && effect.setParameterPlain("weight", -.031f);
            if (restore->onClick) restore->onClick();
            check("a manual change retires the return point before another click can overwrite it",
                moved && !restore->isShowing() && std::abs(effect.settings()[slot] + .031f) < .0001f);
            effect.setParameterPlain("weight", second[slot]);
        }
        check("the same listening request and physical strip survive a comparison round trip", simple
            && click(*tools) && b && b->isShowing() && tools->getBounds() == keyBefore && weight->getBounds() == rail
            && click(*tools) && !b->isShowing() && weight->getBounds() == rail
            && initialQuery->getText() == u("低音轰头") && effect.voicingComparisonTargets() == pairBefore);
        initialQuery->onEscapeKey();
        initialQuery->setText(u("温暖 空气感"), false); initialQuery->onTextChange();
        check("two distinct results retain the alternative chooser on the listening surface",
            initialMenu->isShowing() && initialMenu->getNumItems() == 2 && !initialReview->isShowing()
            && effect.voicingComparisonTargets() == pairBefore);
        initialQuery->onEscapeKey();
    }
    check("one comparison click exposes the existing utilities with the same strips and tunings",
        tools && !tools->getToggleState() && editor_test::click(*tools) && tools->getToggleState()
        && depthStrip && depthStrip->getBounds() == depthBefore && tools->getBounds() == keyBefore
        && effect.voicingComparisonTargets() == pairBefore && effect.voicingComparisonSelection() == 1);
    editor->setSize(960, 672);
    const auto editing = [&](const char* bank) { return state && state->getText().endsWith(bank); };
    check("real hardware face opens at current B with correct copy direction", a && b && copy && zero && b->getToggleState() && editing("B")
        && copy->isShowing() && copy->getButtonText() == u("B 复制到 A"));
    if (a && b && copy && zero)
    {
        auto* search = dynamic_cast<juce::TextEditor*>(find(*editor, "voicingSearch"));
        auto* matches = dynamic_cast<juce::ComboBox*>(find(*editor, "voicingResults"));
        bool searchFeedback = search && matches;
        if (search && matches)
        {
            const auto query = [&](const juce::String& text) { search->setText(text, false); search->onTextChange(); };
            const auto strip = [&](const char* id) { return find(*editor, "voicing-fader:" + juce::String(id)); };
            const auto visible = [&]
            {
                int count = 0;
                for (const auto& d : IntuitiveKernel::descriptors())
                    if (const auto* component = strip(d.id); component && component->isShowing()) ++count;
                return count;
            };
            const auto accessibleFaders = [&]
            {
                int count = 0;
                for (const auto& d : IntuitiveKernel::descriptors())
                {
                    auto* fader = find(*editor, d.id);
                    if (!fader || fader->isAccessible() != fader->isShowing()) return -1;
                    if (!fader->isShowing()) continue;
                    const auto* handler = fader->getAccessibilityHandler();
                    if (!handler || !handler->getValueInterface()) return -1;
                    ++count;
                }
                return count;
            };
            editor->showBank(3);
            check("a bank exposes exactly its eight visible faders to accessibility clients", accessibleFaders() == 8);
            auto* warmth = dynamic_cast<juce::Slider*>(find(*editor, "warmth"));
            auto* air = dynamic_cast<juce::Slider*>(find(*editor, "air"));
            auto* clear = dynamic_cast<juce::Button*>(find(*editor, "voicingClearSearch"));
            bool signedLabels = true;
            for (const auto& descriptor : IntuitiveKernel::descriptors())
            {
                auto* slider = dynamic_cast<juce::Slider*>(find(*editor, descriptor.id));
                const auto hint = slider ? slider->getDescription() : juce::String();
                signedLabels &= slider && hint.fromFirstOccurrenceOf(u("下拉"), false, false)
                    .upToFirstOccurrenceOf(u("上推"), false, false).trim().isNotEmpty()
                    && hint.fromFirstOccurrenceOf(u("上推"), false, false).trim().isNotEmpty()
                    && slider->getTooltip().contains(hint);
            }
            check("all 48 real faders name both directions for assistive technology and pointer users", signedLabels);
            const auto values = effect.voicingComparisonTargets();
            auto* weight = dynamic_cast<juce::Slider*>(find(*editor, "weight"));
            const auto originalDescription = weight ? weight->getDescription() : juce::String();
            const auto originalTooltip = weight ? weight->getTooltip() : juce::String();
            query(u("低音轰头"));
            search->onReturnKey();
            const auto down = u("试着下拉"), up = u("试着上推");
            const auto downBounds = strip("weight") ? strip("weight")->getBounds() : juce::Rectangle<int>();
            check("boomy bass keeps the down hint on the only visible fader after Return",
                weight && weight->isShowing() && visible() == 1 && matches->getSelectedId() > 0
                && weight->getDescription().startsWith(down) && weight->getTooltip().startsWith(down)
                && !downBounds.isEmpty() && values == effect.voicingComparisonTargets()
                && editor->screenshot(directory.getChildFile("listening-weight-down.png")).isEmpty());
            query(u("低音太少"));
            check("changing the request reverses the hint on the same unmoved fader",
                weight && weight->isShowing() && strip("weight")->getBounds() == downBounds
                && weight->getDescription().startsWith(up) && weight->getTooltip().startsWith(up)
                && values == effect.voicingComparisonTargets()
                && editor->screenshot(directory.getChildFile("listening-weight-up.png")).isEmpty());
            editor->setSize(800,350);
            query("too   MUCH bass!");
            const auto queryWindow = search->getBounds();
            const auto backKey = clear ? clear->getBounds() : juce::Rectangle<int>();
            const auto letters = search->getTextBounds({0, search->getTotalNumChars()}).getBounds();
            check("a minimum-size panel gives the English query room beside its own return key",
                clear && clear->isShowing() && queryWindow.getWidth() >= 196 && !queryWindow.intersects(backKey)
                && !letters.isEmpty() && letters.getX() >= search->getBorder().getLeft()
                && letters.getRight() < queryWindow.getWidth());
            check("the compact English query keeps a single down hint and both A/B memories",
                weight && weight->isShowing() && weight->getDescription().startsWith(down) && visible() == 1
                && values == effect.voicingComparisonTargets()
                && editor->screenshot(directory.getChildFile("listening-compact.png")).isEmpty());
            query("Bass Weight");
            check("literal search does not inherit advice on the same control",
                weight && weight->isShowing() && weight->getDescription() == originalDescription
                && weight->getTooltip() == originalTooltip);
            bool allHints = true;
            for (const auto& request : listeningRequests)
            {
                const auto firstPhrase = u(request.phrases.data()).substring(1).upToFirstOccurrenceOf("|", false, false);
                query(firstPhrase);
                auto* fader = find(*editor, request.control);
                allHints &= fader && fader->isShowing() && visible() == 1
                    && fader->getDescription().startsWith(u("试着") + request.action())
                    && fader->getDescription().contains(u(request.purpose))
                    && values == effect.voicingComparisonTargets();
            }
            check("every mapped request points at just its own control and keeps the two tunings", allHints);
            query(u("低音太少")); query(u("不想低音太少"));
            check("an unmatched constraint clears directional advice even on a hidden fader",
                weight && weight->getDescription() == originalDescription && !matches->isEnabled());
            query(u("低音轰头")); search->onEscapeKey();
            check("Escape restores the original bank, both tunings and the unprompted control",
                visible() == 8 && editor->selectedBank() == 3 && effect.voicingComparisonSelection() == 1
                && values == effect.voicingComparisonTargets() && weight && weight->getTooltip() == originalTooltip);
            auto* browse = dynamic_cast<juce::Button*>(find(*editor, "voicingBrowse"));
            check("the same key beside the unmoved search field opens listening topics and returns",
                browse && browse->isShowing() && browse->getBounds() == backKey && search->getBounds() == queryWindow
                && editor->getComponentAt(backKey.getCentre()) == browse);
            query("   ");
            check("spaces alone keep the browse key without stacking a clear key above it",
                clear && !clear->isShowing() && browse && browse->isShowing()
                && editor->getComponentAt(backKey.getCentre()) == browse);
            query({});
            auto* bass = dynamic_cast<juce::Button*>(find(*editor, "voicingTopic1"));
            auto* firstQuestion = dynamic_cast<juce::Button*>(find(*editor, "voicingQuestion0"));
            bool noTyping = browse && bass && firstQuestion && weight && clear && browse->getButtonText() == u("按听感找")
                && editor->screenshot(directory.getChildFile("listen-entry-compact.png")).isEmpty()
                && editor_test::click(*browse) && browse->getButtonText() == u("返回") && !matches->isShowing()
                && search->getText().isEmpty() && visible() == 8 && editor->selectedBank() == 3;
            for (int i = 0; i < 8; ++i)
            {
                auto* button = dynamic_cast<juce::Button*>(find(*editor, "voicingTopic" + juce::String(i)));
                noTyping &= button && button->isShowing() && listeningTopic(button->getButtonText())
                    && button->getWidth() >= 70 && editor->getComponentAt(button->getBounds().getCentre()) == button;
            }
            check("eight listening topics fit the existing compact row with no typing or change of bank",
                noTyping && editor->screenshot(directory.getChildFile("listen-topics-compact.png")).isEmpty());
            if (noTyping)
            {
                const auto escape = [&] { return editor->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)); };
                const bool picked = editor->keyPressed(juce::KeyPress(juce::KeyPress::rightKey)) && bass->hasKeyboardFocus(false)
                    && editor_test::click(*bass) && firstQuestion->hasKeyboardFocus(false)
                    && editor_test::click(*firstQuestion);
                search->onTextChange();
                check("picking a topic and question by mouse shows one directional hint and keeps both tunings",
                    picked && visible() == 1 && weight->isShowing() && weight->getDescription().startsWith(down)
                    && effect.voicingComparisonSelection() == 1 && values == effect.voicingComparisonTargets());
                check("Back and Escape retrace the question, topic and original bank with keyboard focus",
                    editor_test::click(*clear) && search->getText() == u("低音") && firstQuestion->hasKeyboardFocus(false)
                    && clear->getButtonText() == u("返回") && escape() && bass->hasKeyboardFocus(false)
                    && search->getText().isEmpty() && editor_test::click(*browse) && browse->hasKeyboardFocus(false)
                    && matches->isShowing() && editor->selectedBank() == 3 && visible() == 8
                    && values == effect.voicingComparisonTargets());
                browse->onClick(); query(u("人声")); search->onEscapeKey();
                const bool direct = browse->isShowing() && !bass->isShowing() && search->getText().isEmpty();
                query("   ");
                browse->onClick();
                check("typed and external queries leave the no-typing route and do not inherit its return path",
                    direct && bass->isShowing() && search->getText().isEmpty()
                    && editor->revealControl("weight", "weak bass", false) == strip("weight")
                    && clear->getButtonText() == u("清空") && !bass->isShowing() && escape()
                    && browse->isShowing() && editor->selectedBank() == 3 && values == effect.voicingComparisonTargets());
            }
            query(u("低音"));
            std::array<juce::TextButton*, 3> questions{};
            auto* page = find(*editor, "voicingBank3");
            bool offeredQuestions = page && !page->isVisible() && clear && weight && weight->isShowing()
                && weight->getDescription() == originalDescription && accessibleFaders() == 2;
            for (std::size_t i = 0; i < questions.size(); ++i)
            {
                auto* key = questions[i] = dynamic_cast<juce::TextButton*>(find(*editor, "voicingQuestion" + juce::String(int(i))));
                offeredQuestions &= key && key->isShowing() && key->getWantsKeyboardFocus() && key->onClick
                    && !key->getToggleState() && key->getWidth() >= 150 && !key->getBounds().intersects(matches->getBounds())
                    && editor->getComponentAt(key->getBounds().getCentre()) == key;
            }
            check("a bare topic offers three real choices instead of page keys without guessing a direction",
                offeredQuestions && editor->screenshot(directory.getChildFile("listening-topic-compact.png")).isEmpty());
            if (offeredQuestions)
            {
                search->onReturnKey();
                check("Return and arrow keys browse questions without selecting or editing a fader",
                    questions[0]->hasKeyboardFocus(false) && editor->keyPressed(juce::KeyPress(juce::KeyPress::rightKey))
                    && questions[1]->hasKeyboardFocus(false) && search->getText() == u("低音")
                    && values == effect.voicingComparisonTargets());
                const auto stale = questions[0]->onClick;
                const bool firstChoice = editor_test::click(*questions[0]) && questions[0]->getToggleState()
                    && weight->getDescription().startsWith(down) && clear->getButtonText() == u("返回")
                    && visible() == 1 && editor->screenshot(directory.getChildFile("listening-choice-compact.png")).isEmpty();
                check("adjacent choices reverse the suggestion in place without writing either tuning",
                    firstChoice && editor_test::click(*questions[1]) && !questions[0]->getToggleState()
                    && questions[1]->getToggleState() && weight->isShowing() && weight->getDescription().startsWith(up)
                    && values == effect.voicingComparisonTargets() && effect.voicingComparisonSelection() == 1);
                bool draft = false;
                weight->showTextBox();
                for (auto* child : weight->getChildren())
                    if (auto* label = dynamic_cast<juce::Label*>(child))
                        if (auto* input = label->getCurrentTextEditor())
                        {
                            input->setText("21.5%", false);
                            input->setCaretPosition(2);
                            input->keyPressed(juce::KeyPress(juce::KeyPress::leftKey));
                            draft = input->getCaretPosition() == 1 && questions[1]->getToggleState();
                            label->hideEditor(true);
                        }
                check("editing and discarding a numeric draft leaves the chosen question and both tunings intact",
                    draft && search->getText() == u("低音不够") && values == effect.voicingComparisonTargets());
                clear->onClick();
                const bool broader = search->getText() == u("低音") && clear->getButtonText() == u("清空")
                    && visible() == 2 && weight->getTooltip() == originalTooltip;
                questions[2]->onClick();
                const bool third = strip("tightness")->isShowing() && visible() == 1
                    && editor->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)) && search->getText() == u("低音");
                search->onEscapeKey();
                check("Back or Escape restores the topic before returning to the original bank",
                    broader && third && page->isShowing() && editor->selectedBank() == 3 && visible() == 8
                    && search->getText().isEmpty() && values == effect.voicingComparisonTargets());
                query(u("人声")); stale();
                const bool fresh = search->getText() == u("人声") && questions[0]->getButtonText() == u("人声听不清");
                search->setText(u("不想人声太近"), false);
                questions[1]->onClick();
                search->onTextChange();
                check("replaced topics and pending negative edits reject stale question clicks",
                    fresh && search->getText() == u("不想人声太近") && !questions[1]->isVisible() && page->isShowing());
                query("  BASS!");
                const bool aliases = visible() == 3 && strip("extension")->isShowing() && strip("punch")->isShowing()
                    && questions[1]->getButtonText() == "weak bass";
                questions[1]->onClick(); search->onEscapeKey();
                check("English topic keeps the original spelling and all literal bass aliases",
                    aliases && search->getText() == "  BASS!" && weight->getDescription() == originalDescription);
                query("bass"); questions[1]->onClick();
                check("external navigation to the same phrase drops the local return path",
                    editor->revealControl("weight", "weak bass") == strip("weight") && page->isShowing()
                    && !questions[0]->isVisible() && clear->getButtonText() == u("清空")
                    && weight->getDescription().startsWith(up) && values == effect.voicingComparisonTargets());
                search->onEscapeKey();
            }
            editor->setSize(960,672);
            query(u("温暖 空气感"));
            check("two cross-bank search results expose both real faders and exclude hidden controls", accessibleFaders() == 2);
            const bool together = warmth && air && warmth->isShowing() && air->isShowing() && visible() == 2
                && strip("warmth")->getRight() == strip("air")->getX() && matches->getSelectedId() == 0;
            check("two listening terms show both original sliders without switching memories or adjusting the sound",
                together && values[0] == first && values[1] == second && values == effect.voicingComparisonTargets()
                && effect.voicingComparisonSelection() == 1 && editor->screenshot(directory.getChildFile("two-terms.png")).isEmpty());
            if (together)
            {
                search->onReturnKey();
                const bool firstNamed = matches->getText().contains("Warmth");
                auto* other = editor->revealControl("air", {});
                check("the selected result follows a different visible fader without leaving the two-term view",
                    firstNamed && other == strip("air") && matches->getText().contains("Air") && visible() == 2
                    && search->getText() == u("温暖 空气感") && effect.voicingComparisonTargets() == values);
                const auto wrote = effect.setParameterPlain("warmth", .125f);
                check("parameter feedback leaves the active result and keyboard focus on Air",
                    wrote && matches->getText().contains("Air") && air->hasKeyboardFocus(false)
                    && std::abs(warmth->getValue() - .125) < .0011);

                const auto point = warmth->getLocalBounds().getCentre().toFloat();
                const auto time = juce::Time::getCurrentTime();
                juce::MouseWheelDetails wheel{};
                wheel.deltaY = .25f;
                warmth->mouseWheelMove(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                    point, juce::ModifierKeys(), 1, 0, 0, 0, 0, warmth, warmth, time, point, time, 1, false), wheel);
                check("wheel edits and identifies Warmth without moving keyboard focus off Air",
                    matches->getText().contains("Warmth") && effect.settings()[3] != .125f
                    && air->hasKeyboardFocus(false) && effect.voicingComparisonTargets()[0] == first
                    && editor->screenshot(directory.getChildFile("wheel-warmth.png")).isEmpty());
                const auto beforeKey = effect.settings();
                auto* peer = editor->getPeer();
                check("arrow key identifies the focused fader again after a wheel edit elsewhere",
                    peer && peer->handleKeyPress(juce::KeyPress(juce::KeyPress::upKey))
                    && matches->getText().contains("Air") && effect.settings()[9] > beforeKey[9]
                    && effect.settings()[3] == beforeKey[3]);

                // Touching an extreme selects the strip. Movement starts at
                // the current target and follows the metal cap before release.
                const auto beforePress = effect.settings();
                const auto start = juce::Point<float>(warmth->getWidth() * .5f,
                    warmth->getPositionOfValue(-1.) - 2.f);
                const auto mouse = [&](float delta, bool pressed, int clicks = 1)
                {
                    return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                        start.translated(0, -delta), juce::ModifierKeys(pressed ? juce::ModifierKeys::leftButtonModifier : 0),
                        1, 0, 0, 0, 0, warmth, warmth, time, start, time, clicks, delta != 0);
                };
                warmth->mouseDown(mouse(0, true));
                const bool selectedOnly = effect.settings() == beforePress && matches->getText().contains("Warmth");
                const auto position = warmth->getPositionOfValue(warmth->getValue());
                warmth->mouseDrag(mouse(24, true));
                const auto dragged = effect.settings();
                const bool tracked = dragged[3] > beforePress[3]
                    && std::abs(warmth->getPositionOfValue(dragged[3]) - (position - 24.f)) < 1.f;
                warmth->mouseUp(mouse(24, false));
                check("first touch only selects the strip and a 24px relative drag sounds immediately",
                    selectedOnly && tracked && effect.settings() == dragged && effect.voicingComparisonTargets()[0] == first);
                warmth->mouseDoubleClick(mouse(0, true, 2));
                check("double click still centres only the chosen fader", effect.settings()[3] == 0
                    && effect.settings()[9] == beforePress[9] && effect.voicingComparisonTargets()[0] == first);

                warmth->setValue(.331, juce::sendNotificationSync);
                air->setValue(-.487, juce::sendNotificationSync);
                auto expected = second; expected[3] = .331f; expected[9] = -.487f;
                expected = IntuitiveKernel::canonical(expected);
                editor->setSize(800,350);
                check("compact results keep real B edits separate from A and preserve a full-width value field",
                    effect.settings() == expected && effect.voicingComparisonTargets()[0] == first
                    && effect.voicingComparisonTargets()[1] == expected && air->getWidth() == 96
                    && editor->screenshot(directory.getChildFile("compact-two-terms.png")).isEmpty());
                a->onClick();
                check("switching A and B preserves both visible strips, the same attachments and the edited memory",
                    effect.settings() == first && effect.voicingComparisonTargets()[1] == expected && visible() == 2
                    && warmth == find(*editor, "warmth") && air == find(*editor, "air") && air->isShowing());
                copy->onClick();
                const bool copied = effect.voicingComparisonTargets()[1] == first;
                copy->onClick();
                check("comparison readouts track copy and undo without switching or touching A", copied
                    && effect.voicingComparisonTargets()[1] == expected && effect.settings() == first);
                b->onClick(); apply(effect,second);
            }
            query(u("温暖 空气感 结像凝聚 微动态"));
            check("compact four-result search keeps separate fader lanes and numeric readouts", visible() == 4
                && strip("warmth")->getWidth() >= 96 && strip("focus")->getWidth() >= 96
                && editor->screenshot(directory.getChildFile("compact-four-terms.png")).isEmpty());
            query(u("感"));
            const auto many = editor->searchMatches(u("感"));
            if (many.size() > 8) { matches->setSelectedId(int(many.back()) + 1, juce::dontSendNotification); matches->onChange(); }
            check("the full results selector can reach a match beyond the first eight without writing a control",
                many.size() > 8 && strip(IntuitiveKernel::descriptors()[many.back()].id)->isShowing()
                && effect.settings() == second);
            query("no-such-fader");
            check("an empty result set cannot leave unrelated faders editable", visible() == 0 && clear && clear->isShowing());
            if (clear && clear->onClick) clear->onClick();
            check("clear restores the original bank and preserves both A and B", visible() == 8 && editor->selectedBank() == 3
                && strip("focus")->isShowing() && search->getText().isEmpty() && clear && !clear->isVisible()
                && effect.voicingComparisonTargets() == values);
            editor->setSize(960,672);
            query("pinpoint");
            check("an alias reveals the one real control immediately and Escape restores the previous panel",
                visible() == 1 && strip("focus")->isShowing()
                && editor->screenshot(directory.getChildFile("single-term.png")).isEmpty());
            search->onEscapeKey();
            check("clearing with Escape keeps all parameter targets and restores the native bank", visible() == 8
                && editor->selectedBank() == 3 && effect.voicingComparisonTargets() == values);
            query("warmth");
            search->onReturnKey();
            check("Escape from a focused search result returns to the bank without closing the editor",
                editor->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)) && visible() == 8
                && editor->selectedBank() == 3 && search->getText().isEmpty() && effect.voicingComparisonTargets() == values);
            query("warmth");
            auto* next = editor->revealControl("air", {});
            check("an external request for a different control cannot leave it hidden by a stale filter",
                next && next == strip("air") && next->isShowing() && search->getText().isEmpty()
                && editor->selectedBank() == 1 && effect.voicingComparisonTargets() == values);
            editor->showBank(0);
            query("warmth"); searchFeedback &= matches->isEnabled() && matches->getNumItems() > 0
                && matches->getTextWhenNothingSelected().contains("MATCHES") && !matches->getTextWhenNothingSelected().contains("NO MATCH");
            query(u("弹性"));
            search->onReturnKey();
            check("Return locates the named Elasticity fader ahead of the Bass Punch alias",
                matches->getNumItems() >= 2 && matches->getText().contains("Elasticity") && editor->selectedBank() == 2);
            query(u("低频　WEIGHT"));
            search->onReturnKey();
            check("mixed Chinese and English words locate Bass Weight across a full-width space",
                matches->getNumItems() == 1 && matches->getText().contains("Bass Weight") && effect.settings() == second);
            query("this-query-has-no-voicing-result"); searchFeedback &= !matches->isEnabled()
                && matches->getTextWhenNothingSelected().contains("NO MATCH");
            query({});
            const auto adjusted = editor->searchMatches(u("已调"));
            searchFeedback &= !adjusted.empty() && matches->isShowing() && matches->isEnabled()
                && matches->getNumItems() == int(adjusted.size())
                && matches->getTextWhenNothingSelected() == u("已调推子 · ") + juce::String(int(adjusted.size()));
            bool canReturn = !adjusted.empty();
            if (canReturn)
            {
                const auto changedIndex = adjusted.front();
                const int bank = IntuitiveKernel::descriptors()[changedIndex].bank;
                const int otherBank = (bank + 1) % 6;
                for (int attempt = 0; attempt < 2; ++attempt)
                {
                    editor->showBank(otherBank);
                    matches->setSelectedId(int(changedIndex) + 1, juce::dontSendNotification);
                    matches->onChange();
                    canReturn &= editor->selectedBank() == bank && matches->getSelectedId() == 0
                        && effect.settings() == second;
                }
            }
            check("default adjusted-fader list can locate the same control again without editing audio", canReturn);
            auto* review = dynamic_cast<juce::TextButton*>(find(*editor, "voicingReview"));
            const bool ready = review && review->isShowing() && review->onClick && review->getWantsKeyboardFocus()
                && !review->getBounds().intersects(matches->getBounds()) && adjusted.size() > 8;
            if (ready)
            {
                editor->showBank(3);
                review->onClick();
                matches->setSelectedId(int(adjusted.back()) + 1, juce::dontSendNotification);
                matches->onChange();
            }
            check("adjusted review retains every page and Escape restores the previous bank without writes",
                ready && strip(IntuitiveKernel::descriptors()[adjusted.back()].id)->isShowing()
                && editor->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey))
                && visible() == 8 && editor->selectedBank() == 3 && values == effect.voicingComparisonTargets());
            if (ready && warmth && air)
            {
                editor->setSize(800, 350);
                zero->onClick();
                const bool empty = !review->isVisible() && !matches->isEnabled();
                warmth->setValue(.32, juce::sendNotificationSync);
                air->setValue(-.24, juce::sendNotificationSync);
                const bool offered = editor->screenshot(directory.getChildFile("review-entry.png")).isEmpty()
                    && review->isShowing() && editor->getComponentAt(review->getBounds().getCentre()) == review
                    && matches->getNumItems() == 2;
                const auto pair = effect.voicingComparisonTargets();
                review->onClick();
                const auto left = strip("warmth")->getBounds(), right = strip("air")->getBounds();
                const auto stable = [&] {
                    return visible() == 2 && warmth->isShowing() && air->isShowing() && matches->getNumItems() == 2
                        && strip("warmth")->getBounds() == left && strip("air")->getBounds() == right;
                };
                check("one click brings the two adjusted faders together on the compact face",
                    empty && offered && stable() && left.getRight() == right.getX() && pair == effect.voicingComparisonTargets()
                    && editor->screenshot(directory.getChildFile("review-pair.png")).isEmpty());
                warmth->setValue(0, juce::sendNotificationSync);
                const bool crossed = editor->screenshot(directory.getChildFile("review-zero.png")).isEmpty()
                    && stable() && editor->searchMatches("changed").size() == 1;
                a->onClick();
                const bool compared = stable() && effect.settings() == first;
                b->onClick();
                zero->onClick();
                const bool reset = stable() && effect.settings() == IntuitiveProcessor::Settings{};
                zero->onClick();
                check("crossing zero, switching A/B and undoing neutral keep the same real sliders under the pointer",
                    crossed && compared && reset && stable() && std::abs(air->getValue() + .24) < .0011);
                review->onClick();
                const bool returned = visible() == 8 && editor->selectedBank() == 3 && matches->getNumItems() == 1
                    && review->getButtonText() == u("对照");
                review->onClick();
                check("a single adjusted control opens both readings and keeps the original fader",
                    returned && visible() == 1 && air->isShowing() && review->getButtonText() == u("返回")
                    && editor->screenshot(directory.getChildFile("review-single.png")).isEmpty());
                query("focus");
                check("return recounts active settings and typing replaces the review without losing the original page",
                    returned && !review->isVisible() && strip("focus")->isShowing() && visible() == 1
                    && editor->keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)) && editor->selectedBank() == 3);
                auto* diff = dynamic_cast<juce::TextButton*>(find(*editor, "voicingDifferences"));
                const bool accessible = diff && diff->isShowing() && diff->getWantsKeyboardFocus() && diff->onClick
                    && editor->getComponentAt(diff->getBounds().getCentre()) == diff && !diff->getBounds().intersects(search->getBounds())
                    && !diff->getBounds().intersects(a->getBounds());
                check("A/B differences sit between the search and comparison keys on the smallest panel", accessible);
                if (accessible)
                {
                    apply(effect, first);
                    warmth->setValue(0, juce::sendNotificationSync);
                    air->setValue(.36, juce::sendNotificationSync);
                    const auto before = effect.voicingComparisonTargets();
                    query({});
                    if (noTyping) { browse->onClick(); bass->onClick(); }
                    else query(u("人声"));
                    if (offeredQuestions) questions[0]->onClick();
                    diff->onClick();
                    const auto pinned = [&] { return visible() == 2 && warmth->isShowing() && air->isShowing()
                        && matches->getNumItems() == 2 && diff->getToggleState() && review->isShowing(); };
                    check("differences include the zero side, exclude equal nonzero values and never write a parameter",
                        editor->screenshot(directory.getChildFile("differences-two.png")).isEmpty() && pinned()
                        && effect.voicingComparisonTargets() == before && search->getText().isEmpty()
                        && page && page->isShowing() && questions[0] && !questions[0]->isVisible()
                        && warmth->getValue() == 0 && diff->getButtonText().endsWith(" 2"));
                    const auto oldBounds = strip("air")->getBounds();
                    a->onClick();
                    const bool sameControls = pinned() && effect.settings() == first && strip("air")->getBounds() == oldBounds;
                    copy->onClick();
                    const bool noDifferences = pinned() && diff->isEnabled() && diff->getButtonText().endsWith(" 0");
                    copy->onClick();
                    check("switch and copy keep the difference layout stable; undo restores both banks",
                        sameControls && noDifferences && pinned() && effect.voicingComparisonTargets() == before
                        && diff->getButtonText().endsWith(" 2"));
                    b->onClick();
                    apply(effect, first);
                    const bool equal = editor->screenshot(directory.getChildFile("differences-equal.png")).isEmpty()
                        && pinned() && diff->getButtonText().endsWith(" 0");
                    diff->onClick();
                    check("reaching equality holds both faders until exit and restores the prior page",
                        equal && !diff->isEnabled() && !diff->getToggleState() && visible() == 8 && editor->selectedBank() == 3);
                }
                apply(effect, second);
                editor->setSize(960,672);
            }
        }
        check("search feedback distinguishes matching empty and absent results without separate count screen", searchFeedback);
        editor->showBank(4); a->onClick();
        bool sliders = true;
        for (size_t n = 0; n < first.size(); ++n)
        { auto* s = dynamic_cast<juce::Slider*>(find(*editor, IntuitiveKernel::descriptors()[n].id)); sliders &= s && std::abs(s->getValue() - first[n]) < .0011; }
        check("native A click restores all actual attachments without changing current page", effect.settings() == first && a->getToggleState() && editing("A") && editor->selectedBank() == 4 && sliders);
        copy->onClick();
        const bool offeredUndo = copy->getButtonText() == u("撤销复制") && copy->getTitle() == u("撤销复制") && effect.settings() == first;
        check("copy offers undo on the same control without changing the active tuning", offeredUndo && editing("A")
            && editor->screenshot(directory.getChildFile("voicing-copy-undo.png")).isEmpty());
        a->onClick();
        check("selecting the already lit A keeps the prior B available to undo",
            copy->getButtonText() == u("撤销复制") && effect.settings() == first && editing("A"));
        copy->onClick();
        b->onClick();
        check("native undo restores the overwritten tuning across all 48 faders", offeredUndo && effect.settings() == second
            && b->getToggleState() && editing("B") && copy->getButtonText() == u("B 复制到 A"));
        a->onClick();
        auto* firstBank = dynamic_cast<juce::TextButton*>(find(*editor, "voicingBank0"));
        if (search && matches) { search->setText(u("已调"), false); search->onTextChange(); }
        check("changed search and bank captions expose only nonzero settings in the active voicing",
            firstBank && firstBank->getButtonText().contains(u(" · ")) && search && matches
            && matches->getNumItems() == std::count_if(first.begin(), first.end(), [](float value) { return value != 0.0f; })
            && editor->screenshot(directory.getChildFile("voicing-adjusted-faders.png")).isEmpty());
        const auto differencesAreCurrent = [&]
        {
            auto* button = dynamic_cast<juce::Button*>(find(*editor, "voicingDifferences"));
            const auto pair = effect.voicingComparisonTargets();
            int count = 0;
            for (std::size_t i = 0; i < pair[0].size(); ++i) count += int(pair[0][i] != pair[1][i]);
            return button && button->getButtonText() == u("A/B 差异 ") + juce::String(count);
        };
        zero->onClick();
        check("neutral updates the final comparison count before the first timer or screenshot", differencesAreCurrent());
        check("neutral offers direct recall for all48 without switching pages",effect.settings()==IntuitiveProcessor::Settings{}
            &&zero->getButtonText() == u("撤销归零")&&editor->selectedBank()==4);
        check("neutral recall hardware face renders",editor->screenshot(directory.getChildFile("voicing-neutral-recall.png")).isEmpty());
        check("zeroing immediately empties changed search and removes the bank count",
            firstBank && firstBank->getButtonText() == u("常用") && matches && !matches->isEnabled());
        a->onClick();
        check("selecting the already lit A keeps neutral recall",
            zero->getButtonText() == u("撤销归零") && effect.voicingComparisonTargets()[1] == second);
        zero->onClick();
        check("same button restores exact prior full48 target and comparison immediately",
            effect.settings() == first && zero->getButtonText() == u("全部归零") && differencesAreCurrent());
        if (search && matches) { search->setText({}, false); search->onTextChange(); }
        zero->onClick();
        auto* touched=dynamic_cast<juce::Slider*>(find(*editor,IntuitiveKernel::descriptors()[0].id));
        if(touched)touched->setValue(.211,juce::sendNotificationSync);
        check("new fader edit immediately cancels stale neutral recall",touched&&zero->getButtonText() == u("全部归零"));
        zero->onClick();zero->onClick();
        check("next reset recalls the new edit rather than an older voicing",effect.settings()[0]==.211f);
        a->onClick();apply(effect,first);
        b->onClick(); zero->onClick(); a->onClick();
        check("neutral changes current voicing while other remains recallable", effect.settings() == first);
        b->onClick(); check("neutral B is remembered independently", effect.settings() == IntuitiveProcessor::Settings{});
        check("neutral voicing keeps an empty adjusted-fader readout in the same place",
            matches && matches->isShowing() && !matches->isEnabled()
                && matches->getTextWhenNothingSelected() == u("已调推子 · 0"));
        // B is neutral and A is not. Repeated no-op actions must never
        // consume the one available restore action for either bank.
        const auto priorPair = effect.voicingComparisonTargets();
        copy->onClick(); b->onClick(); zero->onClick();
        check("zero on a neutral B leaves the overwritten A recoverable",
            copy->getButtonText() == u("撤销复制") && zero->getButtonText() == u("全部归零")
            && effect.settings() == IntuitiveProcessor::Settings{});
        copy->onClick();
        check("undo after the redundant reset restores all of A and preserves B",
            effect.voicingComparisonTargets() == priorPair && editing("B"));
        a->onClick(); zero->onClick(); copy->onClick();
        check("copy to an equal neutral bank leaves the earlier tuning recoverable",
            zero->getButtonText() == u("撤销归零") && copy->getButtonText() == u("A 复制到 B")
                && !copy->isEnabled() && zero->isEnabled());
        zero->onClick();
        check("undo after the redundant copy restores all of A and preserves B",
            effect.voicingComparisonTargets() == priorPair && editing("A"));
        copy->onClick(); b->onClick();
        check("native COPY uses real owner memory and recalls all48", effect.settings() == first && copy->getButtonText() == u("B 复制到 A"));
        const bool editedCopy = apply(effect, second);
        copy->onClick();
        auto* visibleFader = dynamic_cast<juce::Slider*>(find(*editor, IntuitiveKernel::descriptors()[32].id));
        if (visibleFader) visibleFader->setValue(.415, juce::sendNotificationSync);
        check("editing a fader retires copy undo so the new tuning can be copied", editedCopy && visibleFader
            && effect.settings()[32] == .415f && copy->getButtonText() == u("B 复制到 A"));
        apply(effect, first);
        editor->showBank(0);
        auto* depth = find(*editor, "depth");
        bool layout = search != nullptr;
        bool paintsMatch = layout && depth != nullptr;
        bool covered = paintsMatch && editor->isOpaque();
        if (layout) for (const auto size : {juce::Point<int>{800,350}, {800,420}, {960,672}})
        {
            editor->setSize(size.x, size.y);
            const std::array<juce::Component*, 5> toolbar{search, a, b, copy, zero};
            for (size_t i = 0; i < toolbar.size(); ++i)
            {
                const auto bounds = toolbar[i]->getBounds();
                layout &= toolbar[i]->isShowing() && editor->getLocalBounds().contains(bounds)
                    && toolbar[i]->getWantsKeyboardFocus() && bounds.getBottom() <= 46;
                for (size_t j = 0; j < i; ++j) layout &= !bounds.intersects(toolbar[j]->getBounds());
            }
            if (size.y == 420)
                check("narrow strip at the first height with a signed direction caption",
                    editor->screenshot(directory.getChildFile("narrow-direction.png")).isEmpty());
            if (depth)
            {
                const auto damage = editor->getLocalArea(depth, depth->getLocalBounds());
                const auto draw = [&](juce::Rectangle<int> clip)
                {
                    juce::Image image(juce::Image::ARGB, size.x, size.y, true, juce::SoftwareImageType{});
                    juce::Graphics graphics(image);
                    graphics.reduceClipRegion(clip);
                    editor->paintEntireComponent(graphics, false);
                    return image;
                };
                if (size.y == 420)
                {
                    auto* strip = find(*editor, "voicing-fader:warmth");
                    const auto footer = editor->getLocalBounds().removeFromBottom(48);
                    const auto pixels = [&]
                    {
                        const auto image = draw(footer);
                        juce::Image::BitmapData read(image, juce::Image::BitmapData::readOnly);
                        std::vector<juce::uint8> result;
                        for (int y = footer.getY(); y < footer.getBottom(); ++y)
                        {
                            const auto* line = read.getLinePointer(y);
                            result.insert(result.end(), line, line + size.x * read.pixelStride);
                        }
                        return result;
                    };
                    bool previewed = false;
                    if (strip && strip->isShowing())
                    {
                        const auto mouse = [&](float x, float y)
                        {
                            const auto time = juce::Time::getCurrentTime();
                            return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),
                                {x, y}, {}, 1, 0, 0, 0, 0, strip, strip, time, {x, y}, time, 0, false);
                        };
                        const auto before = pixels();
                        const auto targets = effect.voicingComparisonTargets();
                        const auto* focus = juce::Component::getCurrentlyFocusedComponent();
                        strip->mouseEnter(mouse(40, 75));
                        const auto hovered = pixels();
                        strip->mouseExit(mouse(40, float(strip->getHeight()-26)));
                        const bool inside = hovered == pixels()
                            && editor->screenshot(directory.getChildFile("narrow-preview-warmth.png")).isEmpty();
                        strip->mouseExit(mouse(-4, 42));
                        previewed = inside && before != hovered && pixels() == before
                            && focus == juce::Component::getCurrentlyFocusedComponent()
                            && targets == effect.voicingComparisonTargets();
                    }
                    check("compact hover previews the fader and value field without selecting or changing the sound", previewed);
                }
                const auto whole = draw(editor->getLocalBounds());
                {
                    const juce::Image::BitmapData pixels(whole, juce::Image::BitmapData::readOnly);
                    for (int y = 0; y < pixels.height && covered; ++y)
                    {
                        const auto* row = reinterpret_cast<const juce::PixelARGB*>(pixels.getLinePointer(y));
                        covered = std::all_of(row, row + pixels.width, [](const auto& p) { return p.getAlpha() == 255; });
                    }
                }
                const auto full = whole.getClippedImage(damage);
                const auto partial = draw(damage).getClippedImage(damage);
                const juce::Image::BitmapData fullPixels(full, juce::Image::BitmapData::readOnly);
                const juce::Image::BitmapData partialPixels(partial, juce::Image::BitmapData::readOnly);
                for (int y = 0; y < damage.getHeight() && paintsMatch; ++y)
                {
                    const auto* row = fullPixels.getLinePointer(y);
                    paintsMatch = std::equal(row, row + damage.getWidth() * fullPixels.pixelStride,
                        partialPixels.getLinePointer(y));
                }
            }
        }
        check("controls fit compact and full panels without overlapping search or faders", layout);
        check("clipped and full fader paints produce identical pixels across compact and full panel sizes", paintsMatch);
        check("the opaque editor covers even its corners over transparent backing", covered);
        check("native champagne comparison face renders", editor->screenshot(directory.getChildFile("voicing-comparison.png")).isEmpty());
    }
    editor.reset(); editor = std::make_unique<IntuitiveEditor>(effect);
    auto* reopenedB = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareB"));
    check("fold/reopen retains selected B and both owner memories", effect.voicingComparisonSelection() == 1 && effect.settings() == first
        && reopenedB && reopenedB->getToggleState() && effect.selectVoicingComparison(0) && effect.settings() == second
        && effect.selectVoicingComparison(1) && effect.settings() == first);
    editor->addToDesktop(juce::ComponentPeer::windowIsTemporary);
    editor->setVisible(true);
    auto* openedTools = dynamic_cast<juce::TextButton*>(find(*editor, "voicingComparisonTools"));
    check("the tools reopen explicitly on the new hardware face", openedTools && !openedTools->getToggleState()
        && editor_test::click(*openedTools) && reopenedB && reopenedB->isShowing());
    editor->revealControl("warmth", {});
    auto* typedFader = dynamic_cast<juce::Slider*>(find(*editor, "warmth"));
    auto* copyAction = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareCopy"));
    auto* resetAction = dynamic_cast<juce::TextButton*>(find(*editor, "voicingNeutral"));
    check("An unfinished numeric edit cannot turn Undo Copy into a second copy on the same click",
        copyAction && typedFader && editor_test::click(*copyAction) && copyAction->getButtonText()==u("撤销复制")
        && editor_test::typeThenClick(*typedFader,"23.1%",*copyAction)
        && copyAction->getButtonText()==u("B 复制到 A") && effect.voicingComparisonTargets()[0]==first
        && effect.settings()!=first && std::abs(typedFader->getValue()-.231)<.0011);
    check("An unfinished numeric edit cannot turn Undo Reset into a second reset on the same click",
        resetAction && typedFader && editor_test::click(*resetAction) && resetAction->getButtonText()==u("撤销归零")
        && editor_test::typeThenClick(*typedFader,"-32%",*resetAction)
        && resetAction->getButtonText()==u("全部归零") && std::abs(typedFader->getValue()+.32)<.0011
        && editor_test::click(*resetAction) && effect.settings()==IntuitiveProcessor::Settings{}
        && editor_test::click(*resetAction) && std::abs(typedFader->getValue()+.32)<.0011);
    if (typedFader && resetAction && copyAction && reopenedB)
    {
        auto* firstKey = dynamic_cast<juce::TextButton*>(find(*editor, "voicingCompareA"));
        editor->setSize(800, 350);
        const auto cap = typedFader->getScreenBounds(), key = reopenedB->getBounds();
        const bool firstUse = firstKey && editor_test::click(*resetAction) && editor_test::click(*copyAction)
            && editor_test::click(*firstKey) && effect.settings() == IntuitiveProcessor::Settings{}
            && !copyAction->isVisible() && !resetAction->isVisible() && reopenedB->isShowing()
            && editor->screenshot(directory.getChildFile("neutral-compact.png")).isEmpty();
        typedFader->setValue(.225, juce::sendNotificationSync);
        check("unused utility keys disappear together and return on the first edit without shifting the fader or A/B",
            firstUse && copyAction->isShowing() && resetAction->isShowing() && copyAction->isEnabled() && resetAction->isEnabled()
            && typedFader->getScreenBounds() == cap && reopenedB->getBounds() == key);
        auto* one = dynamic_cast<juce::TextButton*>(find(*editor, "voicingReview"));
        auto* menu = find(*editor, "voicingResults");
        const bool request = firstUse && openedTools && one && menu && editor_test::click(*openedTools)
            && editor->screenshot(directory.getChildFile("ordinary-edit.png")).isEmpty()
            && one->isShowing() && !menu->isShowing() && !resetAction->isShowing() && editor_test::click(*one);
        const auto cell = typedFader->getScreenBounds();
        check("the one edited strip remains pinned through reset and undo without a redundant menu",
            request && typedFader->isShowing() && !menu->isShowing() && resetAction->isShowing()
            && editor_test::click(*resetAction) && typedFader->getValue() == 0. && typedFader->getScreenBounds() == cell
            && editor_test::click(*resetAction) && std::abs(typedFader->getValue()-.225)<.0011
            && typedFader->getScreenBounds() == cell && editor_test::click(*one)
            && typedFader->getScreenBounds() == cap && !resetAction->isShowing());
    }
    editor.reset();
    PluginLibrary library; auto graph = std::make_unique<ProcessGraph>(); auto slot = library.builtin("intuitive-voicing");
    auto* graphEffect = dynamic_cast<IntuitiveProcessor*>(slot->processor.get());
    if (graphEffect) { apply(*graphEffect, first); graphEffect->voicingComparisonSelection(); graphEffect->selectVoicingComparison(1); apply(*graphEffect, second); }
    graph->lanes[0]->slots.push_back(std::move(slot)); juce::String error; const auto document = graph->session(&error);
    const auto disk = directory.getChildFile("voicing-comparison-rack.aura");
    const bool written = directory.createDirectory().wasOk() && disk.replaceWithText(juce::JSON::toString(document));
    auto restored = std::make_unique<ProcessGraph>(); const auto loadError = restored->loadSession(juce::JSON::parse(disk), library);
    auto* recalled = restored->lanes[0]->slots.empty() ? nullptr : dynamic_cast<IntuitiveProcessor*>(restored->lanes[0]->slots[0]->processor.get());
    check("saved rack on disk recalls current B selected letter and hidden A", written && graphEffect && error.isEmpty() && loadError.isEmpty() && !restored->hasMissing()
        && recalled && recalled->settings() == second && recalled->voicingComparisonSelection() == 1
        && recalled->selectVoicingComparison(0) && recalled->settings() == first
        && recalled->selectVoicingComparison(1) && recalled->settings() == second);
    for (const auto* id : {"parametric-eq", "parametric-eq-linear"})
    {
        auto eqGraph = std::make_unique<ProcessGraph>(); auto eqSlot = library.builtin(id);
        auto* eq = dynamic_cast<ParametricEqProcessor*>(eqSlot->processor.get());
        bool configured = eq && eq->setParameterPlain("preamp", -4) && eq->setParameterPlain("band2Gain", 2);
        const auto tuningA = eq ? eq->settings() : EqSettings{};
        configured &= eq && eq->selectTuningComparison(1) && eq->setParameterPlain("preamp", -7) && eq->setParameterPlain("band2Gain", -3);
        const auto tuningB = eq ? eq->settings() : EqSettings{};
        eqGraph->lanes[0]->slots.push_back(std::move(eqSlot)); error.clear(); const auto eqDocument = eqGraph->session(&error);
        const auto eqFile = directory.getChildFile(juce::String(id) + "-comparison-rack.aura");
        const bool saved = error.isEmpty() && eqFile.replaceWithText(juce::JSON::toString(eqDocument));
        auto reloaded = std::make_unique<ProcessGraph>(); const auto restoredError = reloaded->loadSession(juce::JSON::parse(eqFile), library);
        auto* recalledEq = reloaded->lanes[0]->slots.empty() ? nullptr : dynamic_cast<ParametricEqProcessor*>(reloaded->lanes[0]->slots[0]->processor.get());
        check(juce::String(id) + " disk rack recalls selected B and both tunings", configured && saved && restoredError.isEmpty() && !reloaded->hasMissing()
            && recalledEq && recalledEq->tuningComparisonSelection() == 1 && recalledEq->settings() == tuningB
            && recalledEq->selectTuningComparison(0) && recalledEq->settings() == tuningA
            && recalledEq->selectTuningComparison(1) && recalledEq->settings() == tuningB);
    }
    auto* report = new juce::DynamicObject(); report->setProperty("count", cases.size()); report->setProperty("failed", failed);
    report->setProperty("cases", juce::var(cases)); report->setProperty("audioStreamsStarted", false);
    report->setProperty("overlap", overlapReport);
    return juce::var(report);
}
}
