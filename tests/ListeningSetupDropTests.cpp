#include "ui/SystemControlView.h"
#include "transport/GraphRequest.h"
#include <memory>

namespace aura
{
juce::var runListeningSetupDropChecks(const juce::File& profile, const juce::File& evidence)
{
    int count = 0, failed = 0;
    juce::Array<juce::var> cases;
    auto check = [&](const char* name, bool passed)
    {
        ++count; if (!passed) ++failed;
        auto* entry = new juce::DynamicObject();
        entry->setProperty("name", name); entry->setProperty("passed", passed);
        cases.add(juce::var(entry));
    };
    const auto originalBytes = profile.loadFileAsString();
    const auto document = juce::JSON::parse(originalBytes);
    auto storage = std::make_unique<SystemControlView>(false);
    auto& view = *storage;
    view.stopTimer();
    view.stateRoot = evidence.getChildFile("AppState/Routes");
    view.preferencesFile = evidence.getChildFile("AppState/control-settings.json");
    const auto before = juce::JSON::toString(view.preferences());
    const juce::StringArray offered{profile.getFullPathName()};
    check("setup hover is accepted without changing preferences or creating state files",
        view.isInterestedInFileDrag(offered) && juce::JSON::toString(view.preferences()) == before
        && !view.preferencesFile.exists() && !view.stateRoot.getParentDirectory().exists());
    view.filesDropped(offered, 0, 0); // Same native production handler as the OS drop.
    const auto managed = view.session;
    juce::var imported;
    const bool loaded = managed.existsAsFile() && !readGraphFile(managed, imported);
    const auto preferences = view.preferences();
    check("native setup drop creates a private managed session and retains exact embedded graph",
        loaded && managed.isAChildOf(view.stateRoot.getParentDirectory().getChildFile("Sessions"))
        && juce::JSON::toString(imported) == juce::JSON::toString(document["embeddedSession"])
        && profile.loadFileAsString() == originalBytes);
    check("native setup drop restores the actual saved device choices",
        preferences["sourceId"] == document["sourceId"] && preferences["sourceMode"] == document["sourceMode"]
        && preferences["outputId"] == document["outputId"] && preferences["outputMode"] == document["outputMode"]);
    check("the supplied local setup has actual selected endpoints rather than remembered-only IDs",
        view.source.getSelectedId() > 0 && view.output.getSelectedId() > 0
        && view.configuration()["sourceId"] == document["sourceId"] && view.configuration()["outputId"] == document["outputId"]);
    check("native setup drop restores custom rate format and buffer controls",
        preferences["sampleRate"] == document["sampleRate"] && preferences["periodFrames"] == document["periodFrames"]
        && preferences["outputFormat"] == document["outputFormat"] && preferences["workerQuanta"] == document["workerQuanta"]
        && preferences["prefillFrames"] == document["prefillFrames"] && preferences["integerDither"] == document["integerDither"]);
    check("native setup drop saves isolated app preferences without starting audio or ownership",
        view.preferencesFile.existsAsFile() && !view.ownsRoute() && !view.ownsAuthoring()
        && !view.controls.connected() && !view.route.snapshot().processId && !view.authoring.snapshot().processId);
    check("opening a WASAPI setup leads to input and output controls before preparing or starting audio",
        view.asioSelected() ? view.inspection == SystemControlView::Inspection::none
            : view.inspection == SystemControlView::Inspection::wiring && view.systemWiring
                && view.systemWiring->isVisible() && view.systemWiring->input.isVisible()
                && view.systemWiring->physical.isVisible() && !view.wiringPreparationJob
                && !view.preparedSystemWiring);
    const auto savedPreferences = view.preferencesFile.loadFileAsString();
    const auto savedInMemoryPreferences = juce::JSON::toString(view.preferences());
    const auto savedGraph = managed.loadFileAsString();
    const auto openedInspection = view.inspection;
    const auto originalObserved = view.observed;
    // Simulated guard states only, not a claim to have routed a live stream.
    view.observed.processId = 1; view.observed.cleanupComplete = false;
    const bool refusesOwned = !view.isInterestedInFileDrag(offered);
    view.filesDropped(offered, 0, 0);
    view.observed = originalObserved;
    check("setup drop refuses simulated owned-route state without changing the imported setup",
        refusesOwned && view.session == managed && view.preferencesFile.loadFileAsString() == savedPreferences
        && juce::JSON::toString(view.preferences()) == savedInMemoryPreferences);
    view.bufferPreparing = true;
    const bool refusesPreparing = !view.isInterestedInFileDrag(offered);
    view.filesDropped(offered, 0, 0); view.bufferPreparing = false;
    check("setup drop rechecks pending buffer preparation",
        refusesPreparing && view.session == managed && view.preferencesFile.loadFileAsString() == savedPreferences
        && juce::JSON::toString(view.preferences()) == savedInMemoryPreferences);
    const auto corrupt = evidence.getChildFile("broken.aura-setup");
    const bool corruptWritten = corrupt.replaceWithText("{\"schema\":4}");
    view.filesDropped({corrupt.getFullPathName()}, 0, 0);
    check("malformed setup drop preserves managed session and existing saved choices",
        corruptWritten && view.session == managed && managed.loadFileAsString() == savedGraph
        && view.preferencesFile.loadFileAsString() == savedPreferences
        && juce::JSON::toString(view.preferences()) == savedInMemoryPreferences
        && view.inspection == openedInspection);
    check("relative multiple and unrelated drops are refused",
        !view.isInterestedInFileDrag({"relative.aura-setup"})
        && !view.isInterestedInFileDrag({profile.getFullPathName(), corrupt.getFullPathName()})
        && !view.isInterestedInFileDrag({evidence.getChildFile("wrong.wav").getFullPathName()}));
    const auto unicodeProfile = evidence.getChildFile(juce::String::fromUTF8("试听配置.AURA-SETUP"));
    const bool unicodeCopied = profile.copyFileTo(unicodeProfile);
    const bool wiring = openedInspection == SystemControlView::Inspection::wiring;
    auto setupItem = [](const juce::PopupMenu& menu)
    {
        juce::PopupMenu::MenuItemIterator item(menu, false);
        while (item.next())
            if (item.getItem().text == juce::String::fromUTF8("打开听音配置（含接线）…"))
                return item.getItem();
        return juce::PopupMenu::Item{};
    };
    const auto wiringSetup = setupItem(view.sessionMenu(false, wiring));
    if (wiring)
    {
        check("the wiring preset menu exposes opening a complete listening setup",
            wiringSetup.itemID > 0 && wiringSetup.isEnabled && setupItem(view.sessionMenu()).itemID == 0);
        auto selectWiringSetup = view.sessionMenuSelection(false, true);
        view.bufferPreparing = true;
        const auto busySetup = setupItem(view.sessionMenu(false, true));
        selectWiringSetup(wiringSetup.itemID);
        view.bufferPreparing = false;
        check("preparation disables the wiring setup action and a delayed selection cannot open its chooser",
            busySetup.itemID == wiringSetup.itemID && !busySetup.isEnabled && !view.setupChooser);
    }
    check("the stopped wiring page accepts listening setups and keeps scene drops on the main rack",
        view.isInterestedInFileDrag({unicodeProfile.getFullPathName()})
        && (!wiring || !view.isInterestedInFileDrag({managed.getFullPathName()})));
    view.filesDropped({unicodeProfile.getFullPathName()}, 0, 0);
    juce::var unicodeImported;
    check("Unicode filename and uppercase setup extension use the same stopped import",
        unicodeCopied && view.session != managed && !readGraphFile(view.session, unicodeImported)
        && juce::JSON::toString(unicodeImported) == juce::JSON::toString(document["embeddedSession"])
        && profile.loadFileAsString() == originalBytes && view.inspection == openedInspection);
    view.hideInspection();
    if (wiring)
    {
        view.sessionMenuSelection(false, true)(wiringSetup.itemID);
        check("leaving wiring prevents its setup action from opening a chooser", !view.setupChooser);
    }
    check("existing sound-combination drop remains available on the main rack",
        view.isInterestedInFileDrag({managed.getFullPathName()}));
    check("all drop checks leave native audio and authoring inactive",
        !view.ownsRoute() && !view.ownsAuthoring() && !view.controls.connected()
        && !view.route.snapshot().processId && !view.authoring.snapshot().processId);
    auto* report = new juce::DynamicObject();
    report->setProperty("count", count); report->setProperty("failed", failed); report->setProperty("cases", cases);
    report->setProperty("profile", profile.getFullPathName());
    report->setProperty("managedSession", view.session.getFullPathName());
    report->setProperty("preferences", view.preferencesFile.getFullPathName());
    report->setProperty("productionDropHandlerImportQualified", failed == 0);
    report->setProperty("ownedRouteOrAuthoringActiveAfterChecks",
        view.ownsRoute() || view.ownsAuthoring() || view.controls.connected()
        || view.route.snapshot().processId != 0 || view.authoring.snapshot().processId != 0);
    report->setProperty("selectedSourceItem", view.source.getSelectedId());
    report->setProperty("selectedOutputItem", view.output.getSelectedId());
    report->setProperty("restoredConfiguration", view.configuration());
    report->setProperty("notice", view.notice);
    report->setProperty("shellMouseGestureQualified", false);
    report->setProperty("scope", "Actual supplied profile via native production drop/import code and real endpoint discovery; isolated preferences, simulated busy guards. No OS mouse drag, audio, normal app settings or full product qualification.");
    return juce::var(report);
}
}
