#include "ui/SystemControlView.h"
#include "ui/ListeningStart.h"
#include "audio/FactoryPresets.h"
#include "audio/Engine.h"
#include "transport/GraphRequest.h"
#include "ui/EqTextPastePanel.h"
#include "audio/PluginLibrary.h"
#include "audio/GraphicEqText.h"
#include "ui/EqTextFilePreview.h"
#include <juce_cryptography/juce_cryptography.h>
#include <windows.h>

namespace aura {
juce::var SystemControlView::programmeReadoutChecks(const juce::File& evidence)
{
    juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed)
    {
        auto* row = new juce::DynamicObject; row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); failed += !passed;
    };
    evidence.createDirectory();
    juce::String error; auto initial = makeFactoryPreset("empty-rack", error);
    Engine engine; PluginLibrary library;
    const bool loaded = error.isEmpty() && engine.loadSession(initial, library).isEmpty();
    if (loaded)
    {
        engine.lanes[0]->slots.push_back(library.builtin("Trim"));
        engine.lanes[0]->slots.push_back(library.builtin("Warmth"));
    }
    const auto edited = engine.session();
    const auto metadata = initial["factoryPreset"]["description"].toString();
    check("edited empty-rack fixture retains its original template but owns two actual machines", loaded
        && engine.lanes[0]->slots.size() == 2 && metadata.isNotEmpty()
        && edited["factoryPreset"]["description"].toString() == metadata && !engine.device && !engine.running);
    SystemControlView view(false, false, false); view.stopTimer(); view.preferencesFile = {};
    view.stateRoot = evidence.getChildFile("isolated-routes"); view.setSize(1040, 720);
    view.session = evidence.getChildFile("edited-empty.aura");
    const bool written = !view.session.exists() && view.session.replaceWithText(juce::JSON::toString(edited));
    const auto sourceBytes = view.session.loadFileAsString();
    view.updateSessionTitle(edited); view.updateControls();
    const auto tip = view.programmeReadout.getTooltip();
    check("the edited factory rack no longer presents an empty rack title; the source preset keeps its name",
        view.programmeReadout.data().title == juce::String::fromUTF8("自定义组合")
        && view.sessionLabel.getText() == initial["name"].toString() && view.session.loadFileAsString() == sourceBytes);
    {
        auto personal = edited.clone();
        personal.getDynamicObject()->setProperty("name", juce::String::fromUTF8("夜听"));
        view.updateSessionTitle(personal); view.updateControls();
        check("a user title takes precedence over the empty factory template",
            view.programmeReadout.data().title == juce::String::fromUTF8("夜听"));
        auto direct = edited.clone();
        direct.getDynamicObject()->removeProperty("factoryPreset");
        direct.getDynamicObject()->setProperty("name", juce::String::fromUTF8("直通"));
        const auto directFile = evidence.getChildFile("reopened-listening.aura");
        const bool saved = !directFile.exists() && directFile.replaceWithText(juce::JSON::toString(direct));
        if (saved)
        {
            const auto bytes = directFile.loadFileAsString();
            const juce::ScopedValueSetter<juce::File> path(view.session, directFile);
            view.updateSessionTitle({}, false); view.updateControls();
            check("after reload the direct preset name cannot be mistaken for an empty signal path",
                view.programmeReadout.data().title == juce::String::fromUTF8("自定义组合")
                && view.programmeReadout.getTooltip().contains(juce::String::fromUTF8("原预设名  直通"))
                && view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色"))
                && view.sessionLabel.getText() == juce::String::fromUTF8("直通") && directFile.loadFileAsString() == bytes);
            ProcessGraph empty; empty.renameSession(juce::String::fromUTF8("直通"));
            empty.setRoutingConnections({{"INPUT",0,"OUTPUT",0,0},{"INPUT",1,"OUTPUT",1,0}});
            view.updateSessionTitle(empty.session(), false); view.updateControls();
            check("when the final machine is removed the straight through name remains exact",
                view.programmeReadout.data().title == juce::String::fromUTF8("直通") && view.programmeReadout.data().rows.empty()
                && view.programmeReadout.data().sourcePresetName.isEmpty()
                && !view.programmeReadout.getTooltip().contains(juce::String::fromUTF8("原预设名")));
        }
        else check("write the direct listening reload fixture", false);
        view.updateSessionTitle(edited); view.updateControls();
    }
    check("current hover describes the actual two machines and excludes the historical empty-rack claim", written
        && tip.contains("2") && tip.contains(juce::String::fromUTF8("音量")) && tip.contains(juce::String::fromUTF8("温暖染色")) && !tip.contains(metadata)
        && !view.programmeReadout.getText().contains(metadata)
        && view.programmeReadout.getText().contains(juce::String::fromUTF8("音量"))
        && view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色")));
    {
        auto named = edited.clone(); auto slots = named["lanes"][0]["slots"];
        slots[0].getDynamicObject()->setProperty("displayName", juce::String::fromUTF8("夜听音量"));
        slots[1].getDynamicObject()->setProperty("displayName", "Warmth"); // A user label must not be translated.
        const auto unchanged = juce::JSON::toString(named);
        view.updateSessionTitle(named); view.updateControls();
        check("main saved inventory honours actual user labels even when a label equals an internal name",
            view.programmeReadout.getText().contains(juce::String::fromUTF8("夜听音量"))
            && view.programmeReadout.getText().contains("Warmth")
            && !view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色")));
        check("reading renamed machines preserves the complete supplied document and original file",
            juce::JSON::toString(named) == unchanged && view.session.loadFileAsString() == sourceBytes && !engine.running);
        slots[0].getDynamicObject()->setProperty("displayName", juce::String::repeatedString("x", 81));
        slots[1].getDynamicObject()->setProperty("displayName", " \r\n\t ");
        view.updateSessionTitle(named); view.updateControls();
        check("invalid or blank user labels fall back to the same builtin names used by the rack",
            view.programmeReadout.getText().contains(juce::String::fromUTF8("音量"))
            && view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色"))
            && !view.programmeReadout.getText().contains(juce::String::repeatedString("x", 81)));
        auto external = edited.clone(); auto slot = external["lanes"][0]["slots"][1];
        slot.getDynamicObject()->setProperty("builtin", "external-provider");
        juce::PluginDescription descriptor; descriptor.name = "Warmth"; descriptor.pluginFormatName = "VST3";
        slot.getDynamicObject()->setProperty("description", descriptor.createXml()->toString());
        view.updateSessionTitle(external); view.updateControls();
        check("a provider machine named Warmth retains its own name rather than receiving a builtin alias",
            view.programmeReadout.getText().contains("Warmth")
            && !view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色")));
        view.updateSessionTitle(edited); view.updateControls();
        check("browsing names returns to the original current inventory without saving or starting",
            view.session.loadFileAsString() == sourceBytes && !view.ownsRoute() && !view.ownsAuthoring()
            && !view.programmeReadout.getText().contains("Warmth")
            && view.programmeReadout.getText().contains(juce::String::fromUTF8("温暖染色")));
    }
    bool originAvailable = false;
    const auto originMenu = view.sessionMenu(true);
    juce::PopupMenu::MenuItemIterator menu(originMenu, true);
    while (menu.next()) if (menu.getItem().itemID == 9) originAvailable = menu.getItem().isEnabled;
    check("original metadata remains available as an explicitly labelled preset-origin action", originAvailable
        && view.presetOriginText().contains(metadata)
        && view.sessionLabel.getText().isNotEmpty() && view.presetOriginText().contains(view.sessionLabel.getText())
        && view.presetOriginText().contains(juce::String::fromUTF8("当前机器与参数可能已经改变"))
        && view.savedProgramme.presetDetail == metadata);
    const auto preferences = juce::JSON::toString(view.preferences());
    view.sessionMenuSelection(true)(9); // No showing owner: no orphan dialog.
    check("read-only origin action without a showing owner never changes the sound or creates an orphan window",
        !juce::Component::getCurrentlyModalComponent() && !view.ownsRoute() && !view.ownsAuthoring()
        && preferences == juce::JSON::toString(view.preferences()) && view.session.loadFileAsString() == sourceBytes);
    const auto selected = view.session; auto stale = view.sessionMenuSelection(true);
    view.session = evidence.getChildFile("later-selection.aura"); stale(9);
    check("an old origin menu refuses a different selected sound", !juce::Component::getCurrentlyModalComponent()
        && view.notice.contains(juce::String::fromUTF8("当前声音已变化")) && !view.ownsRoute());
    view.session = selected;
    {
        ProgrammeReadout screen;
        screen.setVisible(true); // JUCE hit testing excludes hidden roots.
        screen.onSearch = [](uint64_t) {};
        screen.onDraftSearch = [] {};
        ProgrammeReadout::Data stopped;
        stopped.draftSearch = true;
        screen.update(stopped);
        bool clear = true;
        for (const int width : {330, 410, 610, 948})
        {
            screen.setSize(width, 86);
            auto* key = screen.findChildWithID("programme-find");
            clear &= key && key->isVisible() && key->getRight() < width - 130 && key->getHeight() >= 32
                && screen.getLocalBounds().contains(key->getBounds()) && screen.offersFirstEffect();
        }
        check("empty desk offers a separate listening search without covering Add", clear);
        stopped.source = ProgrammeReadout::Source::draft;
        screen.update(stopped);
        check("returning to a draft withdraws the create-from-listening target",
              !screen.findChildWithID("programme-find") && !screen.data().draftSearch);
        stopped.source = ProgrammeReadout::Source::saved;
        stopped.firstEffectAvailable = true;
        screen.update(stopped);
        check("a saved direct pair keeps the same listening entry", screen.findChildWithID("programme-find")
            && screen.data().draftSearch && screen.offersFirstEffect());
        stopped.firstEffectAvailable = false;
        stopped.singleSavedBuiltin = "intuitive-voicing";
        stopped.rows = {{"OUTPUT", {{"Voicing", true}}}};
        screen.update(stopped);
        bool separate = true;
        for (const int width : {330, 380, 410, 510, 610, 948})
        {
            screen.setSize(width, 86);
            auto* key = screen.findChildWithID("programme-find");
            separate &= key && key->getX() >= 148 && key->getRight() <= width - 142
                && key->getWidth() >= (width >= 410 ? 94 : 36) && !screen.offersFirstEffect()
                && screen.actionCaption() == juce::String::fromUTF8("调节效果");
        }
        check("locating a saved control leaves the name, bypass marker and main editing key separate", separate);
        auto editable = stopped;
        editable.rows.front().orderedOutput = true;
        editable.appendAtOutput = true;
        screen.onSavedAppend = [] {};
        screen.update(editable);
        screen.setAppendAvailable(true);
        const juce::Component::SafePointer<juce::Component> appendSaved(screen.findChildWithID("programme-append-saved"));
        const juce::Component::SafePointer<juce::Component> findSaved(screen.findChildWithID("programme-find"));
        bool distinct = true;
        for (const int width : {330, 380, 410, 510, 610, 948})
        {
            screen.setSize(width, 86);
            distinct &= appendSaved && findSaved && appendSaved->getX() == width - 130
                && findSaved->getX() >= 148 && findSaved->getRight() < appendSaved->getX()
                && screen.getComponentAt(appendSaved->getBounds().getCentre()) == appendSaved.getComponent()
                && screen.getComponentAt(findSaved->getBounds().getCentre()) == findSaved.getComponent()
                && screen.getComponentAt(65, 53) == &screen;
        }
        check("edit, find a fader and append remain distinct without replacing keys on resize", distinct);
        stopped.rows.front().machines.push_back({"Second", false});
        screen.update(stopped);
        check("an unverified path immediately drops the saved append key", !appendSaved);
        check("a second slot withdraws the unique saved destination", !screen.findChildWithID("programme-find")
            && !screen.data().draftSearch);
        auto serial = stopped;
        serial.singleSavedBuiltin.clear();
        auto& row = serial.rows.front();
        row.orderedOutput = true;
        row.machines.clear();
        const auto name = juce::String::fromUTF8("同名效果 · 长名称 Precision Compressor");
        for (int i = 0; i < 7; ++i)
            row.machines.push_back({name, i == 1, {}, "id-" + juce::String(i), "Warmth"});
        screen.onSavedEffect = [](juce::String) {};
        screen.update(serial);
        screen.setSize(948, 86);
        const juce::Component::SafePointer<juce::Component> firstSerial(screen.findChildWithID("programme-saved-0"));
        const juce::Component::SafePointer<juce::Component> serialSearch(screen.findChildWithID("programme-find"));
        bool contacts = true;
        for (const int width : {330, 410, 469, 610, 948})
        {
            screen.setSize(width, 86);
            auto* lookup = screen.findChildWithID("programme-find");
            contacts &= lookup && lookup->isVisible() && lookup->getTitle().contains("7")
                && lookup->getRight() <= width - 130 && lookup->getWidth() >= 36;
            int right = 0, count = 0;
            for (int i = 0; i < 7; ++i)
                if (auto* button = screen.findChildWithID("programme-saved-" + juce::String(i)))
                {
                    contacts &= i == count && button->isVisible() && button->getX() >= right
                        && button->getWidth() >= 106 && button->getHeight() >= 32
                        && button->getTitle().startsWith("0" + juce::String(i + 1))
                        && button->getTitle().contains(name)
                        && (button->getTitle().contains(juce::String::fromUTF8("已关闭")) == (i == 1));
                    right = button->getRight();
                    ++count;
                }
            contacts &= count >= 1 && count <= 4 && lookup && right < lookup->getX();
        }
        check("narrow saved chains keep numbered duplicate names and bypass separate from all seven effects", contacts);
        check("resizing retains the first serial editor and finder while hiding and revealing neighbours",
            firstSerial && serialSearch && firstSerial.getComponent() == screen.findChildWithID("programme-saved-0")
                && serialSearch.getComponent() == screen.findChildWithID("programme-find"));
        const juce::Component::SafePointer<juce::Component> oldKey(screen.findChildWithID("programme-saved-0"));
        const bool hadKey = oldKey != nullptr;
        row.machines.front().savedInstance = "replacement";
        screen.update(serial);
        check("same-name replacements retire old saved insert keys", hadKey && !oldKey
            && screen.findChildWithID("programme-saved-0"));
        auto parallel = serial;
        parallel.savedGroups = true;
        parallel.rows.clear();
        for (int i = 0; i < 4; ++i)
        {
            ProgrammeReadout::Row bank;
            bank.name = i < 2 ? "Glass" : name;
            bank.channelNumber = i + 1;
            bank.muted = i == 1;
            bank.machines.push_back(row.machines[size_t(i)]);
            if (!i) bank.machines.push_back(row.machines.back());
            parallel.rows.push_back(bank);
        }
        screen.onSavedStrip = [](juce::String, juce::Component&) {};
        screen.update(parallel);
        const juce::Component::SafePointer<juce::Component> firstBank(screen.findChildWithID("programme-strip-0"));
        const juce::Component::SafePointer<juce::Component> allBanks(screen.findChildWithID("programme-find"));
        bool separated = true;
        for (const int width : {330, 410, 469, 610, 948})
        {
            screen.setSize(width, 86);
            auto* lookup = screen.findChildWithID("programme-find");
            auto* first = screen.findChildWithID("programme-strip-0");
            separated &= lookup && first && lookup->getTitle().contains("5") && first->getTitle().contains("Glass")
                && first->getTitle().contains(juce::String::fromUTF8("2 台效果器"))
                && !screen.findChildWithID("programme-saved-0");
            int right = 0;
            for (int i = 0; i < 4; ++i)
                if (auto* button = screen.findChildWithID("programme-strip-" + juce::String(i)))
                {
                    separated &= i < 3 && button->getWidth() >= 124 && button->getX() >= right
                        && button->getTitle().contains(juce::String::fromUTF8("通道 ") + juce::String(i + 1))
                        && (i != 1 || button->getTitle().contains(juce::String::fromUTF8("静音")));
                    right = button->getRight();
                }
            separated &= lookup && right < lookup->getX() && lookup->getRight() <= width - 130;
        }
        check("parallel keys keep duplicated channel names distinct with global search even on narrow panels", separated);
        check("resizing a parallel bank retains the first channel and the same search control",
            firstBank && allBanks && firstBank.getComponent() == screen.findChildWithID("programme-strip-0")
                && allBanks.getComponent() == screen.findChildWithID("programme-find"));
        const juce::Component::SafePointer<juce::Component> lastStrip(screen.findChildWithID("programme-strip-1"));
        const bool hadStrip = lastStrip != nullptr;
        parallel.rows[1].machines.front().savedInstance = "other-instance";
        screen.update(parallel);
        check("projecting a replacement channel retires its old editor key",
            hadStrip && !lastStrip && screen.findChildWithID("programme-strip-1"));
        bool known = true;
        for (const auto& control : IntuitiveKernel::descriptors())
            known &= draftListeningTarget(control.id).id == control.id && draftListeningTarget(control.id).request.isEmpty();
        for (const auto& request : listeningRequests)
            for (const auto& phrase : juce::StringArray::fromTokens(juce::String::fromUTF8(request.phrases.data()), "|", {}))
                if (phrase.isNotEmpty())
                {
                    const auto destination = draftListeningTarget(phrase);
                    known &= destination.id == request.control && destination.request == phrase;
                }
        check("new drafts resolve only registered faders and canonical listening phrases", known
            && draftListeningTarget("Warmth").id.isEmpty() && draftListeningTarget("boomy bass!").id.isEmpty()
            && draftListeningTarget("unrecognised input").id.isEmpty() && draftListeningTarget("weight=0.75").id.isEmpty());
        screen.setSize(610, 86);
        ProgrammeReadout::Data direct;
        direct.source = ProgrammeReadout::Source::live;
        direct.directOutputPair = direct.firstEffectAvailable = true;
        direct.starterEpoch = 41;
        screen.update(direct);
        auto* find = screen.findChildWithID("programme-find");
        check("listening lookup shares the Add row without replacing its main action", find && find->isVisible()
            && find->getRight() < screen.getWidth() - 130 && screen.offersFirstEffect());
        direct.reference = true;
        screen.update(direct);
        check("the empty-rack shortcut withdraws with original-sound comparison",
            !screen.findChildWithID("programme-find") && !screen.data().starterEpoch);
        ListeningStart picker({});
        auto* query = dynamic_cast<juce::TextEditor*>(picker.findChildWithID("listening-start-query"));
        auto* list = dynamic_cast<juce::ListBox*>(picker.findChildWithID("listening-start-results"));
        auto* confirm = picker.findChildWithID("listening-start-add");
        auto* model = list ? list->getListBoxModel() : nullptr;
        check("common concerns do not preselect a change", query && model && confirm && model->getNumRows() == 6
            && list->getSelectedRow() < 0 && !confirm->isEnabled());
        if (query && model && confirm)
        {
            const auto lookup = [&](juce::String term) { query->setText(term, false); query->onTextChange(); };
            bool complete = true;
            for (const auto& topic : listeningTopics)
            {
                const auto names = juce::String::fromUTF8(topic.names.data());
                lookup(names.substring(1).upToFirstOccurrenceOf("|", false, false));
                complete &= model->getNumRows() == 3 && list->getSelectedRow() == -1 && !confirm->isEnabled();
                for (int i = 0; i < 3; ++i)
                    complete &= model->getNameForRow(i).contains(juce::String::fromUTF8(topic.questions[size_t(i)]));
            }
            check("all Chinese and English listening topics offer their distinct directions", complete);
            lookup("BOOMY bass!");
            check("an exact phrase previews the downward move before Add", confirm->isEnabled()
                && model->getNumRows() == 1 && model->getNameForRow(0).contains(juce::String::fromUTF8("下拉")));
            lookup("not boomy bass");
            check("a negated request cannot reuse a previous direction",
                !confirm->isEnabled() && model->getNumRows() == 0 && list->getSelectedRow() < 0);
        }
    }
    ProgrammeReadout compact; ProgrammeReadout::Data many;
    many.source = ProgrammeReadout::Source::saved; many.title = "Many machines"; many.status = "Saved";
    many.presetDetail = metadata;
    for (int lane = 0; lane < 9; ++lane)
    {
        ProgrammeReadout::Row row; row.name = "CH " + juce::String(lane + 1);
        row.muted = lane == 8; row.solo = lane == 7;
        for (int slot = 0; slot < 8; ++slot) row.machines.push_back({"Machine " + juce::String(lane * 8 + slot)
            + " " + juce::String::repeatedString("long", 60), lane == 8 && slot == 7});
        many.rows.push_back(std::move(row));
    }
    compact.update(many);
    check("large rack hover stays concise while accessibility preserves every current machine", compact.getTooltip().length() < 360
        && compact.getTooltip().contains("72") && compact.getTooltip().contains("68")
        && compact.getText().contains("Machine 71") && compact.data().presetDetail == metadata);
    check("states on machines beyond the hover preview remain visible in its aggregate", compact.getTooltip().contains(juce::String::fromUTF8("已关闭 1 台"))
        && compact.getTooltip().contains(juce::String::fromUTF8("静音 1 组"))
        && compact.getTooltip().contains(juce::String::fromUTF8("独听 1 组")));
    ProgrammeReadout::Data live; live.source = ProgrammeReadout::Source::live; live.title = "Live";
    live.status = "Confirmed"; live.latency = "DSP 12.00 ms"; live.latencyDetail = "Reported graph latency only"; live.reference = true;
    compact.update(live);
    check("live hover preserves confirmed DSP latency and reference listening state", compact.getTooltip().contains(live.latency)
        && compact.getTooltip().contains(juce::String::fromUTF8("原声对照"))
        && compact.getText().contains(live.latencyDetail));
    bool staleLatencyCleared = true;
    for (const auto source : {ProgrammeReadout::Source::saved, ProgrammeReadout::Source::waiting, ProgrammeReadout::Source::none})
    {
        auto stopped = live; stopped.source = source; stopped.reference = false; compact.update(stopped);
        staleLatencyCleared &= compact.data().latency.isEmpty() && compact.data().latencyDetail.isEmpty()
            && !compact.getTooltip().contains("12.00 ms") && !compact.getText().contains(live.latencyDetail);
    }
    check("non-live states never retain the previous graph latency", staleLatencyCleared);
    view.savedProgramme.presetDetail.clear(); bool absent = true;
    const auto noOrigin = view.sessionMenu(true); juce::PopupMenu::MenuItemIterator empty(noOrigin, true);
    while (empty.next()) absent &= empty.getItem().itemID != 9;
    check("sessions without origin metadata do not offer an empty action", absent && view.presetOriginText().isEmpty());
    {
        const auto dispatch=[]
        {const auto until=GetTickCount64()+30;MSG message{};while(GetTickCount64()<until)
            {if(PeekMessageW(&message,nullptr,0,0,PM_REMOVE)){if(message.message!=WM_QUIT){TranslateMessage(&message);DispatchMessageW(&message);}}else Sleep(1);}};
        {
            ProgrammeReadout::Data rack;
            rack.source = ProgrammeReadout::Source::saved;
            rack.draftSearch = true;
            rack.rows.emplace_back().orderedOutput = true;
            rack.title = juce::String::fromUTF8("夜间聆听");
            rack.status = juce::String::fromUTF8("已保存");
            rack.appendAtOutput = true;
            auto& devices = rack.rows.front().machines;
            const char* names[]{"均衡器", "温暖", "声场", "温暖", "动态", "声场", "温暖"};
            for (int i = 0; i < 7; ++i)
                devices.push_back({juce::String::fromUTF8(names[i]), i == 1, {}, "id-" + juce::String(i), "Warmth"});
            juce::String opened;
            int changes = 0;
            ProgrammeReadout home;
            home.setSimpleStart(true);
            home.setSize(658, 86);
            home.onDraftSearch = [&] { ++changes; };
            home.onSavedAppend = [&] { ++changes; };
            home.onSavedEffect = [&](juce::String id) { opened = id; };
            home.setAppendAvailable(true);
            home.update(rack);
            home.addToDesktop(juce::ComponentPeer::windowIsTemporary);
            home.setVisible(true);
            auto* rail = home.findChildWithID("programme-shelf");
            const auto window = [&] {
                return rail ? dynamic_cast<juce::Viewport*>(rail->findChildWithID("programme-window")) : nullptr;
            };
            auto* pane = window();
            auto* strip = pane ? pane->getViewedComponent() : nullptr;
            auto* first = strip ? strip->findChildWithID("programme-saved-0") : nullptr;
            juce::Component::SafePointer<juce::Component> last(strip ? strip->findChildWithID("programme-saved-6") : nullptr);
            auto* lookup = home.findChildWithID("programme-find");
            auto* add = home.findChildWithID("programme-append-saved");
            bool separateKeys = first && last && lookup && add && home.isShowing();
            if (separateKeys)
            {
                const auto picture = [&](juce::String file = {}) {
                    if (file.isEmpty()) file = "saved-shelf-" + juce::String(home.getWidth()) + ".png";
                    auto stream = evidence.getChildFile(file).createOutputStream();
                    auto screenImage = home.createComponentSnapshot(home.getLocalBounds(), true, 1.75f);
                    juce::Image image(juce::Image::RGB, screenImage.getWidth(), screenImage.getHeight(), true);
                    {
                        juce::Graphics g(image);
                        g.fillAll(juce::Colour(0xff0b0c0c));
                        g.drawImageAt(screenImage, 0, 0);
                    }
                    return stream && juce::PNGImageFormat().writeImageToStream(image, *stream);
                };
                const auto eventAt = [](juce::Component* item, float x, juce::ModifierKeys mods = {}, bool drag = false, float downX = 88.f) {
                    const auto now = juce::Time::getCurrentTime();
                    return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {x, 16}, mods,
                        0, 0, 0, 0, 0, item, item, now, {downX, 16}, now, 1, drag);
                };
                const auto hit = [&](juce::Component* item) {
                    return home.getComponentAt(home.getLocalPoint(item, item->getLocalBounds().getCentre())) == item;
                };
                const auto fixed = lookup->getBounds();
                const auto addBounds = add->getBounds();
                const int pitch = first->getWidth() + 8;
                const juce::MouseWheelDetails notch{0, -.2f, false, false, false};
                first->mouseWheelMove(eventAt(first, 60), notch);
                const bool started = pane->getViewPositionX() > 0;
                for (int i = 0; i < 12 && pane->getViewPositionX() != pitch; ++i) dispatch();
                check("wheel on a machine advances one insert; Find and Add stay put",
                    started && pane->getViewPositionX() == pitch && !hit(first) && hit(lookup) && hit(add)
                    && fixed == lookup->getBounds() && addBounds == add->getBounds() && picture());
                auto* second = strip->findChildWithID("programme-saved-1");
                if (!second) second = first;
                const auto down = eventAt(second, 88, juce::ModifierKeys::leftButtonModifier);
                const auto move = eventAt(second, 8, juce::ModifierKeys::leftButtonModifier, true);
                const auto up = eventAt(second, 8, {}, true);
                second->mouseDown(down); rail->mouseDown(down);
                second->mouseDrag(move); rail->mouseDrag(move);
                const bool followed = pane->getViewPositionX() == pitch + 80;
                second->mouseUp(up); rail->mouseUp(up);
                for (int i = 0; i < 12 && pane->getViewPositionX() != 2 * pitch; ++i) dispatch();
                check("drag follows the hand then docks without editing or changing the chain",
                    followed && pane->getViewPositionX() == 2 * pitch && opened.isEmpty() && !changes);
                first->keyPressed(juce::KeyPress(juce::KeyPress::endKey));
                const bool atLast = hit(last) && last->hasKeyboardFocus(false)
                    && pane->getViewArea().getRight() == strip->getWidth();
                last->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                dispatch();
                check("End and Space reveal and edit the last duplicate by identity", atLast && opened == "id-6");
                int capacity = 0;
                for (const int width : {330, 465, 470, 534, 538, 662, 802})
                {
                    home.setSize(width, 86);
                    separateKeys &= last && hit(last) && hit(add) && hit(lookup)
                        && last->getWidth() >= 106 && rail->getRight() < lookup->getX() && lookup->getRight() < add->getX();
                    const int slots = (pane->getViewWidth() + 8) / (last->getWidth() + 8);
                    separateKeys &= slots >= capacity;
                    capacity = slots;
                    if (width == 330) separateKeys &= picture();
                }
                home.setSize(948, 86);
                separateKeys &= !home.findChildWithID("programme-shelf") && !lookup->isVisible()
                    && last && last->getParentComponent() == &home && last->hasKeyboardFocus(false)
                    && hit(last) && hit(add) && picture();
                home.setSize(658, 86);
                rail = home.findChildWithID("programme-shelf");
                separateKeys &= rail && last && last->hasKeyboardFocus(false) && hit(last);
                auto draft = rack;
                draft.source = ProgrammeReadout::Source::draft;
                home.update(draft);
                home.update(rack);
                rail = home.findChildWithID("programme-shelf");
                pane = window();
                strip = pane ? pane->getViewedComponent() : nullptr;
                last = strip ? strip->findChildWithID("programme-saved-6") : nullptr;
                check("returning from a draft resumes on the machine just edited", last && hit(last));
                opened.clear();
                if (last) last->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                std::swap(devices[3], devices[6]);
                home.update(rack);
                dispatch();
                check("reorder discards a queued press even on a visually identical last insert",
                    !last && opened.isEmpty() && !changes);
                if (auto* append = home.findChildWithID("programme-append-saved"))
                    append->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                dispatch();
                home.update(draft);
                devices.push_back({devices[3].name, false, {}, "id-7", "Warmth"});
                home.update(rack);
                rail = home.findChildWithID("programme-shelf");
                pane = window();
                strip = pane ? pane->getViewedComponent() : nullptr;
                auto* tail = strip ? strip->findChildWithID("programme-saved-7") : nullptr;
                check("a confirmed append reveals its new slot without opening it", changes == 1 && tail && hit(tail) && opened.isEmpty());
                const auto behind = [&] {
                    rail = home.findChildWithID("programme-shelf");
                    pane = window();
                    strip = pane ? pane->getViewedComponent() : nullptr;
                    return strip != nullptr;
                };
                if (auto* append = home.findChildWithID("programme-append-saved"))
                    append->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                dispatch();
                home.update(draft);
                for (auto& device : devices) device.savedInstance = "other-" + device.savedInstance;
                home.update(rack);
                check("changing presets during Add never scrolls an unrelated chain to its tail",
                    behind() && !pane->getViewPositionX() && changes == 2);

                int toggles = 0, edits = 0;
                ProgrammeReadout::Target switched, editedTarget;
                rack.source = ProgrammeReadout::Source::live;
                rack.chooseLiveEffect = true;
                rack.effectEpoch = 17;
                rack.lastEffect = {0, 7};
                rack.status = juce::String::fromUTF8("运行中");
                rack.rows.front().routed = true;
                for (int i = 0; i < int(devices.size()); ++i) devices[size_t(i)].target = {0, i};
                home.onSearch = [&](uint64_t epoch) { if (epoch == 17) ++changes; };
                home.onEffect = [&](uint64_t epoch, ProgrammeReadout::Target target) {
                    if (epoch == 17) { ++edits; editedTarget = target; }
                };
                home.onBypass = [&](uint64_t epoch, ProgrammeReadout::Target target, bool bypass) {
                    if (epoch == 17 && bypass) { ++toggles; switched = target; }
                };
                home.update(rack);
                const bool running = behind();
                const auto contact = [&](juce::String id) {
                    return dynamic_cast<ProgrammeButton*>(strip ? strip->findChildWithID("programme-" + id) : nullptr);
                };
                auto* machine7 = contact("effect-0-6");
                auto* machine8 = contact("effect-0-7");
                auto* power7 = contact("power-0-6");
                auto* power8 = contact("power-0-7");
                auto* findLive = home.findChildWithID("programme-find");
                auto* addLive = home.findChildWithID("programme-append-output");
                const bool controls = running && machine7 && machine8 && power7 && power8 && findLive && addLive;
                check("long serial playback resumes with last editor and full adjacent switch", controls
                    && hit(machine8) && hit(power8) && hit(addLive) && hit(findLive)
                    && machine8->getRight() == power8->getX() && power8->getRight() == pane->getViewArea().getRight());
                if (controls)
                {
                    check("live slot strip render", picture("shelf-playing.png"));
                    power7->grabKeyboardFocus();
                    pane->setViewPosition(0, 0);
                    const bool outside = !hit(power7);
                    power7->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                    dispatch();
                    check("Space on a scrolled-away switch first brings the full machine back without sound changes",
                        outside && hit(power7) && hit(machine7) && !toggles);
                    power8->keyPressed(juce::KeyPress(juce::KeyPress::endKey));
                    machine8->grabKeyboardFocus();
                    machine8->keyPressed(juce::KeyPress(juce::KeyPress::leftKey));
                    const bool sameRole = machine7->hasKeyboardFocus(false);
                    machine7->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                    dispatch();
                    const auto press = eventAt(power7, 14, juce::ModifierKeys::leftButtonModifier, false, 14);
                    const auto drag = eventAt(power7, 106, juce::ModifierKeys::leftButtonModifier, true, 14);
                    const auto release = eventAt(power7, 14, {}, true, 14);
                    const int offset = pane->getViewPositionX();
                    power7->mouseDown(press); rail->mouseDown(press);
                    power7->mouseDrag(drag); rail->mouseDrag(drag);
                    const bool moved = pane->getViewPositionX() < offset;
                    power7->mouseUp(release); rail->mouseUp(release);
                    dispatch();
                    check("name navigation edits the right duplicate and dragging the lamp never bypasses it",
                        sameRole && edits == 1 && editedTarget == devices[6].target && moved && !toggles);
                    power7->keyPressed(juce::KeyPress(juce::KeyPress::endKey));
                    const bool pairVisible = power8->hasKeyboardFocus(false) && hit(power8) && hit(machine8);
                    power8->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
                    dispatch();
                    const bool requested = toggles == 1 && switched == devices[7].target && power8->getToggleState();
                    devices[7].bypassed = true;
                    home.update(rack);
                    check("acknowledgement changes only the paired lamp and keeps the shelf in position",
                        pairVisible && requested && power8 == contact("power-0-7") && !power8->getToggleState()
                        && power7->getToggleState() && hit(machine8) && hit(power8));
                    home.setPowerContext(true, false);
                    check("reference mode blocks the live switches", !power8->isEnabled() && !power7->isEnabled());
                    home.setPowerContext(false, false);
                    home.setSize(1100, 86);
                    const bool wide = !home.findChildWithID("programme-shelf")
                        && home.findChildWithID("programme-power-0-7") == power8 && hit(power8) && hit(machine8);
                    home.setSize(335, 86);
                    const bool narrow = behind() && power8 == contact("power-0-7") && hit(machine8) && hit(power8);
                    if (narrow) power7->triggerClick();
                    ++rack.effectEpoch;
                    home.update(rack);
                    dispatch();
                    check("one- and eight-key widths reuse contacts but a new graph drops queued switching",
                        wide && narrow && toggles == 1 && edits == 1);
                }
            }
            check("saved chains fit whole keys, retain focus across reparenting, and always expose Add", separateKeys);
            home.setVisible(false);
            home.removeFromDesktop();
        }
        ProgrammeReadout entry;entry.setSize(360,86);entry.setVisible(true);entry.update(many);
        int activations=0;entry.onClick=[&]{++activations;};
        const auto completeText=entry.getText(),description=entry.getDescription();
        entry.addToDesktop(0);auto* accessibility=entry.getAccessibilityHandler();
        check("programme entry is a native accessible button retaining every inventory machine",accessibility
            && accessibility->getRole()==juce::AccessibilityRole::button && completeText.contains("Machine 71")
            && description==completeText);
        entry.removeFromDesktop();
        const auto event=[&](juce::Point<float> point,juce::ModifierKeys mods,bool dragged=false)
        {const auto time=juce::Time::getCurrentTime();return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(),point,mods,
            0,0,0,0,0,&entry,&entry,time,{20,20},time,1,dragged);};
        const auto click=[&](juce::ModifierKeys down,juce::ModifierKeys up,juce::Point<float> release,bool dragged=false)
        {entry.mouseDown(event({20,20},down));entry.mouseUp(event(release,up,dragged));dispatch();};
        click(juce::ModifierKeys::leftButtonModifier,{}, {20,20});
        check("primary programme release activates exactly once",activations==1);
        entry.keyPressed(juce::KeyPress(juce::KeyPress::returnKey));dispatch();
        entry.keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));dispatch();
        check("programme entry supports native Return and bare Space",activations==3);
        const auto before=activations;
        click(juce::ModifierKeys::leftButtonModifier,{}, {30,20},true);
        click(juce::ModifierKeys::rightButtonModifier,{}, {20,20});
        click(juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier|juce::ModifierKeys::shiftModifier),{}, {20,20});
        click(juce::ModifierKeys::leftButtonModifier,juce::ModifierKeys::ctrlModifier, {20,20});
        click(juce::ModifierKeys::leftButtonModifier,{}, {500,20});
        const bool modified=!entry.keyPressed(juce::KeyPress(juce::KeyPress::returnKey,juce::ModifierKeys::ctrlModifier,0));dispatch();
        check("drag right modifier outside and modified keyboard gestures do not enter the cabinet",modified && activations==before);
        for(const auto rejected:{juce::ModifierKeys(juce::ModifierKeys::rightButtonModifier),
            juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier|juce::ModifierKeys::shiftModifier)})
        {entry.mouseDown(event({20,20},rejected));entry.mouseDrag(event({21,20},rejected));entry.mouseUp(event({21,20},{}));dispatch();}
        check("a rejected press cannot be resurrected by a subthreshold inherited drag",activations==before);
        entry.mouseDown(event({20,20},juce::ModifierKeys::leftButtonModifier));entry.focusLost(juce::Component::focusChangedDirectly);
        entry.mouseUp(event({20,20},{}));dispatch();
        entry.mouseDown(event({20,20},juce::ModifierKeys::leftButtonModifier));entry.setNavigationAvailable(false);entry.setNavigationAvailable(true);
        entry.mouseUp(event({20,20},{}));dispatch();
        entry.mouseDown(event({20,20},juce::ModifierKeys::leftButtonModifier));entry.setVisible(false);entry.setVisible(true);
        entry.mouseUp(event({20,20},{}));dispatch();
        check("focus loss disable and hiding cancel the original press before a late release",activations==before);
        entry.setNavigationAvailable(false);entry.keyPressed(juce::KeyPress(juce::KeyPress::returnKey));entry.keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));dispatch();
        check("unavailable programme entry remains legible and cannot activate",activations==before && entry.getText()==completeText
            && entry.getDescription()==description && entry.data()==many);
        entry.setNavigationAvailable(true);
        check("re-enabling the entry restores its cue without changing inventory",entry.isEnabled() && entry.getText()==completeText
            && entry.getTooltip().contains(juce::String::fromUTF8("打开效果架")));
        const auto snapshot = [&] { return entry.createComponentSnapshot({0, 38, entry.getWidth(), 22}); };
        const auto samePixels = [](const juce::Image& first, const juce::Image& second)
        {
            if (!first.isValid() || !second.isValid() || first.getBounds() != second.getBounds()) return false;
            for (int y = 0; y < first.getHeight(); ++y)
                for (int x = 0; x < first.getWidth(); ++x)
                    if (first.getPixelAt(x, y) != second.getPixelAt(x, y)) return false;
            return true;
        };
        const auto originalSummary = snapshot();
        auto reordered = many;
        std::reverse(reordered.rows.front().machines.begin(), reordered.rows.front().machines.end());
        entry.update(reordered);
        const bool orderIndependent = samePixels(originalSummary, snapshot()) && entry.getText() != completeText;
        reordered.rows.back().machines.back().bypassed = false;
        entry.update(reordered);
        check("front panel shows bypass changes but never suggests a processing order from inventory",
            orderIndependent && !samePixels(originalSummary, snapshot()));
        auto one = live;
        one.source = ProgrammeReadout::Source::saved;
        one.rows = {{"MASTER", {{juce::String::fromUTF8("温暖染色"), false}}, true}};
        entry.setSize(220, 86);
        entry.update(one);
        const auto warmth = snapshot();
        one.rows.front().machines.front().name = juce::String::repeatedString("Very long plugin name ", 8);
        entry.update(one);
        const auto named = snapshot();
        one.rows.front().machines.front().bypassed = true;
        entry.update(one);
        const auto bypassed = snapshot();
        check("the single-effect display paints its actual name and keeps bypass visible beside a long name",
            !samePixels(warmth, named) && !samePixels(named.getClippedImage({162, 0, 58, 22}),
                bypassed.getClippedImage({162, 0, 58, 22})));
        {
            auto keys = live;
            keys.chooseLiveEffect = true;
            keys.effectEpoch = 22;
            keys.resumeLiveEffect = "Last";
            keys.lastEffect = {2, 1};
            keys.rows = {{"A", {{"EQ", false, {0, 0}}, {"Meter", false, {0, 1}}}},
                         {"B", {{"EQ", true, {1, 0}}, {"Space", false, {1, 1}}}},
                         {"C", {{"Tone", false, {2, 0}}, {"Last", true, {2, 1}}}}};
            entry.setNavigationAvailable(true);
            entry.update(keys);
            bool fits = true;
            for (int width : {220, 329, 330, 390, 560, 800})
            {
                entry.setSize(width, 86);
                auto* last = entry.findChildWithID("programme-effect-2-1");
                auto* more = entry.findChildWithID("programme-effects-more");
                fits &= last && last->getTitle().contains("Last") && last->getTitle().contains(juce::String::fromUTF8("已关闭"))
                    && more && entry.actionCaption() == juce::String::fromUTF8("继续调音");
                for (auto* key : entry.getChildren())
                {
                    fits &= entry.getLocalBounds().contains(key->getBounds()) && key->getY() > 32 && key->getBottom() <= 61
                        && (width < 330 || key->getRight() <= width - 142);
                    for (auto* other : entry.getChildren())
                        if (key != other) fits &= !key->getBounds().intersects(other->getBounds());
                }
            }
            check("compact effect keys keep the last plugin and overflow off the resume key and timing line", fits);
            entry.setSize(560, 86);
            // Real JUCE actions require a showing peer. Earlier inventory
            // checks intentionally detached this standalone component.
            entry.addToDesktop(0);
            check("effect actions exercise a showing native display", entry.isShowing());
            int calls = 0;
            ProgrammeReadout::Target target{};
            entry.onEffect = [&](uint64_t epoch, ProgrammeReadout::Target t) { if (epoch == keys.effectEpoch) { ++calls; target = t; } };
            auto* firstKey = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-effect-0-0"));
            const bool queued = firstKey && firstKey->isShowing();
            if (queued) firstKey->triggerClick();
            ++keys.effectEpoch;
            entry.update(keys);
            dispatch();
            check("an old queued click cannot open a replacement in the same slot", queued && !calls);
            firstKey = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-effect-0-0"));
            if (firstKey) firstKey->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
            dispatch();
            check("keyboard opens the named slot independently of the remembered effect", calls == 1 && target.lane == 0 && target.slot == 0);
            if (auto* more = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-effects-more"))) more->triggerClick();
            dispatch();
            check("overflow invokes the complete chooser despite the resume action", calls == 2 && target.lane < 0);
            keys.appendAtOutput = true;
            entry.update(keys);
            int appended = 0;
            entry.onAppend = [&](uint64_t epoch) { if (epoch == keys.effectEpoch) ++appended; };
            bool distinct = true;
            for (int width : {220, 329, 330, 390, 442, 560, 760})
            {
                entry.setSize(width, 86);
                // The native peer can round the requested width up one
                // logical pixel. Hit testing uses the actual peer extent.
                const auto actualWidth = entry.getWidth();
                auto* plus = entry.findChildWithID("programme-append-output");
                distinct &= plus && plus->isShowing() && !plus->isEnabled()
                    && plus->getTitle().contains(juce::String::fromUTF8("输出"))
                    && entry.findChildWithID("programme-effects-more") && entry.findChildWithID("programme-effect-2-1");
                for (auto* a : entry.getChildren())
                {
                    distinct &= entry.getLocalBounds().contains(a->getBounds()) && a->getY() > 32 && a->getBottom() <= 61
                        && (actualWidth < 330 || a->getRight() <= actualWidth - 142);
                    for (auto* b : entry.getChildren())
                        if (a != b) distinct &= !a->getBounds().intersects(b->getBounds());
                }
            }
            check("output insertion has a separate hit target from More and the resumed plugin", distinct);
            {
                auto four = keys;
                four.rows.erase(four.rows.begin() + 1);
                // A native peer can round 617 logical pixels up to 618 at
                // fractional DPI. Exercise the exact cutoff without that peer.
                ProgrammeReadout boundary;
                boundary.update(four);
                boundary.setSize(617, 86);
                const bool narrow = boundary.findChildWithID("programme-effects-more") != nullptr;
                boundary.setSize(618, 86);
                bool direct = !boundary.findChildWithID("programme-effects-more")
                    && boundary.findChildWithID("programme-effect-2-1");
                entry.update(four);
                for (const int w : {618, 634, 648, 682})
                {
                    entry.setSize(w, 86);
                    auto* plus = entry.findChildWithID("programme-append-output");
                    direct &= !entry.findChildWithID("programme-effects-more") && plus && plus->getWidth() >= 36
                        && entry.getComponentAt(plus->getBounds().getCentre()) == plus;
                    for (auto address : {"0-0", "0-1", "2-0", "2-1"})
                    {
                        auto* name = entry.findChildWithID(juce::String("programme-effect-") + address);
                        auto* power = entry.findChildWithID(juce::String("programme-power-") + address);
                        direct &= plus && name && power && name->getWidth() >= 76 && power->getWidth() >= 28
                            && name->getRight() == power->getX() && power->getRight() < plus->getX()
                            && entry.getComponentAt(name->getBounds().getCentre()) == name;
                    }
                }
                check("four direct effect keys fit by compacting only the add caption before falling back to More", narrow && direct);
                // The last editor jumps from fourth to second while the
                // third one disappears. Only the surviving pair may act.
                auto previousOpen = std::move(entry.onEffect);
                auto previousToggle = std::move(entry.onBypass);
                four.reference = false;
                entry.update(four);
                int opened = 0, toggled = 0;
                const auto lastTarget = four.lastEffect;
                entry.onEffect = [&](uint64_t epoch, ProgrammeReadout::Target t)
                { opened += epoch == four.effectEpoch && t == lastTarget ? 1 : 100; };
                entry.onBypass = [&](uint64_t epoch, ProgrammeReadout::Target t, bool bypass)
                { toggled += epoch == four.effectEpoch && t == lastTarget && !bypass ? 1 : 100; };
                const auto keyAt = [&](const char* id)
                { return juce::Component::SafePointer<ProgrammeButton>(dynamic_cast<ProgrammeButton*>(entry.findChildWithID(id))); };
                auto recentName = keyAt("programme-effect-2-1"), recentSwitch = keyAt("programme-power-2-1");
                auto hidden = keyAt("programme-effect-2-0"), add = keyAt("programme-append-output");
                const bool complete = recentName && recentSwitch && recentSwitch->isEnabled() && hidden && add;
                if (complete) { hidden->triggerClick(); recentName->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey)); }
                entry.setSize(554, 86);
                dispatch();
                check("resizing follows the resumed processor and cancels a queued hit on the hidden neighbour",
                      complete && !hidden && opened == 1 && recentName && recentSwitch && add
                      && recentName->getRight() == recentSwitch->getX() && entry.findChildWithID("programme-effects-more")
                      && entry.getComponentAt(recentName->getBounds().getCentre()) == recentName.getComponent());
                if (recentSwitch) recentSwitch->triggerClick();
                entry.setSize(682, 86);
                dispatch();
                check("a moving live power key keeps its target and waits for the worker lamp",
                      toggled == 1 && opened == 1 && recentName && recentSwitch && !recentSwitch->getToggleState()
                      && recentName->getRight() == recentSwitch->getX() && add
                      && !entry.findChildWithID("programme-effects-more") && entry.findChildWithID("programme-effect-2-0"));
                entry.onEffect = std::move(previousOpen);
                entry.onBypass = std::move(previousToggle);
                entry.setSize(760, 86);
                entry.update(keys);
                check("a replacement inventory retires retained controls even at the same slot address",
                      !recentName && !recentSwitch && !add);
            }
            entry.setAppendAvailable(true);
            if (auto* plus = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-append-output")))
                plus->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
            dispatch();
            check("the append key opens only output insertion", appended == 1 && calls == 2);
            if (auto* plus = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-append-output"))) plus->triggerClick();
            entry.setAppendAvailable(false);
            dispatch();
            check("locking output insertion rejects a queued press", appended == 1);
            int searches = 0;
            entry.onSearch = [&](uint64_t epoch) { if (epoch == keys.effectEpoch) ++searches; };
            entry.onTiming = [](juce::Component&) {};
            ProgrammeReadout exact;
            exact.onSearch = entry.onSearch;
            exact.onTiming = entry.onTiming;
            exact.update(keys);
            for (const auto width : {220, 329, 330, 442, 618, 760})
            {
                entry.setSize(width, 86);
                exact.setSize(width, 86);
                const auto fitsSearch = [](ProgrammeReadout& readout)
                {
                    auto* find = readout.findChildWithID("programme-find");
                    if (!find || find != &readout.searchAnchor() || find->getWidth() < 28 || find->getHeight() < 24
                        || find->getRight() != readout.getWidth() || !readout.findChildWithID("programme-append-output")
                        || !readout.findChildWithID("programme-effect-2-1")) return false;
                    for (auto* key : readout.getChildren())
                        if (find != key && find->getBounds().intersects(key->getBounds())) return false;
                    return true;
                };
                auto& find = entry.searchAnchor();
                const auto description = "separate search and resume targets at " + juce::String(width)
                    + " px, peer " + juce::String(entry.getWidth()) + " px, find " + find.getBounds().toString();
                check(description.toRawUTF8(), exact.getWidth() == width && fitsSearch(exact) && fitsSearch(entry)
                    && find.isShowing() && entry.getComponentAt(find.getBounds().getCentre()) == &find
                    && entry.getComponentAt(find.getX() - 30, find.getBounds().getCentreY()) == &entry);
            }
            if (auto* find = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-find")))
                find->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
            dispatch();
            check("space on find keeps resume and insertion independent", searches == 1 && calls == 2 && appended == 1);
            if (auto* find = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-find"))) find->triggerClick();
            ++keys.effectEpoch;
            entry.update(keys);
            dispatch();
            check("a queued search cannot jump to a replacement graph", searches == 1);
            entry.onTiming = {};
            entry.setSize(759, 86);
            int switches = 0;
            bool request = false;
            entry.onBypass = [&](uint64_t epoch, ProgrammeReadout::Target position, bool bypass)
            {
                if (epoch == keys.effectEpoch) { ++switches; target = position; request = bypass; }
            };
            const auto powerFor = [&](const juce::String& address)
            { return dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-power-" + address)); };
            auto* power = powerFor("2-1");
            juce::Component::SafePointer<ProgrammeButton> retained(power);
            auto* partner = entry.findChildWithID("programme-effect-2-1");
            check("the inherited whole-rack reference leaves the editor available but blocks the power key",
                keys.reference && power && !power->isEnabled() && partner && partner->isEnabled());
            keys.reference = false;
            entry.update(keys);
            const bool paired = retained && partner && partner->getRight() == power->getX()
                && power->getWidth() >= 26 && entry.getComponentAt(power->getBounds().getCentre()) == power
                && power->isEnabled() && !power->getToggleState()
                && power->getTitle().contains(juce::String::fromUTF8("开启 Last"));
            if (paired) power->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
            dispatch();
            check("power requests the exact resumed slot without lighting it or opening its editor",
                paired && retained && !power->getToggleState() && switches == 1 && !request && target == ProgrammeReadout::Target{2,1}
                && calls == 2 && appended == 1);
            keys.rows.back().machines.back().bypassed = false;
            entry.update(keys);
            check("worker confirmation relights the same power key without replacing the adjacent name",
                retained && power == powerFor("2-1") && power->getToggleState()
                && partner == entry.findChildWithID("programme-effect-2-1") && !partner->getTitle().contains(juce::String::fromUTF8("已关闭")));
            entry.setPowerContext(false, true);
            const bool warning = retained && power->getTooltip().contains(juce::String::fromUTF8("解除整链响度匹配"));
            if (retained) power->triggerClick();
            entry.setPowerContext(true, false);
            dispatch();
            check("comparison blocks a queued bypass but leaves the actual processing state and editor accessible",
                warning && retained && !power->isEnabled() && power->getToggleState() && partner->isEnabled() && switches == 1);
            entry.setPowerContext(false, false);
            if (retained) power->triggerClick();
            ++keys.effectEpoch;
            entry.update(keys);
            dispatch();
            check("worker replacement discards a queued bypass even at the same address", !retained && switches == 1);
            keys.chooseLiveEffect = false;
            keys.rows.resize(1); keys.rows[0].machines.resize(1);
            entry.update(keys);
            check("a single running effect keeps the append key without an extra picker",
                entry.getNumChildComponents() == 1 && entry.findChildWithID("programme-append-output"));
            keys.editSingleLiveEffect = true;
            entry.update(keys);
            if (auto* single = powerFor("0-0")) single->triggerClick();
            dispatch();
            check("a confirmed single effect exposes power separately from its editor and output insertion",
                switches == 2 && request && target == ProgrammeReadout::Target{0,0} && calls == 2 && appended == 1
                && entry.findChildWithID("programme-effect-0-0") && !entry.findChildWithID("programme-effects-more"));
            keys.singleStereoInsert = true;
            entry.setSize(618, 86);
            entry.update(keys);
            entry.setAppendAvailable(true);
            auto* next = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-append-output"));
            auto* current = entry.findChildWithID("programme-effect-0-0");
            check("one stereo machine keeps the same Add location with independent edit and bypass",
                  next && current && next->getBounds() == juce::Rectangle<int>{entry.getWidth() - 130, 41, 130, 36}
                  && entry.getComponentAt(next->getBounds().getCentre()) == next
                  && !next->getBounds().intersects(current->getBounds())
                  && entry.findChildWithID("programme-power-0-0") && !entry.findChildWithID("programme-find")
                  && &entry.searchAnchor() == &entry);
            auto* singlePower = powerFor("0-0");
            const auto addBounds = next ? next->getBounds() : juce::Rectangle<int>{};
            const auto nameBounds = current ? current->getBounds() : juce::Rectangle<int>{};
            const auto switchBounds = singlePower ? singlePower->getBounds() : juce::Rectangle<int>{};
            const bool labelled = singlePower && singlePower->getButtonText() == juce::String::fromUTF8("关闭此效果")
                && nameBounds.getWidth() == 178 && nameBounds.getRight() == switchBounds.getX()
                && entry.getComponentAt(switchBounds.getRight() - 12, switchBounds.getCentreY()) == singlePower;
            keys.rows.front().machines.front().bypassed = true;
            entry.update(keys);
            check("one switch includes the caption and changes action in place only on confirmation",
                labelled && powerFor("0-0") == singlePower && singlePower->getBounds() == switchBounds
                && singlePower->getButtonText() == juce::String::fromUTF8("开启此效果")
                && current && current == entry.findChildWithID("programme-effect-0-0") && current->getBounds() == nameBounds
                && next && next == entry.findChildWithID("programme-append-output") && next->getBounds() == addBounds);
            auto listening = keys;
            listening.hasListeningControls = true;
            listening.rows.front().machines.front().name = juce::String::fromUTF8("透明音色");
            entry.update(listening);
            auto* lookup = dynamic_cast<ProgrammeButton*>(entry.findChildWithID("programme-find"));
            auto* addListening = entry.findChildWithID("programme-append-output");
            auto* editListening = entry.findChildWithID("programme-effect-0-0");
            auto* powerListening = powerFor("0-0");
            const bool separate = lookup && addListening && editListening && powerListening
                && lookup->getWidth() >= 94 && entry.getComponentAt(lookup->getBounds().getCentre()) == lookup
                && lookup->getX() > switchBounds.getRight() && lookup->getRight() < addBounds.getX()
                && addListening->getBounds() == addBounds && editListening->getBounds() == nameBounds
                && powerListening->getBounds() == switchBounds;
            const int beforeLookup = searches;
            if (lookup) lookup->keyPressed(juce::KeyPress(juce::KeyPress::spaceKey));
            dispatch();
            auto shot = evidence.getChildFile("programme-find-voice.png").createOutputStream();
            check("a live listening effect gains labelled search without moving edit, power or Add",
                separate && searches == beforeLookup + 1 && shot && juce::PNGImageFormat().writeImageToStream(
                    entry.createComponentSnapshot(entry.getLocalBounds(), true, 1.75f), *shot));
            entry.setSize(365, 86);
            check("a narrow serial display keeps the original effect and Add ahead of the optional shortcut",
                !entry.findChildWithID("programme-find") && entry.findChildWithID("programme-append-output")
                && entry.findChildWithID("programme-effect-0-0") && powerFor("0-0"));
            entry.setSize(618, 86);
            keys.rows.front().machines.front().bypassed = false;
            keys.singleStereoInsert = false;
            entry.update(keys);
            check("custom wiring retains its output-specific action and search",
                  entry.findChildWithID("programme-find") && entry.findChildWithID("programme-append-output")
                  && entry.findChildWithID("programme-append-output")->getWidth() <= 100);
            auto pair = keys;
            pair.chooseLiveEffect = true;
            pair.editSingleLiveEffect = false;
            pair.rows.front().orderedOutput = true;
            pair.rows.front().machines.push_back({"EQ", false, {0, 1}});
            entry.update(pair);
            bool safePair = true;
            for (int width : {560, 618, 760})
            {
                entry.setSize(width, 86);
                auto* left = powerFor("0-0");
                auto* right = powerFor("0-1");
                auto* first = entry.findChildWithID("programme-effect-0-0");
                auto* second = entry.findChildWithID("programme-effect-0-1");
                auto* add = entry.findChildWithID("programme-append-output");
                const auto text = juce::String::fromUTF8(width == 618 ? "关闭" : "关闭此效果");
                safePair &= left && right && first && second && add
                    && left->getWidth() == right->getWidth() && first->getWidth() == 178 && second->getWidth() == 178
                    && first->getRight() == left->getX() && second->getRight() == right->getX()
                    && second->getX() - left->getRight() >= (width == 560 ? 6 : 10)
                    && right->getRight() < add->getX() && add->getX() == entry.getWidth() - 130
                    && (width == 560 ? left->getWidth() == 28 : left->getButtonText() == text && right->getButtonText() == text)
                    && entry.getComponentAt(right->getRight() - 12, right->getBounds().getCentreY()) == right;
            }
            check("paired power captions shrink together before consuming either name or the insertion target", safePair);
            if (auto* right = powerFor("0-1")) right->triggerClick();
            dispatch();
            check("the second switch targets only its slot even with duplicate names",
                  switches == 3 && request && target == ProgrammeReadout::Target{0,1} && calls == 2 && appended == 1);
            entry.setPowerContext(true, false);
            check("whole-chain comparison disables both labelled switches", powerFor("0-0") && powerFor("0-1")
                && !powerFor("0-0")->isEnabled() && !powerFor("0-1")->isEnabled());
            entry.setPowerContext(false, false);
            entry.onBypass = {};
            entry.onAppend = {};
            entry.onSearch = {};
            keys.source = ProgrammeReadout::Source::waiting; entry.update(keys);
            check("unconfirmed audio cannot leave any effect keys on the readout", !entry.getNumChildComponents());
            entry.onEffect = {};
            entry.removeFromDesktop();
        }
        bool images=true,sourceClaims=true;
        for(const auto source:{ProgrammeReadout::Source::none,ProgrammeReadout::Source::saved,ProgrammeReadout::Source::live,ProgrammeReadout::Source::waiting})
        {
            auto data=live;data.source=source;data.rows=many.rows;entry.update(data);
            sourceClaims &= source==ProgrammeReadout::Source::live || entry.data().latency.isEmpty();
            for(int width:{220,560})
            {
                entry.setSize(width,86);auto image=entry.createComponentSnapshot(entry.getLocalBounds(),true,1.5f);
                auto stream=evidence.getChildFile("programme-entry-"+juce::String(int(source))+"-"+juce::String(width)+".png").createOutputStream();
                images &= image.isValid() && stream && juce::PNGImageFormat().writeImageToStream(image,*stream);
            }
        }
        check("entry cue renders in narrow and main-width glass for every source without stale latency",images && sourceClaims);
        {
            auto page = std::make_unique<SystemControlView>(false);
            page->stopTimer();
            page->setSize(1130, 780);
            const auto hintSurvives = [&](auto layout)
            {
                layout();
                page->tooltips.displayTip(page->localPointToGlobal(juce::Point<int>{60, 80}), "signal");
                layout();
                const bool kept = page->tooltips.isVisible();
                page->tooltips.hideTip();
                return kept && !page->tooltips.isVisible();
            };
            check("rack refresh preserves an active hint until dismissed", hintSurvives([&]{ page->layoutLiveMixer(); }));
            check("inspection refresh preserves an active hint until dismissed", hintSurvives([&]{ page->layoutInspection(); }));
        }
        // This actual parent callback is held at the existing buffer-confirmation
        // gate, so the fixture never starts an ordinary authoring process/audio.
        view.tooltips.displayTip(view.localPointToGlobal(juce::Point<int>{60, 80}), "outgoing");
        view.tooltips.hideTip();
        view.liveMachinePrevious.setVisible(true);
        view.liveMachineNext.setVisible(true);
        view.liveMachineRail.setVisible(true);
        view.liveEditorLatency.setVisible(true);
        view.resized();
        check("system layout never revives a dismissed tooltip or leaves editor chrome over the wordmark",
            !view.tooltips.isVisible() && !view.liveMachinePrevious.isVisible() && !view.liveMachineNext.isVisible()
            && !view.liveMachineRail.isVisible() && !view.liveEditorLatency.isVisible()
            && view.start.isVisible() && view.feedback.isVisible() && view.listeningSetup.isVisible());
        view.bufferPreparing=true;view.updateControls();view.programmeReadout.onClick();
        check("main programme entry uses guarded Mixer navigation without starting audio",view.workspacePending
            && view.requestedWorkspace==Workspace::mixer && view.workspaceWait.isNotEmpty()
            && !view.ownsAuthoring() && !view.ownsRoute() && !view.controls.connected());
        view.requestedWorkspace=Workspace::mixer;view.updateControls();view.programmeReadout.onClick();
        check("a late programme activation cannot replace a pending Mixer request",view.workspacePending
            && view.requestedWorkspace==Workspace::mixer && !view.programmeReadout.isEnabled());
        view.workspacePending=false;view.workspaceWait.clear();
        bool busyKept=true;
        for(auto* pending:{&view.sessionExportPending,&view.sessionFilePending,&view.eqTextImportPending})
        {
            *pending=true;view.updateControls();view.programmeReadout.onClick();
            busyKept &= !view.programmeReadout.isEnabled() && !view.workspacePending && view.requestedWorkspace==Workspace::mixer;
            *pending=false;
        }
        check("active export file or EQ confirmation keeps the programme shortcut inert",busyKept);
        view.closing=true;view.updateControls();view.programmeReadout.onClick();
        check("closing cannot revive programme navigation",!view.programmeReadout.isEnabled() && !view.workspacePending);
        view.closing=false;view.bufferPreparing=false;view.updateControls();
        check("main entry does not cover sound selection or preset management",!view.programmeReadout.getBounds().intersects(view.sessionButton.getBounds())
            && !view.programmeReadout.getBounds().intersects(view.programmeActions.getBounds()));
        check("main programme entry source rendering writes without adopting a user session",view.screenshot(evidence.getChildFile("programme-entry-main-1040.png")).isEmpty()
            && !view.getPeer() && !view.ownsAuthoring());
    }
    check("readout and origin UI preserve original session bytes and device-free state", view.session.loadFileAsString() == sourceBytes
        && !engine.device && !engine.running && !view.route.snapshot().processId);
    auto* result = new juce::DynamicObject; result->setProperty("checks", checks); result->setProperty("count", checks.size()); result->setProperty("failed", failed);
    result->setProperty("scope", "Actual edited factory session, current readout and menu callbacks only; device-free parent. Origin dialog content is inspected separately in the ordinary window. No EQ import, audio or DWM FPS qualification.");
    return juce::var(result);
}
juce::var SystemControlView::programmeUsabilityChecks(const juce::File& evidence)
{
    juce::Array<juce::var> cases,eqImportDiagnostics,eqResponseProfile;int failed=0;
    const auto check=[&](const char* name,bool ok){auto* c=new juce::DynamicObject;c->setProperty("name",name);c->setProperty("passed",ok);cases.add(juce::var(c));failed+=!ok;};
    const auto pump=[](const std::function<bool()>& done){MSG m{};const auto end=GetTickCount64()+2500;while(!done()&&GetTickCount64()<end)
        if(PeekMessageW(&m,nullptr,0,0,PM_REMOVE)){if(m.message!=WM_QUIT){TranslateMessage(&m);DispatchMessageW(&m);}}else Sleep(1);return done();};
    const auto modal=[] {auto* c=juce::Component::getCurrentlyModalComponent();return c&&c->getName()=="menu";};
    const auto item=[](const juce::PopupMenu& menu,int id)->std::optional<bool>{juce::PopupMenu::MenuItemIterator i(menu,true);while(i.next())if(i.getItem().itemID==id)return i.getItem().isEnabled;return {};};
    {
        const juce::String text("Preamp: -3 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        const juce::String changed("Preamp: -4 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        const auto measure=[&](const char* name,const std::function<bool()>& action){
            const auto began=juce::Time::getMillisecondCounterHiRes();const bool valid=action();
            auto* row=new juce::DynamicObject;row->setProperty("name",name);
            row->setProperty("milliseconds",juce::Time::getMillisecondCounterHiRes()-began);row->setProperty("completed",valid);eqResponseProfile.add(juce::var(row));
        };
        measure("strict graphic parser",[&]{GraphicEqCurve curve;std::string error;return GraphicEqText::parse(text.toStdString(),curve,error);});
        measure("default plugin formats cold",[]{auto library=std::make_unique<PluginLibrary>();return true;});
        measure("default plugin formats warm",[]{auto library=std::make_unique<PluginLibrary>();return true;});
        measure("native graph construction",[]{auto graph=std::make_unique<ProcessGraph>();return true;});
        measure("graphic session construction",[&]{juce::String error;return makeEqTextSession(text.toStdString(),"Profile",error).isObject();});
        measure("parametric session construction",[]{juce::String error;return makeEqTextSession("Preamp: -3 dB\nFilter 1: ON PK Fc 1000 Hz Gain -2 dB Q 1.000\n","Profile",error).isObject();});
        auto preview=std::make_unique<EqTextFilePreview>();
        measure("graphic text preview",[&]{preview->previewText(text.toStdString(),"Profile");return preview->validText();});
        std::unique_ptr<EqTextPastePanel> paste;
        measure("paste panel construction",[&]{paste=std::make_unique<EqTextPastePanel>(text);return paste->getText()==text;});
        measure("actual editor text change",[&]{
            auto* editor=dynamic_cast<juce::TextEditor*>(paste->findChildWithID("eqPasteText"));if(!editor)return false;
            editor->setText(changed,true);auto drained=std::make_shared<bool>(false);juce::MessageManager::callAsync([drained]{*drained=true;});
            return pump([&]{return *drained;})&&paste->getText()==changed;
        });
        measure("actual linear phase button",[&]{auto* button=dynamic_cast<juce::Button*>(paste->findChildWithID("eqPasteLinear"));
            if(!button)return false;button->triggerClick();return pump([&]{return paste->isLinearPhase();});});
        bool accepted=false;paste->onAccept=[&](juce::String raw,GraphicEqDesign::PhaseMode phase){accepted=raw==changed&&phase==GraphicEqDesign::PhaseMode::linearPhase;};
        measure("actual apply revalidation",[&]{auto* button=dynamic_cast<juce::Button*>(paste->findChildWithID("eqPasteApply"));
            if(!button||!button->isEnabled())return false;button->triggerClick();return pump([&]{return accepted;});});
        const auto file=evidence.getChildFile("profile-eq-input.txt");
        measure("owned F text persistence",[&]{return !file.exists()&&file.replaceWithText(text);});
        measure("owned F file preview",[&]{preview->selectedFileChanged(file);return preview->validText();});
    }
    auto storage=std::make_unique<SystemControlView>(false);auto& v=*storage;v.stopTimer();v.setSize(1040,720);
    v.preferencesFile=evidence.getChildFile("fixture-settings.json");v.stateRoot=evidence.getChildFile("fixture-routes");
    v.endpoints={{L"ui-playback",L"Virtual playback"},{L"ui-dac",L"Listening DAC"}};
    v.source.clear(juce::dontSendNotification);v.source.addItem("Virtual playback",1);v.source.setSelectedId(1,juce::dontSendNotification);
    v.output.clear(juce::dontSendNotification);v.output.addItem("Listening DAC",2);v.output.setSelectedId(2,juce::dontSendNotification);
    v.rate.addItem("48000",48000);v.rate.setSelectedId(48000,juce::dontSendNotification);
    v.period.addItem("256",256);v.period.setSelectedId(256,juce::dontSendNotification);v.wiringPlaybackTarget="remember-this-target";
    int queries=0,starts=0;
    v.sharedInputQuery=[&](const std::wstring&,EndpointFlow,bool){++queries;return InputOptions{};};
    v.systemOutputReadyAction=[&]{++starts;};v.updateControls();v.resized();
    const auto routing=[&]{auto c=v.configuration().clone();c.getDynamicObject()->removeProperty("session");return juce::JSON::toString(c);};
    const auto beforeRouting=routing(),beforePrefs=juce::JSON::toString(v.preferences());
    auto selection=v.sessionMenu();auto management=v.sessionMenu(true);
    bool clean=true;for(int id=2;id<=8;++id)clean&=!item(selection,id).has_value();
    check("sound selector contains choices and open only",clean&&item(selection,1)==true&&item(selection,100)==true);
    check("management menu exposes stopped copy edit new and EQ imports",item(management,3)==false&&item(management,4)==true
        &&item(management,5)==false&&item(management,2)==true&&!item(management,100).has_value()&&!item(management,1).has_value());
    auto combined = v.sessionMenu(false, false, true);
    check("one home preset key contains both choosing and managing without covering the readout",
        !v.programmeActions.isVisible() && v.sessionButton.isVisible() && v.sessionButton.isEnabled()
        && !v.sessionButton.getBounds().intersects(v.programmeReadout.getBounds())
        && v.getLocalBounds().contains(v.sessionButton.getBounds()) && item(combined, 1) == true
        && item(combined, 100) == true && item(combined, 4) == true && item(combined, 2) == true);
    v.sessionButton.triggerClick();const bool mainMenu=pump(modal);if(mainMenu)juce::Component::getCurrentlyModalComponent()->exitModalState(0);
    auto drained=std::make_shared<bool>(false);juce::MessageManager::callAsync([drained]{*drained=true;});pump([&]{return *drained;});
    check("opening and cancelling sound selector changes no configuration or files",mainMenu&&beforePrefs==juce::JSON::toString(v.preferences())&&!v.preferencesFile.exists()&&!queries&&!starts);
    v.showSystemWiring();
    check("empty rack can prepare a direct path or choose a preset without starting audio",
        v.systemWiring && v.systemWiring->prepare.isEnabled() && v.systemWiring->choosePreset.isEnabled()
        && v.systemWiring->prepare.getButtonText() == juce::String::fromUTF8("检查接线")
        && v.session == juce::File{} && !v.route.snapshot().processId && !queries && !starts);
    // Exercise the native selectors, including the edges of their child labels.
    {
        const bool wasVisible = v.isVisible();
        v.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        v.setVisible(true);
        auto& wiring = *v.systemWiring;
        const auto preset = wiring.choosePreset.getBounds();
        const auto ownsFace = [&](juce::Component& key)
        {
            const auto box = key.getBounds().reduced(2);
            const auto owns = [&](juce::Point<int> point)
            {
                auto* hit = wiring.getComponentAt(point);
                return hit == &key || key.isParentOf(hit);
            };
            return key.isShowing() && key.isEnabled() && !box.isEmpty() && wiring.getLocalBounds().contains(key.getBounds())
                && owns(box.getCentre()) && owns(box.getTopLeft()) && owns(box.getBottomRight());
        };
        const auto singleRow = [&]
        {
            if (!wiring.usesSelectorRow() || wiring.chain.isVisible() || wiring.routeInput.isVisible()
                || wiring.routeOutput.isVisible() || wiring.routePlayback.isVisible()) return false;
            for (auto* a : wiring.getChildren()) if (a->isVisible())
            {
                if (a->getBounds().isEmpty() || !wiring.getLocalBounds().contains(a->getBounds())) return false;
                for (auto* b : wiring.getChildren())
                    if (b != a && b->isVisible() && a->getBounds().intersects(b->getBounds())) return false;
            }
            return ownsFace(wiring.choosePreset) && ownsFace(wiring.input) && ownsFace(wiring.physical)
                && wiring.input.getRight() < wiring.choosePreset.getX() && wiring.choosePreset.getRight() < wiring.physical.getX()
                && (!wiring.playback.isVisible() || (ownsFace(wiring.playback) && wiring.playback.getRight() < wiring.input.getX()))
                && wiring.getComponentAt(wiring.prepare.getBounds().getCentre()) == &wiring.prepare;
        };
        check("wiring preset control clears route and preparation hit targets",
            singleRow() && wiring.choosePreset.getButtonText().contains(juce::String::fromUTF8("直通")));
        auto* finding = cases.getReference(cases.size() - 1).getDynamicObject();
        finding->setProperty("presetHit", ownsFace(wiring.choosePreset));
        finding->setProperty("inputHit", ownsFace(wiring.input));
        finding->setProperty("outputHit", ownsFace(wiring.physical));
        finding->setProperty("prepareHit", wiring.getComponentAt(wiring.prepare.getBounds().getCentre()) == &wiring.prepare);
        finding->setProperty("presetBounds", preset.toString());
        finding->setProperty("selectorBounds", wiring.input.getBounds().getUnion(wiring.physical.getBounds()).toString());
        const auto original = v.getBounds();
        v.setSize(1040, 590);
        const bool compact = singleRow();
        v.setSize(1440, 900);
        const bool wide = singleRow();
        v.setBounds(original);
        check("compact and wide wiring keep one row of unobstructed choices without changing the route",
            compact && wide && singleRow() && routing() == beforeRouting && !queries && !starts);
        v.removeFromDesktop();
        v.setVisible(wasVisible);
    }
    v.systemWiring->choosePreset.triggerClick();const bool wiringMenu=pump(modal);
    if(wiringMenu)juce::Component::getCurrentlyModalComponent()->exitModalState(100);
    check("actual wiring selector adopts factory sound without returning to main",wiringMenu&&pump([&]{return v.session.existsAsFile();})
        &&v.inspection==Inspection::wiring&&v.systemWiring->prepare.isEnabled());
    check("choosing sound preserves route buffer and Windows playback intent",routing()==beforeRouting&&v.wiringPlaybackTarget=="remember-this-target"
        &&!queries&&!starts&&!v.route.snapshot().processId&&!v.defaultLease.active());
    juce::Array<juce::var> wiringHeader;
    bool headerReachable=true;
    for(auto* b:{&v.workspaceSystem,&v.workspaceNodes,&v.workspaceMixer,&v.signalButton,&v.soundSettings,&v.setupButton}) {
        auto* row=new juce::DynamicObject;row->setProperty("text",b->getButtonText());row->setProperty("bounds",b->getBounds().toString());
        row->setProperty("visible",b->isVisible());row->setProperty("alpha",b->getAlpha());wiringHeader.add(juce::var(row));
        headerReachable&=b->isVisible()&&b->getWidth()>0&&b->getHeight()>0&&v.getLocalBounds().contains(b->getBounds());
    }
    check("wiring selection keeps global workspaces and accessories inside the visible header",headerReachable);
    check("wiring chooser production render",v.screenshot(evidence.getChildFile("programme-wiring-1040.png")).isEmpty());
    const auto source=v.session;const auto sourceBytes=source.loadFileAsString();const auto sourceTime=source.getLastModificationTime();
    v.hideInspection();management=v.sessionMenu(true);
    check("stopped management exposes file copy instead of a live Save",item(management,3)==true&&!item(management,6).has_value());
    auto expired=v.sessionMenuSelection(true);v.session=evidence.getChildFile("different-sound.aura");expired(3);
    check("expired management never exports a different sound",!v.sessionExportPending&&!v.exportChooser
        &&v.notice.contains(juce::String::fromUTF8("当前声音已变化")));v.session=source;v.updateControls();
    auto blocked=v.sessionMenuSelection(false);v.bufferPreparing=true;blocked(101);v.bufferPreparing=false;
    check("selection callback refuses preparation begun after opening",v.session==source&&!v.graphEditing()&&!starts);
    v.sessionMenuSelection(false)(3);v.sessionMenuSelection(true)(100);
    check("selector and management callbacks cannot reinterpret each other's commands",v.session==source&&!v.exportChooser&&!v.sessionExportPending);
    check("main programme render",v.screenshot(evidence.getChildFile("programme-main-1040.png")).isEmpty());
    {
        constexpr int apoExportItem = 4098;
        const auto exports = evidence.getChildFile("APO exports");
        const auto saved = evidence.getChildFile(juce::String::fromUTF8("日常听音.aura"));
        juce::String rackError;
        auto rack = makeEqTextSession("Preamp: -3 dB\nFilter 1: ON PK Fc 1000 Hz Gain -2 dB Q 1.000\n",
            "APO export fixture", rackError);
        if (auto* master = rack["master"].getDynamicObject()) master->setProperty("gainDb", -9.0);
        check("stopped APO fixture writes a compatible saved preset",
            rackError.isEmpty() && rack.isObject() && saved.replaceWithText(juce::JSON::toString(rack)) && exports.createDirectory().wasOk());
        v.session = saved;
        check("APO export is in stopped preset management and stays out of the sound selector",
            item(v.sessionMenu(true), apoExportItem) == true && !item(v.sessionMenu(), apoExportItem).has_value());
        const auto expiredApo = v.sessionMenuSelection(true);
        v.session = source;
        expiredApo(apoExportItem);
        check("stale APO menu does not select a folder for a different preset", !v.exportChooser && !v.sessionExportPending);
        v.session = saved;
        const auto cancelled = v.apoProfileExportSelection();
        if (cancelled) cancelled({});
        if (cancelled) cancelled(exports);
        check("cancelled APO export ignores a late duplicate and creates no file",
            bool(cancelled) && !v.sessionExportPending && exports.findChildFiles(juce::File::findDirectories, false).isEmpty());

        const auto previous = exports.getChildFile(juce::String::fromUTF8("日常听音-APO"));
        const auto keep = previous.getChildFile("original.txt");
        const auto prepared = previous.createDirectory().wasOk() && keep.replaceWithText("previous export");
        const auto start = v.apoProfileExportSelection();
        if (start) start(exports);
        if (start) start(exports);
        const auto busy = v.sessionExportPending && !v.canClose();
        const auto finished = pump([&]{return !v.sessionExportPending;});
        auto profiles = exports.findChildFiles(juce::File::findDirectories, false);
        juce::File dest;
        for (const auto& directory : profiles)
            if (directory != previous) dest = directory;
        const auto manifest = dest == juce::File() ? juce::var()
            : juce::JSON::parse(dest.getChildFile("apo-profile.json").loadFileAsString());
        check("one background APO export preserves OUTPUT attenuation and existing folders",
            prepared && bool(start) && busy && finished && profiles.size() == 2 && keep.loadFileAsString() == "previous export"
            && manifest["sourceSha256"].toString() == juce::SHA256(saved).toHexString()
            && manifest["schema"] == juce::var(4)
            && std::abs(double(manifest["outputGainLinear"]) - double(juce::Decibels::decibelsToGain(-9.f))) < 1e-8
            && dest.getChildFile("eq-profile.eqp").getSize() == 60);

        auto invalid = rack.clone();
        invalid.getDynamicObject()->setProperty("protection", true);
        const auto unsupported = evidence.getChildFile("incompatible-apo.aura");
        const auto wroteInvalid = unsupported.replaceWithText(juce::JSON::toString(invalid));
        v.session = unsupported;
        const auto reject = v.apoProfileExportSelection();
        if (reject) reject(exports);
        check("unsupported APO settings give a Chinese remedy and leave no destination",
            wroteInvalid && bool(reject) && pump([&]{return !v.sessionExportPending;})
            && v.notice.contains(juce::String::fromUTF8("请设为 1× 处理"))
            && exports.findChildFiles(juce::File::findDirectories, false).size() == 2);
        check("APO changes neither Windows routing nor accepted audio state",
            routing() == beforeRouting && !starts && !v.route.snapshot().processId && !v.defaultLease.active());
        v.session = source;
        v.notice.clear();
        v.updateControls();
    }
    // A verified current-process control mapping, not a native audio worker.
    control::Mapping server;const std::wstring name=juce::String("Local\\ProgrammeMenu-"+juce::Uuid().toString()).toWideCharPointer();
    const bool attached=server.create(name,GetCurrentProcessId())&&v.controls.attachVerified(name,GetCurrentProcessId(),GetCurrentProcessId(),GetCurrentProcess());
    control::Reply reply{};reply.state.revision=1;reply.state.laneCount=1;
    if(attached){control::push(server.data->replies,reply);v.controls.poll();}
    v.observed.processId=GetCurrentProcessId();v.observed.ownerCreated=1;v.observed.cleanupComplete=false;v.observed.phase=RouteProcess::Phase::active;
    v.observed.routeStatus=juce::JSON::parse(R"({"phase":"running","workerGeneration":0})");v.updateControls();
    check("live save stays reachable even when route cannot switch presets",attached&&!v.sessionButton.isEnabled()
        &&!v.sessionButton.isVisible()&&v.programmeActions.isVisible()&&v.programmeActions.getBounds()==v.sessionButton.getBounds()
        &&v.programmeActions.isEnabled()&&item(v.sessionMenu(true),6)==true&&!item(v.sessionMenu(true),3).has_value());
    if (attached)
    {
        auto delayed = v.sessionMenuSelection(true);
        const bool expired = pump([&] { return !v.controls.current(); });
        v.notice.clear();
        delayed(6);
        const auto declined = [&]
        {
            control::Command unexpected{};
            return v.notice.contains(juce::String::fromUTF8("预设未保存"))
                && !v.sessionExportPending && !v.controls.savePending() && !v.liveSessionExport
                && !control::pop(server.data->commands, unexpected);
        };
        check("expired menu Save explains the refusal without requesting a snapshot", expired && declined());
        v.notice.clear();
        v.requestLiveSave(true);
        check("expired shortcut Save gives the same feedback without a deferred write", expired && declined());
        v.notice.clear();
        ++reply.state.revision;
        control::push(server.data->replies, reply);
        v.controls.poll();
        v.updateControls();
    }
    v.programmeActions.triggerClick();const bool liveMenu=pump(modal);
    if(liveMenu)
    {
        if (attached)
        {
            ++reply.state.revision;
            control::push(server.data->replies, reply);
        }
        juce::Component::getCurrentlyModalComponent()->exitModalState(6);
    }
    const bool requested=liveMenu&&pump([&]{return v.liveSessionExport.has_value();});control::Command command{};
    check("actual live management Save uses the existing frozen snapshot request",requested&&control::pop(server.data->commands,command)
        &&command.op==control::Op::save&&v.controls.savePending()&&v.sessionExportPending);
    v.cancelSessionExport();v.controls.close();v.observed={};v.updateControls();v.setSize(1440,940);
    check("larger programme render",v.screenshot(evidence.getChildFile("programme-main-1440.png")).isEmpty());
    {
        // Current-process control telemetry admits the real live-import UI;
        // no RouteProcess HANDLE, audio worker or file chooser is created.
        auto eqStorage=std::make_unique<SystemControlView>(false);auto& eq=*eqStorage;eq.stopTimer();eq.setSize(1040,720);
        eq.preferencesFile=evidence.getChildFile("eq-import-settings.json");
        eq.stateRoot=evidence.getChildFile("eq-import-state");
        const auto route=evidence.getChildFile("eq-import-route");
        const bool routeCreated=route.createDirectory().wasOk();
        const juce::String text("Preamp: -3 dB\nGraphicEQ: 20 -6; 1000 0; 20000 -3\n");
        const auto input=evidence.getChildFile("listening-eq.txt");
        const auto invalid=evidence.getChildFile("invalid-listening-eq.txt");
        const bool inputsWritten=input.replaceWithText(text)&&invalid.replaceWithText("Include: other.txt\n");
        const auto inputBytes=input.loadFileAsString(),invalidBytes=invalid.loadFileAsString();
        const auto inputTime=input.getLastModificationTime(),invalidTime=invalid.getLastModificationTime();
        control::Mapping eqServer;
        bool mapped=false;
        auto telemetry=std::make_unique<control::Reply>();telemetry->state.laneCount=1;
        uint64_t publishedAt=0;
        const auto publish=[&]{if(mapped){++telemetry->state.revision;control::push(eqServer.data->replies,*telemetry);eq.controls.poll();publishedAt=GetTickCount64();}};
        // Model a worker reply queued while GUI parsing/file I/O blocks its
        // timer. Only production code may consume this reply during import.
        const auto queueTelemetry=[&]()->uint64_t
        {
            if(!mapped)return 0;
            ++telemetry->state.revision;
            return control::push(eqServer.data->replies,*telemetry)?telemetry->state.revision:0;
        };
        const auto recordImport=[&](const char* kind,uint64_t started,uint64_t queuedRevision)
        {
            const auto finished=GetTickCount64();const bool priorExpired=finished-publishedAt>=1500;
            auto* row=new juce::DynamicObject;row->setProperty("kind",kind);
            row->setProperty("elapsedMs",static_cast<juce::int64>(finished-started));
            row->setProperty("priorTelemetryAgeMs",static_cast<juce::int64>(finished-publishedAt));
            row->setProperty("queuedRevision",static_cast<juce::int64>(queuedRevision));
            row->setProperty("adoptedRevision",static_cast<juce::int64>(eq.controls.snapshot().revision));
            row->setProperty("priorTelemetryExpired",priorExpired);row->setProperty("current",eq.controls.current());
            eqImportDiagnostics.add(juce::var(row));
            check("valid EQ import consumes queued telemetry when the prior desktop snapshot expires",queuedRevision
                &&(priorExpired?eq.controls.snapshot().revision>=queuedRevision:eq.controls.current()));
        };
        const auto ready=[&]
        {
            if(!eq.controls.connected())
            {
                // A mapping admits one client for its lifetime. A detached
                // client needs a new section, never a reset of clientPid.
                eq.controls.close();mapped=false;
                const bool closed=eqServer.close();
                const std::wstring mapping=juce::String("Local\\ProgrammeEq-"+juce::Uuid().toString()).toWideCharPointer();
                mapped=closed&&eqServer.create(mapping,GetCurrentProcessId())
                    &&eq.controls.attachVerified(mapping,GetCurrentProcessId(),GetCurrentProcessId(),GetCurrentProcess());
                telemetry->state.revision=0;
            }
            publish();eq.routeDirectory=route;eq.session=source;eq.updateSessionTitle(juce::JSON::parse(source));
            eq.observed.processId=GetCurrentProcessId();eq.observed.ownerCreated=eq.controls.attachedCreated();
            eq.observed.cleanupComplete=false;eq.observed.phase=RouteProcess::Phase::active;
            eq.observed.routeStatus=juce::JSON::parse(R"({"phase":"running","graphPhase":"idle","workerGeneration":"0"})");
            eq.observed.routeStatus.getDynamicObject()->setProperty("graphHandoffCapability",graphHandoffCapability);
            eq.graphFlow=GraphFlow::idle;eq.runningSessionFile={};eq.stopAfterControls=false;eq.bufferPreparing=false;
            eq.sessionFilePending=false;eq.sessionExportPending=false;eq.eqTextImportPending=false;
            eq.updateControls();
        };
        const auto eqRouting=[&]{auto c=eq.configuration().clone();c.getDynamicObject()->removeProperty("session");return juce::JSON::toString(c);};
        const auto untouched=[&]{return eq.session==source&&eq.graphFlow==GraphFlow::idle&&eq.runningSessionFile==juce::File();};
        ready();const auto routingBefore=eqRouting();
        check("live EQ fixture has eligible verified telemetry and existing handoff capability",routeCreated&&inputsWritten&&mapped
            &&eq.controls.current()&&eq.canSwitchSession()&&eq.eqTextImportReady());
        check("live management exposes file linear curve and paste imports",item(eq.sessionMenu(true),2)==true
            &&item(eq.sessionMenu(true),7)==true&&item(eq.sessionMenu(true),8)==true);
        for(int busy=0;busy<4;++busy){ready();
            if(busy==0)eq.bufferPreparing=true;if(busy==1)eq.stopAfterControls=true;
            if(busy==2)eq.graphFlow=GraphFlow::closingEditors;if(busy==3)eq.sessionExportPending=true;
            check("busy live state cannot open an EQ import",!eq.eqTextImportReady()&&!eq.eqTextFileSelection()
                &&item(eq.sessionMenu(true),2)!=true&&item(eq.sessionMenu(true),7)!=true&&item(eq.sessionMenu(true),8)!=true);
        }
        ready();auto cancelled=eq.eqTextFileSelection();
        check("live EQ picker reserves selection and rejects a duplicate request",bool(cancelled)&&eq.eqTextImportPending
            &&!eq.eqTextFileSelection()&&item(eq.sessionMenu(true),2)!=true);
        if(cancelled)cancelled({});
        check("cancelling live EQ file selection keeps the current sound and route",!eq.eqTextImportPending&&untouched()&&eqRouting()==routingBefore);
        auto newer=eq.eqTextFileSelection();if(cancelled)cancelled(input);
        check("completed EQ picker cannot clear or import into a newer request",bool(newer)&&eq.eqTextImportPending&&untouched());
        if(newer)newer({});
        ready();auto powerPending=eq.eqTextFileSelection();
        check("live EQ file selection keeps power and MASTER available",bool(powerPending)&&eq.start.isEnabled()
            &&eq.monitorMute.isEnabled()&&eq.monitorGain.isEnabled());
        eq.onPowerPressed();
        check("power stops the admitted live route while EQ selection is pending",!eq.ownsRoute()&&eq.session==source&&!eq.route.snapshot().processId);
        if(powerPending)powerPending(input);
        check("EQ completion after actual power stop cannot adopt a new sound",!eq.eqTextImportPending&&untouched()&&eqRouting()==routingBefore);
        const char* staleNames[]={"EQ file completion rejects changed route directory","EQ file completion rejects changed router PID",
            "EQ file completion rejects changed router creation","EQ file completion rejects changed worker generation",
            "EQ file completion rejects changed selected sound","EQ file completion rejects changed power binding",
            "EQ file completion rejects a stopped route","EQ file completion rejects detached control worker"};
        for(int changed=0;changed<8;++changed){ready();auto complete=eq.eqTextFileSelection();
            if(changed==0)eq.routeDirectory=evidence.getChildFile("changed-eq-route");
            if(changed==1)++eq.observed.processId;if(changed==2)++eq.observed.ownerCreated;
            if(changed==3)eq.observed.routeStatus.getDynamicObject()->setProperty("workerGeneration","1");
            if(changed==4)eq.session=evidence.getChildFile("different-eq-sound.aura");
            if(changed==5)++eq.systemOutputBindingRevision;
            if(changed==6){eq.observed={};eq.stopAfterControls=true;}
            if(changed==7)eq.controls.close();
            const auto intendedSession=eq.session;if(complete)complete(input);
            check(staleNames[changed],bool(complete)&&!eq.eqTextImportPending&&eq.session==intendedSession
                &&eq.graphFlow==GraphFlow::idle&&eq.runningSessionFile==juce::File()&&eqRouting()==routingBefore);
        }
        ready();auto bad=eq.eqTextFileSelection();if(bad)bad(invalid);
        check("invalid EQ file leaves live sound intact and releases the picker",bool(bad)&&!eq.eqTextImportPending&&untouched());
        for(bool linear:{false,true}){ready();auto complete=eq.eqTextFileSelection(linear ? GraphicEqDesign::PhaseMode::linearPhase : GraphicEqDesign::PhaseMode::minimumPhase);
            const auto queued=queueTelemetry(),started=GetTickCount64();if(complete)complete(input);
            recordImport(linear?"linear-file":"minimum-file",started,queued);
            const auto candidate=eq.runningSessionFile;const auto state=juce::JSON::parse(candidate);
            auto* diagnostic=new juce::DynamicObject;diagnostic->setProperty("linear",linear);
            diagnostic->setProperty("notice",eq.notice);diagnostic->setProperty("controlError",eq.controls.lastError());
            diagnostic->setProperty("ready",eq.eqTextImportReady());diagnostic->setProperty("current",eq.controls.current());
            diagnostic->setProperty("session",eq.session.getFullPathName());diagnostic->setProperty("candidate",candidate.getFullPathName());
            diagnostic->setProperty("graphFlow",int(eq.graphFlow));diagnostic->setProperty("pendingControls",int(eq.controls.pendingCount()));
            juce::var checked;const auto imported=eq.stateRoot.getParentDirectory().getChildFile("Sessions").findChildFiles(juce::File::findFiles,true,"listening-eq - EQ.aura");
            juce::Array<juce::var> parsed;for(const auto& file:imported){auto* row=new juce::DynamicObject;
                row->setProperty("file",file.getFullPathName());row->setProperty("readGraphError",int(readGraphFile(file,checked)));parsed.add(juce::var(row));}
            diagnostic->setProperty("importedReaders",parsed);eqImportDiagnostics.add(juce::var(diagnostic));
            check(linear?"live linear EQ import stages a new candidate behind the old sound":"live minimum phase EQ import stages a new candidate behind the old sound",
                bool(complete)&&!eq.eqTextImportPending&&candidate.existsAsFile()&&candidate!=input&&candidate!=source
                &&eq.session==source&&eq.graphFlow==GraphFlow::closingEditors&&eqRouting()==routingBefore
                &&(linear?state["eqTextImport"]["phaseMode"].toString()=="linear":!state["eqTextImport"].hasProperty("phaseMode")));
        }
        // Drive the real paste overlay completion, without invoking its clipboard button.
        ready();eq.showEqTextPaste(text);const bool pasteOpened=eq.eqTextPaste!=nullptr;
        check("live EQ paste opens the existing modal without a file chooser",pasteOpened&&eq.eqTextImportPending&&!eq.eqTextChooser);
        check("live EQ paste overlay production render",pasteOpened&&eq.screenshot(evidence.getChildFile("programme-live-eq-paste-1040.png")).isEmpty());
        publish();
        if(eq.eqTextPaste){auto cancel=eq.eqTextPaste->onCancel;if(cancel)cancel();}
        const bool pasteCancelled=pump([&]{return !eq.eqTextPaste;});
        check("live paste cancellation keeps sound and route",pasteOpened&&pasteCancelled&&!eq.eqTextImportPending&&untouched()&&eqRouting()==routingBefore);
        ready();eq.showEqTextPaste(text);const bool validPasteOpened=eq.eqTextPaste!=nullptr;
        // The live parent's timer keeps polling while the panel is open.
        // It is stopped in this fixture; model that boundary after construction.
        publish();
        const auto pasteQueued=queueTelemetry(),pasteStarted=GetTickCount64();
        if(eq.eqTextPaste){auto accept=eq.eqTextPaste->onAccept;if(accept)accept(text,GraphicEqDesign::PhaseMode::minimumPhase);}
        const bool acceptedPaste=pump([&]{return !eq.eqTextPaste;});
        recordImport("accepted-paste",pasteStarted,pasteQueued);
        check("live paste acceptance uses the same saved-old-sound handoff entrance",validPasteOpened&&acceptedPaste&&!eq.eqTextImportPending
            &&eq.session==source&&eq.graphFlow==GraphFlow::closingEditors&&eq.runningSessionFile.existsAsFile()&&eqRouting()==routingBefore);
        ready();eq.showEqTextPaste(text);const bool invalidPasteOpened=eq.eqTextPaste!=nullptr;
        if(eq.eqTextPaste){auto accept=eq.eqTextPaste->onAccept;if(accept)accept("Include: other.txt\n",GraphicEqDesign::PhaseMode::minimumPhase);}
        const bool invalidPasteClosed=pump([&]{return !eq.eqTextPaste;});
        check("paste completion revalidates invalid text without replacing live sound",invalidPasteOpened&&invalidPasteClosed&&!eq.eqTextImportPending&&untouched());
        for(int changed=0;changed<4;++changed){ready();eq.showEqTextPaste(text);const bool opened=eq.eqTextPaste!=nullptr;
            if(changed==0)++eq.observed.ownerCreated;
            if(changed==1)eq.observed.routeStatus.getDynamicObject()->setProperty("workerGeneration","1");
            if(changed==2)++eq.systemOutputBindingRevision;
            if(changed==3){eq.observed={};eq.stopAfterControls=true;}
            if(eq.eqTextPaste){auto accept=eq.eqTextPaste->onAccept;if(accept)accept(text,GraphicEqDesign::PhaseMode::minimumPhase);}
            const bool closed=pump([&]{return !eq.eqTextPaste;});
            check("stale live paste completion preserves the selected sound",opened&&closed&&!eq.eqTextImportPending&&untouched()&&eqRouting()==routingBefore);
        }
        ready();auto complete=eq.eqTextFileSelection();const auto finalQueued=queueTelemetry(),finalStarted=GetTickCount64();if(complete)complete(input);
        recordImport("save-fifo-file",finalStarted,finalQueued);
        const auto candidate=eq.runningSessionFile;
        // The ordinary parent timer polls telemetry before pollGraphEditing;
        // this fixture has that timer stopped and supplies the same boundary.
        publish();eq.pollGraphEditing();control::Command save{};
        const bool requested=mapped&&control::pop(eqServer.data->commands,save);
        check("live EQ import requests the existing confirmed-state save FIFO before graph submission",requested&&save.op==control::Op::save
            &&eq.graphFlow==GraphFlow::capturing&&eq.controls.savePending()&&eq.session==source&&!eq.route.snapshot().processId);
        juce::String presetError;auto capturedState=makeFactoryPreset("neutral",presetError);
        capturedState["master"].getDynamicObject()->setProperty("gainDb",-17.0);
        capturedState["master"].getDynamicObject()->setProperty("mute",true);
        capturedState["master"].getDynamicObject()->setProperty("pan",.25);
        capturedState.getDynamicObject()->setProperty("protection",true);
        const auto identity=eq.controls.saveResult();
        capturedState.getDynamicObject()->setProperty("liveCapture",makeLiveCapture(save.sequence,identity.workerPid,identity.workerCreated));
        const auto captured=liveSessionFile(route,save.sequence);
        const bool receiptWritten=requested&&captured.replaceWithText(juce::JSON::toString(capturedState));
        control::Reply saved{};saved.sequence=save.sequence;saved.state=telemetry->state;saved.state.revision=telemetry->state.revision+1;
        if(receiptWritten){control::push(eqServer.data->replies,saved);eq.controls.poll();}
        const bool adopted=eq.acceptLiveSession();const auto merged=juce::JSON::parse(candidate);
        check("EQ candidate submission without an owned router refuses safely and retains the captured old sound",receiptWritten&&!adopted
            &&eq.session==captured&&eq.graphFlow==GraphFlow::idle&&eq.runningSessionFile==juce::File()
            &&eq.notice.contains(juce::String::fromUTF8("未提交"))&&!eq.route.snapshot().processId);
        check("EQ candidate inherits confirmed MASTER attenuation mute pan and protection before submission",candidate.existsAsFile()
            &&double(merged["master"]["gainDb"])==-17&&bool(merged["master"]["mute"])
            &&double(merged["master"]["pan"])==.25&&bool(merged["protection"])&&eqRouting()==routingBefore);
        check("live EQ interactions preserve input text files and source preset bytes",input.loadFileAsString()==inputBytes
            &&input.getLastModificationTime()==inputTime&&invalid.loadFileAsString()==invalidBytes&&invalid.getLastModificationTime()==invalidTime
            &&source.loadFileAsString()==sourceBytes&&source.getLastModificationTime()==sourceTime);
        eq.controls.close();eq.observed={};eq.session=source;eq.updateSessionTitle(juce::JSON::parse(source));eq.updateControls();
        auto stoppedCancel=eq.eqTextFileSelection();if(stoppedCancel)stoppedCancel({});
        check("stopped EQ file cancellation retains its existing no-start behavior",bool(stoppedCancel)&&!eq.eqTextImportPending
            &&untouched()&&!eq.route.snapshot().processId&&eqRouting()==routingBefore);
        auto stoppedImport=eq.eqTextFileSelection();if(stoppedImport)stoppedImport(input);
        check("stopped EQ file import still selects a new sound without starting a route",bool(stoppedImport)&&!eq.eqTextImportPending
            &&eq.session!=source&&eq.session.existsAsFile()&&eq.graphFlow==GraphFlow::idle&&eq.runningSessionFile==juce::File()
            &&!eq.route.snapshot().processId&&eqRouting()==routingBefore);
    }
    check("source sound bytes and timestamp remain intact",source.loadFileAsString()==sourceBytes&&source.getLastModificationTime()==sourceTime);
    auto* r=new juce::DynamicObject;r->setProperty("cases",cases);r->setProperty("failed",failed);r->setProperty("wiringHeader",wiringHeader);
    r->setProperty("eqImportDiagnostics",eqImportDiagnostics);
    r->setProperty("eqResponseProfile",eqResponseProfile);
    r->setProperty("scope","Production menus/callbacks, factory adoption, live EQ file completion and paste overlay, verified current-process Save FIFO, synthetic matching save receipt and real router-ownership refusal. No audio worker, driver, default writer, actual audio handoff, clipboard access or native file chooser.");return juce::var(r);
}
}
