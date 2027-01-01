#include "ui/SystemControlView.h"
#include "ui/ControlMotion.h"
#include "ui/EffectSwitchFace.h"
#include "ui/SurfacePaintProbe.h"
#include "ui/NativeAuthoringHost.h"
#include "transport/GraphRequest.h"
#include "audio/ProcessGraph.h"
#include "audio/PluginLibrary.h"
#include "audio/Processors.h"
#include "OwnedButtonUiaProbe.h"
#include "LiveEditorUiaProbe.h"
#include <atomic>
#include <thread>

namespace aura {
namespace {
class NavigationWindow final : public juce::DocumentWindow {
public:
    NavigationWindow() : DocumentWindow("YourRack navigation workflow", juce::Colour(0xff171715), closeButton) {
        setUsingNativeTitleBar(true); setContentOwned(new SystemControlView(false), true);
        centreWithSize(1040, 720); setVisible(true);
    }
    void closeButtonPressed() override {}
    SystemControlView& view() { return *static_cast<SystemControlView*>(getContentComponent()); }
};
juce::Button* findButton(juce::Component& parent, const juce::String& id) {
    if (parent.getComponentID() == id) return dynamic_cast<juce::Button*>(&parent);
    for (auto* child : parent.getChildren()) if (auto* found = findButton(*child, id)) return found;
    return nullptr;
}
bool waitFor(const std::function<bool()>& done, DWORD milliseconds = 5000) {
    const auto deadline = GetTickCount64() + milliseconds; MSG message {};
    while (!done() && GetTickCount64() < deadline) {
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message != WM_QUIT) { TranslateMessage(&message); DispatchMessageW(&message); }
        } else Sleep(2);
    }
    return done();
}
HWND nativeSlot(HWND parent) {
    HWND found = nullptr;
    EnumChildWindows(parent, [](HWND window, LPARAM data) -> BOOL {
        wchar_t type[128] {}; DWORD owner = 0; GetWindowThreadProcessId(window, &owner);
        if (owner == GetCurrentProcessId() && GetClassNameW(window, type, 128) && wcscmp(type, L"AURA Cabinet Slot") == 0)
            *reinterpret_cast<HWND*>(data) = window;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}
int reportedView(HWND slot) {
    int value = 0;
    if (slot) EnumPropsExW(slot, [](HWND, LPWSTR name, HANDLE data, ULONG_PTR result) -> int {
        if (reinterpret_cast<uintptr_t>(name) > 65535 && juce::String(name).startsWith("AuraCabinetActualView-"))
            *reinterpret_cast<int*>(result) = static_cast<int>(reinterpret_cast<uintptr_t>(data));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&value));
    return value;
}
bool captureChild(HWND window, const juce::File& output, bool& containsVisiblePixels) {
    RECT bounds {}; if (!GetClientRect(window, &bounds) || bounds.right <= 0 || bounds.bottom <= 0) return false;
    auto screen = GetDC(window); auto memory = CreateCompatibleDC(screen);
    auto bitmap = CreateCompatibleBitmap(screen, bounds.right, bounds.bottom);
    auto previous = SelectObject(memory, bitmap);
    const bool painted = PrintWindow(window, memory, PW_CLIENTONLY) != FALSE;
    SelectObject(memory, previous);
    BITMAPINFO info {}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth = bounds.right;
    info.bmiHeader.biHeight = -bounds.bottom; info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
    std::vector<unsigned char> pixels(size_t(bounds.right) * size_t(bounds.bottom) * 4);
    const bool copied = painted && GetDIBits(memory, bitmap, 0, bounds.bottom, pixels.data(), &info, DIB_RGB_COLORS) == bounds.bottom;
    DeleteObject(bitmap); DeleteDC(memory); ReleaseDC(window, screen);
    if (!copied) return false;
    for (size_t i = 4; i < pixels.size(); i += 4)
        if (pixels[i] != pixels[0] || pixels[i+1] != pixels[1] || pixels[i+2] != pixels[2])
        { containsVisiblePixels = true; break; }
    juce::Image image(juce::Image::ARGB, bounds.right, bounds.bottom, true);
    { juce::Image::BitmapData destination(image, juce::Image::BitmapData::writeOnly);
      for (int y = 0; y < bounds.bottom; ++y) for (int x = 0; x < bounds.right; ++x) {
        const auto i = (size_t(y) * size_t(bounds.right) + size_t(x)) * 4;
        destination.setPixelColour(x, y, juce::Colour(pixels[i+2], pixels[i+1], pixels[i]));
      } }
    if (auto stream = output.createOutputStream()) return juce::PNGImageFormat().writeImageToStream(image, *stream);
    return false;
}
}
juce::var runWorkspaceNativeWorkflow(const juce::File& evidence) {
    evidence.createDirectory(); juce::Array<juce::var> checks; int failed = 0;
    const auto check = [&](const char* name, bool passed) {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", passed);
        checks.add(juce::var(row)); if (!passed) ++failed;
    };
    const auto profilePath = juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_PROFILE", {});
    const bool profile = profilePath.isNotEmpty();
    const auto profileSession = evidence.getChildFile("profile-session.aura");
    const auto childProfile = evidence.getChildFile("child-profile.json"), parentProfile = evidence.getChildFile("parent-profile.json");
    struct ProfileInput {
        HANDLE handle = INVALID_HANDLE_VALUE;
        void close() { if (handle != INVALID_HANDLE_VALUE) { CloseHandle(handle); handle = INVALID_HANDLE_VALUE; } }
        ~ProfileInput() { close(); }
    } profileInput;
    if (profile) {
        const bool paths = juce::File::isAbsolutePath(profilePath) && profilePath.length() < 32768 && !profilePath.containsChar(0)
            && juce::File(profilePath) == childProfile && !childProfile.exists() && !parentProfile.exists()
            && juce::SystemStats::getEnvironmentVariable("YOURRACK_NATIVE_PAINT_WHEEL", {}) == "1";
        // Hold the verified copy against replacement/deletion until cleanup; never fall back to an empty graph.
        if (paths) profileInput.handle = CreateFileW(profileSession.getFullPathName().toWideCharPointer(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        juce::var document;
        const bool valid = paths && profileInput.handle != INVALID_HANDLE_VALUE && readGraphFile(profileSession, document) == ERROR_SUCCESS;
        check("profile requires fresh evidence-bound reports, wheel opt-in and a complete session copy", valid);
        if (!valid) {
            auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("failed", failed);
            return juce::var(result);
        }
    }
    if (!profile)
    {
        NavigationWindow fresh; auto& draft = fresh.view();
        {
            hifi::ControlMotion::Travel slide;
            slide.headTo(1.f, 20., 160.);
            const auto mid = slide.at(100.);
            const bool eased = slide.at(20.) == 0.f && slide.at(60.) > .25f && mid == .75f
                && slide.at(160.) > .97f && slide.at(180.) == 1.f && !slide.moving(180.);
            slide.headTo(0.f, 100., 160.);
            const bool reversed = slide.at(100.) == mid && slide.at(130.) < mid && slide.at(240.) == 0.f;
            bool continuous = true;
            for (int i = 0; i != 22; ++i) {
                const auto t = 250. + 13. * i;
                const auto from = slide.at(t);
                slide.headTo(i % 2 ? 0.f : 1.f, t, 168.);
                continuous &= from >= 0.f && from <= 1.f && std::abs(from - slide.at(t)) < .00001f;
            }
            check("switch travel eases, reverses without a jump and stops at an exact detent",
                  eased && reversed && continuous && slide.at(750.) == 0.f && !slide.moving(750.));

            // The state must be readable on the first frame, before a new pose
            // has been sampled. Exercise the smallest editor and the wider panel.
            bool fixedLegend = true;
            for (const int width : {50, 54, 62})
            {
                const auto rocker = [width](bool on, float travel)
                {
                    juce::Image bitmap(juce::Image::ARGB, width, 24, true, juce::SoftwareImageType());
                    juce::Graphics paint(bitmap);
                    hifi::effectSwitchFace(paint, bitmap.getBounds(), on, width == 50, 1.f, travel);
                    return bitmap;
                };
                const auto on = rocker(true, 1.f), off = rocker(false, 0.f);
                const auto diff = [](const juce::Image& a, const juce::Image& b, int left, int right)
                {
                    int count = 0;
                    for (int y = 4; y < 20; ++y)
                        for (int x = left; x < right; ++x)
                            count += a.getPixelAt(x, y) != b.getPixelAt(x, y);
                    return count;
                };
                fixedLegend &= diff(on, off, 4, 22) > 20;
                for (float phase : {0.f, .25f, .84f, .5f, 1.f})
                    fixedLegend &= diff(on, rocker(true, phase), 4, 22) == 0
                                && diff(off, rocker(false, phase), 4, 22) == 0;
                fixedLegend &= diff(on, rocker(true, 0.f), 28, width - 4) > 30;
            }
            check("a moving switch never masks the current state, including the frame of a reversal", fixedLegend);
            hifi::ControlMotion::IndicatorTravel tab;
            tab.headTo(2.f, 0., 160.);
            const auto leading = tab.at(80.), following = tab.trailingAt(80.);
            tab.headTo(0.f, 80., 160.);
            bool reverses = tab.at(80.) == leading && tab.trailingAt(80.) == following;
            for (int i = 0; i < 24; ++i)
            {
                const double at = 100. + 19. * i;
                const auto a = tab.at(at), b = tab.trailingAt(at);
                tab.headTo(float((i * 2) % 3), at, 168.);
                reverses &= a >= 0.f && a <= 2.f && b >= 0.f && b <= 2.f
                    && std::abs(tab.at(at) - a) < .00001f && std::abs(tab.trailingAt(at) - b) < .00001f;
            }
            check("tab lamp expands, picks up both edges on reversal and retires at the same detent",
                leading == 1.5f && following == 1.f && reverses && !tab.moving(750.)
                && tab.at(750.) == 1.f && tab.trailingAt(750.) == 1.f);
            tab.set(0.f);
            tab.headTo(2.f, 0., 160.);
            double middle = 0.;
            for (double step = 80.; step > .00001; step *= .5)
                middle += tab.at(middle) < 1.f ? step : -step;
            const auto tail = tab.trailingAt(middle);
            tab.headTo(1.f, middle, 160.);
            check("selecting the middle detent as the leading edge passes keeps the tail in flight",
                std::abs(tab.at(middle) - 1.f) < .001f && tail < .8f
                && std::abs(tab.trailingAt(middle) - tail) < .00001f && tab.trailingAt(300.) == 1.f);
            tab.set(2.f);
            check("reduced motion has no trailing light", tab.at(0.) == 2.f && tab.trailingAt(0.) == 2.f);
            hifi::ControlMotion motion;
            auto key = std::make_unique<juce::Component>();
            key->setBounds(0, 0, 24, 24);
            draft.addAndMakeVisible(*key);
            const bool enabled = hifi::ControlMotion::allowed();
            const auto initial = motion.read(*key, false, false, 0.f);
            const auto press = motion.read(*key, true, true, 1.f);
            check("button starts at rest and honours Windows animation preference",
                  initial.position == 0.f && initial.light == 0.f && initial.press == 0.f
                  && (enabled ? motion.running() && press.position == 0.f && press.press == 0.f
                              : !motion.running() && press.position == 1.f && press.press == 1.f));
            const auto drag = motion.read(*key, true, true, .36f, true);
            const auto release = motion.read(*key, false, false, 1.f);
            const bool settled = waitFor([&] { return !motion.running(); }, 1500);
            const auto reached = motion.read(*key, false, false, 1.f);
            check("drag stays under the pointer, release lands and retires both refresh sources",
                  drag.position == .36f && std::abs(release.position - (enabled ? .36f : 1.f)) < .00001f
                  && settled && reached.position == 1.f && reached.light == 0 && reached.press == 0 && !motion.running());
            motion.read(*key, true, true, 0.f);
            key->setEnabled(false);
            const auto disabled = motion.read(*key, true, true, 0.f);
            key->setEnabled(true);
            motion.read(*key, false, false, 1.f);
            key->setVisible(false);
            const bool hidden = waitFor([&] { return !motion.running(); }, 1500);
            const auto offscreen = motion.read(*key, false, false, 0.f);
            key->setVisible(true);
            motion.read(*key, false, false, 0.f);
            motion.read(*key, true, true, 1.f);
            key.reset();
            check("disabled, hidden and deleted switches leave no motion running",
                  disabled.position == 0 && disabled.light == 0 && disabled.press == 0 && hidden
                  && offscreen.position == 0 && waitFor([&] { return !motion.running(); }, 1500));
        }
        draft.preferencesFile = evidence.getChildFile("new-rack-settings.json");
        draft.stateRoot = evidence.getChildFile("new-rack-state").getChildFile("routes");
        draft.stateRoot.createDirectory(); draft.session = {}; draft.recentSessions.clear();
        check("ordinary first launch exposes setup and a single empty rack without preloading a Trim",
            draft.prepareFirstConnection() && draft.session == juce::File{} && !draft.preferencesFile.exists()
            && draft.programmeReadout.offersFirstEffect() && draft.holdDirectOutput && !draft.ownsRoute()
            && draft.screenshot(evidence.getChildFile("native-first-launch.png")).isEmpty());
        if (SurfacePaintProbe::requested())
        {
            const int interval = draft.getTimerInterval();
            draft.stopTimer();
            draft.setListeningFace(SystemControlView::ListeningFace::expanded);
            draft.listeningCabinetSurface = {};
            draft.repaint();
            SurfacePaintProbe trace(draft, draft.monitorPeaks);
            const auto captured = trace.record(evidence.getChildFile("full-motion.json"), 60,
                [](const auto& done) { return waitFor(done, 2500); },
                [&](int n, int)
                {
                    const auto x = .01f + .88f * (.5f + .5f * std::sin(float(n) * .28f));
                    draft.monitorPeaks.update(x, .64f * x, true);
                    draft.monitorGain.setSignalPeak(.64f * x, true);
                });
            draft.monitorPeaks.update(0, 0, false);
            draft.monitorGain.setSignalPeak(0, false);
            if (interval > 0) draft.startTimer(interval);
            check("expanded panel accepts stopped meter motion without a route or preference change",
                captured && !draft.ownsRoute() && !draft.preferencesFile.exists());
        }
        draft.setListeningFace(SystemControlView::ListeningFace::compact);
        const auto centreHits = [&](juce::Component& key)
        {
            return key.isShowing() && draft.getLocalBounds().contains(key.getBounds())
                && draft.getComponentAt(key.getBounds().getCentre()) == &key;
        };
        check("listening front has only the essential first-use controls and no device mutation",
            centreHits(draft.start) && centreHits(draft.faceToggle) && centreHits(draft.workspaceMixer)
            && centreHits(draft.frontDevice) && centreHits(draft.setupButton) && centreHits(draft.soundSettings)
            && !draft.workspaceNodes.isShowing() && !draft.signalButton.isShowing()
            && !draft.source.isShowing() && !draft.output.isShowing() && !draft.defaultIngress.isShowing()
            && !draft.listeningSetup.isShowing() && !draft.liveAuditionStatus.isShowing()
            && !findButton(draft.programmeReadout, "programme-find")
            && draft.getComponentAt(draft.programmeReadout.getBounds().getCentre()) == &draft.programmeReadout
            && !draft.monitorMatch.isShowing() && !draft.monitorReference.isShowing()
            && !draft.ownsRoute() && !draft.preferencesFile.exists()
            && draft.screenshot(evidence.getChildFile("daily-first.png")).isEmpty());
        if (SurfacePaintProbe::requested())
        {
            // Drive just the visible instruments. Never start a route or
            // ask the service for data in this synthetic, stopped interval.
            const int interval = draft.getTimerInterval();
            draft.stopTimer();
            SurfacePaintProbe trace(draft, draft.monitorPeaks);
            const auto captured = trace.record(evidence.getChildFile("listening-motion.json"), 60,
                [](const auto& done) { return waitFor(done, 2200); },
                [&](int n, int)
                {
                    const auto x = .01f + .88f * (.5f + .5f * std::sin(float(n) * .28f));
                    draft.monitorPeaks.update(x, .64f * x, true);
                    draft.monitorGain.setSignalPeak(.64f * x, true);
                });
            draft.monitorPeaks.update(0, 0, false);
            draft.monitorGain.setSignalPeak(0, false);
            if (interval > 0) draft.startTimer(interval);
            check("native front meter fixture issues only synthetic readings and retains direct output",
                  captured && !draft.ownsRoute() && !draft.preferencesFile.exists());
        }
        {
            const int interval = draft.getTimerInterval();
            draft.stopTimer();
            auto& meters = draft.monitorPeaks;
            const auto parked = [&] { return !meters.display && !meters.isTimerRunning() && !meters.moving(); };
            const auto sameTime = [](float from, float to, int refresh)
            {
                for (int n = 0; n != refresh / 10; ++n) MonitorPeakDisplay::follow(from, to, 1.f / float(refresh));
                return from;
            };
            check("meter attack and release follow elapsed time at 60 and 160 Hz",
                std::abs(sameTime(-50, -4, 60) - sameTime(-50, -4, 160)) < .001f
                && std::abs(sameTime(-4, -50, 60) - sameTime(-4, -50, 160)) < .001f);
            meters.update(.01f, .02f, true);
            meters.update(.8f, .4f, true);
            const auto raw = meters.getText();
            const auto attached = hifi::ControlMotion::allowed() ? meters.display.has_value() && meters.isTimerRunning() : parked();
            check("meter digits are immediate, pointers settle, an unchanged peak leaves no display or timer subscription",
                attached && raw.contains("-1.9 dBFS") && raw.contains("-8.0 dBFS") && waitFor(parked, 1800)
                && meters.getText() == raw);
            meters.update(.8f, .4f, true);
            const auto steady = parked();
            meters.update(.02f, .01f, true);
            meters.setVisible(false);
            const auto hidden = parked();
            meters.setVisible(true);
            meters.update(.65f, .55f, true);
            meters.update(0, 0, false);
            if (interval > 0) draft.startTimer(interval);
            check("steady, hidden and unavailable meters retire motion and never show a stale sample",
                  steady && hidden && parked() && meters.getText().contains("-- dBFS"));
        }
        const auto rails = [&]() {
            return std::array{draft.faceToggle.getBounds(), draft.workspaceMixer.getBounds(),
                              draft.soundSettings.getBounds(), draft.setupButton.getBounds()};
        };
        const auto contacts = rails();
        {
            const auto untouched = juce::JSON::toString(draft.preferences());
            const auto quiet = [&] {
                return !draft.ownsRoute() && !draft.ownsAuthoring() && !draft.takeoverRequested
                    && draft.defaultLease.canClose() && !draft.preferencesFile.exists()
                    && juce::JSON::toString(draft.preferences()) == untouched;
            };
            const bool settingsAvailable = draft.soundSettings.isEnabled();
            if (settingsAvailable) draft.soundSettings.triggerClick();
            const bool directSettings = settingsAvailable && waitFor([&]{return draft.dailySettings() && centreHits(draft.workspaceSystem);}, 1600);
            if (directSettings) draft.soundSettings.onClick(); // delayed second click from the former key
            check("a fresh home opens device and format settings in one click without choosing a route",
                  directSettings && draft.dailySettings() && draft.settingsSection == SystemControlView::SettingsSection::devices
                  && draft.rate.isShowing() && draft.period.isShowing() && draft.mode.isShowing() && !draft.soundSettings.isShowing()
                  && draft.workspaceSystem.getBounds() == contacts[0] && rails() == contacts && quiet());
            const bool direct = draft.source.getNumItems() > 0 && draft.output.getNumItems() > 0;
            if (directSettings && SurfacePaintProbe::requested())
            {
                const auto interval = draft.getTimerInterval();
                draft.stopTimer();
                // Observe the first native device frame before taking a
                // higher-density snapshot. Then switch three round trips.
                SurfacePaintProbe trace(draft, draft.settingsProcessing);
                const auto captured = trace.record(evidence.getChildFile("settings-motion.json"), 10,
                    [](const auto& done) { return waitFor(done, 3600); },
                    [&](int n, int)
                    {
                        if (n == 0) return draft.repaint();
                        auto& tab = n % 3 == 1 ? draft.settingsProcessing
                                  : n % 3 == 2 ? draft.settingsApplication : draft.settingsDevices;
                        tab.onClick();
                    });
                if (interval > 0) draft.startTimer(interval);
                check("rapid native settings changes keep the device page usable and preserve routing",
                      captured && draft.settingsSection == SystemControlView::SettingsSection::devices
                      && centreHits(draft.settingsDevices) && centreHits(draft.settingsApplication)
                      && centreHits(draft.bufferDetails) && quiet());
            }
            check("first device page snapshot after returning to its original settings",
                  draft.screenshot(evidence.getChildFile("daily-first-settings.png")).isEmpty());
            const auto reachable = [&](juce::ComboBox& field)
            {
                auto* hit = draft.getComponentAt(field.getBounds().getCentre());
                return field.isShowing() && field.isEnabled() && (hit == &field || field.isParentOf(hit));
            };
            check("settings place both available device choices on the first screen and retain the keyboard focus",
                  !direct || (reachable(draft.source) && reachable(draft.output)
                  && !draft.source.getBounds().intersects(draft.output.getBounds())
                  && !draft.output.getBounds().intersects(draft.refresh.getBounds()) && quiet()));
            if (direct)
            {
                draft.source.grabKeyboardFocus();
                draft.updateControls();
                check("a control refresh keeps the in-place input selector focused",
                      draft.source.hasKeyboardFocus(true) && quiet());
            }
            const auto setupKey = [&] {
                return draft.dailySettings() && centreHits(draft.inputPairPlayback) && draft.inputPairPlayback.isEnabled()
                    && !draft.start.isShowing() && !draft.start.isEnabled()
                    && draft.inputPairPlayback.getProperties()["auraButtonRole"].toString() == "wiring"
                    && draft.inputPairPlayback.getBounds() == draft.start.getBounds()
                    && !draft.inputPairPlayback.getBounds().intersects(draft.feedback.getBounds())
                    && draft.inputPairPlayback.getY() > draft.period.getBottom();
            };
            const auto footerReady = [&] {
                return setupKey() && (!direct || (reachable(draft.source) && reachable(draft.output)
                        && draft.source.getHeight() >= draft.mode.getHeight() * 9 / 10
                        && draft.output.getHeight() == draft.source.getHeight()
                        && !draft.output.getBounds().intersects(draft.refresh.getBounds())));
            };
            const auto initialSize = draft.getLocalBounds();
            const bool mainSetup = footerReady() && draft.deviceSetupDisplay.isShowing();
            fresh.setContentComponentSize(844, 620);
            const bool compactSetup = footerReady()
                && draft.screenshot(evidence.getChildFile("daily-first-settings-844.png")).isEmpty();
            check("a narrow window drag retains keyboard focus in the actual input selector",
                (!direct || draft.source.hasKeyboardFocus(true)) && quiet());
            auto& guide = draft.deviceSetupDisplay;
            const auto says = [&](const char* hint)
            {
                return guide.isShowing() && guide.getText().contains(juce::String::fromUTF8(hint));
            };
            check("the device note occupies its own passive display outside the six selectors",
                guide.isShowing() && !guide.getWantsKeyboardFocus()
                && guide.getY() > draft.sampleFormat.getBottom() && guide.getBottom() < draft.feedback.getY()
                && draft.getComponentAt(guide.getBounds().getCentre()) != &guide && quiet());
            if (direct)
            {
                check("the input hint names the visible connection action",
                    waitFor([&] { return says("输入接收") && says("接线向导"); }, 1000) && quiet());
                draft.output.grabKeyboardFocus();
                check("moving keyboard focus to playback explains the physical destination",
                    waitFor([&] { return says("耳机") && says("采样率"); }, 1000)
                    && draft.output.hasKeyboardFocus(true) && quiet());
            }
            const auto hover = [&](juce::ComboBox& field, const char* detail)
            {
                const auto p = field.getLocalBounds().getCentre().toFloat();
                const auto when = juce::Time::getCurrentTime();
                const juce::MouseEvent e(juce::Desktop::getInstance().getMainMouseSource(), p, {},
                    0, 0, 0, 0, 0, &field, &field, when, p, when, 0, false);
                guide.mouseEnter(e);
                const bool shown = says(detail);
                guide.mouseExit(e);
                return shown && (!direct || (draft.output.hasKeyboardFocus(true) && says("耳机"))) && quiet();
            };
            check("checking each format choice explains the dependency and restores the keyboard note on exit",
                hover(draft.mode, "共享") && hover(draft.rate, "采样率")
                && hover(draft.sampleFormat, "位深") && hover(draft.period, "缓冲周期"));
            if (direct) draft.source.grabKeyboardFocus();
            draft.settingsProcessing.onClick();
            check("switching sections releases the passive device note", !guide.isVisible() && quiet());
            const auto roundTrip = [&](bool escape)
            {
                const auto section = draft.settingsSection;
                if (!setupKey() || draft.canEditSettingsDevices() || draft.source.isShowing() || draft.output.isShowing()) return false;
                draft.inputPairPlayback.onClick();
                if (!draft.reviewingSettingsConnection() || !draft.systemWiring || !draft.systemWiring->isShowing()
                    || draft.inputPairPlayback.isShowing() || !centreHits(draft.workspaceSystem) || !quiet()) return false;
                if (!escape)
                {
                    const auto& row = *draft.systemWiring;
                    const bool selectors = row.usesSelectorRow() && row.input.isShowing() && row.physical.isShowing()
                        && row.input.getRight() < row.choosePreset.getX() && row.choosePreset.getRight() < row.physical.getX();
                    check("manual wiring fits one selector row on a narrow desk with the previous duplicate controls removed",
                        (row.usesInlineRoute() || (selectors && !row.chain.isShowing() && !row.routeInput.isShowing()
                            && !row.routeOutput.isShowing())) && !row.prepare.isShowing() && quiet());
                    if (draft.screenshot(evidence.getChildFile("daily-settings-review-844.png")).isNotEmpty()) return false;
                }
                if (escape)
                {
                    if (!draft.keyPressed({juce::KeyPress::escapeKey, 0, 0})) return false;
                }
                else draft.workspaceSystem.onClick();
                return draft.settingsSection == section && setupKey() && draft.inputPairPlayback.hasKeyboardFocus(true)
                    && !draft.source.isShowing() && !draft.output.isShowing() && quiet();
            };
            const bool presetKey = centreHits(draft.processingPreset) && draft.processingPreset.isEnabled()
                && !draft.oversampling.isVisible() && !draft.processingPreset.getBounds().intersects(draft.dither.getBounds());
            if (presetKey) draft.processingPreset.triggerClick();
            auto* presetMenu = presetKey && waitFor([&] { return juce::Component::getCurrentlyModalComponent() != nullptr; }, 1200)
                ? juce::Component::getCurrentlyModalComponent() : nullptr;
            const bool menuOnPanel = presetMenu && draft.isParentOf(presetMenu) && quiet();
            if (presetMenu) juce::PopupMenu::dismissAllActiveMenus();
            check("the empty oversampling slot opens a local preset menu and cancellation leaves devices and sound untouched",
                menuOnPanel && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); }, 1200)
                && quiet() && centreHits(draft.processingPreset) && !draft.oversampling.isVisible());
            const bool audioSettings = setupKey() && quiet()
                && draft.dither.getHeight() >= 42 && draft.highQualitySrc.getHeight() >= 42
                && draft.srcPlanHelp.getText().contains(juce::String::fromUTF8("设备与缓冲"))
                && !draft.srcPlanReadout.getText().contains("INPUT")
                && draft.screenshot(evidence.getChildFile("daily-processing-844.png")).isEmpty();
            check("the narrow processing tab opens a review and Back restores the same tab", roundTrip(false));
            draft.settingsApplication.onClick();
            check("processing and appearance fit the narrow stopped panel without starting a route",
                audioSettings && draft.dailySettings() && quiet() && !draft.processingPreset.isVisible()
                && draft.appearanceButton.getNumChildComponents() == 3
                && draft.globalMuteOption.getHeight() >= 42 && draft.stayInTray.getHeight() >= 42
                && draft.screenshot(evidence.getChildFile("daily-application-844.png")).isEmpty());
            fresh.setContentComponentSize(initialSize.getWidth(), initialSize.getHeight());
            draft.settingsApplication.onClick();
            check("the appearance tab retains its setup key across resize and Escape returns to appearance", roundTrip(true));
            draft.settingsDevices.onClick();
            check("only the usable review key occupies the stopped power slot, including after a resize and tab round trip",
                  mainSetup && compactSetup && footerReady() && quiet());
            const bool canChoose = directSettings && centreHits(draft.inputPairPlayback) && draft.inputPairPlayback.isEnabled()
                && draft.inputPairPlayback.getButtonText().contains(juce::String::fromUTF8(direct ? "接线向导" : "选择输入和输出"))
                && !draft.listeningState().contains(juce::String::fromUTF8("设置系统声音"));
            // Record the actual posted click separately from panel layout.
            // A blocked command and an obscured Back key need different fixes.
            ULONGLONG postedAt = 0, deliveredAt = 0;
            bool readyOnDelivery = false, modalOnDelivery = false;
            const auto openReview = draft.inputPairPlayback.onClick;
            if (canChoose)
            {
                draft.inputPairPlayback.grabKeyboardFocus();
                draft.updateControls();
                check("the setup contact keeps keyboard focus on a status refresh",
                      draft.inputPairPlayback.hasKeyboardFocus(true) && quiet());
                draft.inputPairPlayback.onClick = [&] {
                    deliveredAt = GetTickCount64();
                    readyOnDelivery = draft.needsSettingsConnection();
                    modalOnDelivery = juce::Component::getCurrentlyModalComponent() != nullptr;
                    openReview();
                };
                postedAt = GetTickCount64();
                draft.inputPairPlayback.triggerClick();
            }
            const bool review = canChoose && waitFor([&]{return draft.inspection == SystemControlView::Inspection::wiring
                && draft.systemWiring && draft.systemWiring->isShowing();}, 1600);
            draft.inputPairPlayback.onClick = openReview;
            const auto finishedAt = GetTickCount64();
            check("unconfigured settings lead to a real device review without changing the default endpoint",
                review && !draft.rate.isShowing() && !draft.inputPairPlayback.isShowing() && quiet()
                && centreHits(draft.workspaceSystem) && draft.workspaceSystem.getButtonText() == juce::String::fromUTF8("返回设置")
                && !draft.signalButton.isShowing() && !draft.workspaceNodes.isShowing() && !draft.soundSettings.isShowing()
                && draft.screenshot(evidence.getChildFile("daily-settings-review.png")).isEmpty());
            auto* reviewResult = checks.getReference(checks.size() - 1).getDynamicObject();
            reviewResult->setProperty("commandPosted", canChoose);
            reviewResult->setProperty("dispatchMs", deliveredAt ? int(deliveredAt - postedAt) : -1);
            reviewResult->setProperty("readyOnDelivery", readyOnDelivery);
            reviewResult->setProperty("modalOnDelivery", modalOnDelivery);
            reviewResult->setProperty("panelShown", review);
            reviewResult->setProperty("elapsedMs", canChoose ? int(finishedAt - postedAt) : -1);
            if (review) draft.workspaceSystem.onClick();
            check("back from the unconfirmed device review restores the same settings page",
                review && footerReady() && quiet());
            if (draft.dailySettings() && centreHits(draft.inputPairPlayback)) draft.inputPairPlayback.onClick();
            check("Escape from a second review also returns to device settings with unchanged audio and preferences",
                draft.inspection == SystemControlView::Inspection::wiring && draft.keyPressed({juce::KeyPress::escapeKey, 0, 0})
                && footerReady() && quiet());
            if (draft.dailySettings()) draft.workspaceSystem.triggerClick();
            check("return from device settings restores the same unconfigured amplifier and contacts",
                  directSettings && waitFor([&]{return draft.simpleListening() && !draft.workspacePending;}, 1600)
                  && centreHits(draft.soundSettings) && centreHits(draft.start) && rails() == contacts && quiet());
            const auto tour = [&]() -> juce::Component*
            {
                auto* popup = juce::Component::getCurrentlyModalComponent();
                return popup && draft.isParentOf(popup) ? popup->findChildWithID("listening-guide") : nullptr;
            };
            const auto press = [&](const char* id)
            {
                auto* owner = tour();
                auto* button = owner ? findButton(*owner, id) : nullptr;
                if (!button || !button->isShowing() || !button->isEnabled()) return false;
                const auto point = draft.getLocalArea(button, button->getLocalBounds()).getCentre();
                if (draft.getComponentAt(point) != button) return false;
                button->triggerClick();
                return true;
            };
            const auto visible = [&](int step) {return tour() && tour()->getTitle().startsWith(juce::String(step) + " /");};
            const auto fits = [&](juce::Rectangle<int> focus)
            {
                if (!tour()) return false;
                const auto box = draft.getLocalArea(tour(), tour()->getLocalBounds());
                return draft.getLocalBounds().contains(box) && !box.intersects(focus.expanded(6));
            };
            draft.setupButton.triggerClick();
            const bool first = waitFor([&]{ return visible(1); }, 1600);
            for (int i = 0; first && i < 4; ++i) draft.updateControls();
            check("home tutorial points to the real volume control without adjusting it",
                first && fits(draft.monitorGain.getBounds()) && quiet()
                && draft.screenshot(evidence.getChildFile("daily-tour-volume.png")).isEmpty());
            const bool second = press("tour-next") && waitFor([&]{return visible(2);}, 1400);
            check("the original power button remains unpressed under the connection step",
                second && fits(draft.start.getBounds()) && quiet()
                && draft.screenshot(evidence.getChildFile("daily-tour-connect.png")).isEmpty());
            const auto original = draft.getLocalBounds();
            if (second) fresh.setContentComponentSize(1280, 800);
            const bool third = press("tour-next") && waitFor([&]{return visible(3);}, 1400);
            if (second) fresh.setContentComponentSize(original.getWidth(), original.getHeight());
            check("returning to the original size leaves the first effect visible and untouched",
                third && fits(draft.getLocalArea(nullptr, draft.programmeReadout.actionScreenBounds())) && quiet()
                && draft.screenshot(evidence.getChildFile("daily-tour-effects.png")).isEmpty());
            const bool back = press("tour-previous") && waitFor([&]{return visible(2);}, 1400);
            const bool last = back && press("tour-next") && waitFor([&]{return visible(3);}, 1400);
            check("finish restores the tutorial key and closes the modal without starting the route",
                last && press("tour-next") && waitFor([&]{return !juce::Component::getCurrentlyModalComponent()
                    && draft.setupButton.hasKeyboardFocus(false);},1500) && quiet() && centreHits(draft.start));
            if (tour()) { press("tour-close"); waitFor([&]{return !tour();},1200); }
            draft.setupButton.triggerClick();
            const bool help = waitFor([&]{ return visible(1); }, 1400)
                && press("tour-details") && waitFor([&]{ return !tour() && draft.inspection == SystemControlView::Inspection::source
                    && draft.sourceSetup && draft.sourceSetup->isShowing(); }, 1900);
            check("connection troubleshooting remains directly reachable without opening a device",
                help && !draft.takeoverRequested && draft.defaultLease.canClose() && !draft.ownsRoute());
            if (draft.inspection == SystemControlView::Inspection::source) draft.hideInspection();
            if (tour()) { press("tour-close"); waitFor([&]{return !tour();},1200); }
        }
        {
            const auto staying = juce::JSON::toString(draft.preferences());
            const auto quiet = [&]
            {
                return !draft.ownsRoute() && !draft.ownsAuthoring() && !draft.takeoverRequested
                    && draft.defaultLease.canClose() && !draft.preferencesFile.exists()
                    && juce::JSON::toString(draft.preferences()) == staying;
            };
            auto& contact = draft.faceToggle;
            const auto click = [&](float fraction)
            {
                const auto when = juce::Time::getCurrentTime();
                const juce::Point<float> p(contact.getWidth() * fraction, contact.getHeight() * .5f);
                const juce::MouseEvent e(juce::Desktop::getInstance().getMainMouseSource(), p,
                    juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier), 1, 0, 0, 0, 0,
                    &contact, &contact, when, p, when, 1, false);
                contact.mouseDown(e);
                contact.mouseUp(e);
            };
            click(.25f);
            const bool left = draft.simpleListening() && quiet();
            click(.75f);
            const bool right = !draft.simpleListening() && draft.workspaceNodes.isShowing() && quiet();
            click(.75f);
            check("a full desk snapshot retains its own contacts during a face change",
                draft.screenshot(evidence.getChildFile("daily-expanded.png")).isEmpty());
            check("the two ends of the face switch select explicitly and tolerate a repeated tap",
                left && right && !draft.simpleListening() && quiet() && rails() == contacts);
            const bool keys = contact.keyPressed({juce::KeyPress::leftKey, 0, 0}) && draft.simpleListening()
                && contact.keyPressed({juce::KeyPress::leftKey, 0, 0}) && draft.simpleListening()
                && contact.keyPressed({juce::KeyPress::rightKey, 0, 0}) && !draft.simpleListening();
            click(.25f);
            check("one keyboard stop selects either panel with arrows and returns with the left contact",
                keys && draft.simpleListening() && quiet() && contact.hasKeyboardFocus(false) && rails() == contacts);
        }
        draft.faceToggle.onClick();
        check("the full desk keeps the face, rack, settings and guide contacts under the pointer",
              rails() == contacts && centreHits(draft.soundSettings) && centreHits(draft.workspaceMixer) && centreHits(draft.setupButton));
        check("one click exposes full device controls without leaving home",
            centreHits(draft.faceToggle) && centreHits(draft.workspaceNodes) && centreHits(draft.signalButton)
            && draft.defaultIngress.isShowing() && draft.deskManualPair.isShowing() && !draft.ownsRoute());
        // Pick one end in the isolated view only. Opening a new rack before
        // completing the second half of the wiring must keep the quiet start.
        const auto initialSetup = draft.start.getBounds();
        const auto initialManual = draft.deskManualPair.getBounds();
        const auto previousOutput = draft.output.getSelectedId();
        const auto outputItem = draft.output.getItemId(0);
        if (outputItem > 0) draft.output.setSelectedId(outputItem, juce::dontSendNotification);
        draft.updateControls();
        const auto freshRoot = static_cast<HWND>(fresh.getPeer()->getNativeHandle());
        const auto entryPoint = draft.workspaceMixer.getBounds().getCentre();
        const bool entryReachable = draft.workspaceMixer.isShowing() && draft.workspaceMixer.isEnabled()
            && draft.getComponentAt(entryPoint) == &draft.workspaceMixer;
        const auto openStarted = juce::Time::getMillisecondCounterHiRes();
        if (entryReachable) draft.workspaceMixer.onClick();
        const bool firstEffectPending = draft.workspacePending && draft.workspaceOpenFirstEffect;
        if (entryReachable) draft.workspaceMixer.onClick();
        check("repeated rack tab during cold open preserves the first-effect choice",
            entryReachable && firstEffectPending && draft.workspacePending && draft.workspaceOpenFirstEffect);
        check("cold navigation marks only the requested tab while the child starts",
            draft.workspaceMixer.getButtonText() == juce::String::fromUTF8("效果架…")
            && draft.workspaceMixer.getToggleState() && !draft.workspaceSystem.getToggleState()
            && !draft.workspaceNodes.getToggleState()
            && draft.workspaceSystem.getButtonText() == juce::String::fromUTF8("系统输出")
            && draft.workspaceNodes.getButtonText() == juce::String::fromUTF8("高级接线"));
        const auto coldSlot = nativeSlot(freshRoot);
        RECT pendingBounds {};
        const bool measuredCold = draft.showingCabinetStartup() && coldSlot && !IsWindowVisible(coldSlot)
            && GetClientRect(coldSlot, &pendingBounds) && draft.editButton.isShowing();
        check("Effect Rack on a fresh session opens its actual rack child without starting audio",
            entryReachable && waitFor([&] { return draft.surfaceAccepted && reportedView(nativeSlot(freshRoot)) == 2; }, 18000)
            && draft.hasEditingDraft() && !draft.ownsRoute());
        checks.getReference(checks.size() - 1).getDynamicObject()->setProperty("clickToAcceptedRackMs",
            juce::Time::getMillisecondCounterHiRes() - openStarted);
        check("accepted rack clears the waiting caption and lights the active tab",
            waitFor([&] { return !draft.workspacePending && draft.workspaceMixer.getToggleState()
                && draft.workspaceMixer.getButtonText() == juce::String::fromUTF8("效果架"); }));
        RECT readyBounds {};
        check("a stopped rack draws its first hidden frame at the admitted size and keeps the full desk exit until ready",
            measuredCold && coldSlot == nativeSlot(freshRoot) && GetClientRect(coldSlot, &readyBounds)
            && EqualRect(&pendingBounds, &readyBounds) && readyBounds.bottom > 0
            && !draft.start.isShowing() && !draft.editButton.isShowing() && !draft.wakingRack);
        const auto saved = evidence.getChildFile("existing-rack.aura");
        auto document = juce::JSON::parse(draft.authoringDirectory.getChildFile("cabinet-input.aura"));
        check("an unfinished first connection creates a quiet stereo editing session with no live route",
            (outputItem <= 0 || (draft.output.getSelectedId() == outputItem && !draft.noListeningDevicesChosen()))
            && double(document["master"]["gainDb"]) == -30.0 && !draft.ownsRoute() && !draft.takeoverRequested);
        draft.output.setSelectedId(previousOutput, juce::dontSendNotification);
        draft.updateControls();
        auto presentation = document["cabinetPresentation"];
        if (auto* settings = presentation.getDynamicObject()) settings->setProperty("mode", "node");
        const auto original = juce::JSON::toString(document);
        const bool copied = document.isObject() && presentation["mode"].toString() == "node" && saved.replaceWithText(original);
        const auto freshSlot = nativeSlot(freshRoot);
        const auto freshChild = freshSlot ? GetWindow(freshSlot, GW_CHILD) : nullptr;
        const auto childPid = draft.authored.processId;
        const auto childCreated = draft.authored.ownerCreated;
        const auto invokeIn = [&](SystemControlView& owner, HWND parent, const char* label,
                                  const juce::String& expectedVoicing = juce::String{}, bool libraryQuery = false)
        {
            const auto slot = nativeSlot(parent);
            const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
            const auto pid = owner.authored.processId;
            const auto created = owner.authored.ownerCreated;
            std::atomic<bool> completed{false};
            juce::var report;
            std::thread caller([&] {
                report = probeOwnedButton(child, pid, created, slot, juce::String::fromUTF8(label),
                                          UIA_ButtonControlTypeId, expectedVoicing, libraryQuery ? "搜索效果名称或用途" : "搜索听感或问题");
                completed.store(true, std::memory_order_release);
            });
            const auto ready = [&] { return completed.load(std::memory_order_acquire); };
            while (!ready()) waitFor(ready, 1500);
            caller.join();
            // The Invoke pattern queues JUCE's action on the separate child.
            waitFor([] { return false; }, 180);
            auto* row = new juce::DynamicObject();
            row->setProperty("name", juce::String::fromUTF8(label));
            row->setProperty("passed", bool(report["passed"])); row->setProperty("uia", report);
            checks.add(juce::var(row)); failed += !bool(report["passed"]);
            if (expectedVoicing.isNotEmpty())
                check(libraryQuery ? "the library keeps the search from the add surface" : "the attached editor displays the chosen listening phrase",
                      bool(report["searchMatched"]));
            return bool(report["passed"]);
        };
        const auto invoke = [&](const char* label) { return invokeIn(draft, freshRoot, label); };
        const bool openedDirectly = freshChild && childPid != GetCurrentProcessId() && childCreated && invoke("浏览全部效果");
        check("a fresh rack can open the full effects library", openedDirectly);
        const bool cancelled = openedDirectly && invoke("取消");
        check("the full library can return to the empty rack", cancelled);
        const bool chosen = cancelled && invoke("温暖染色");
        const bool returned = chosen && invoke("收起面板") && invoke("保存并返回");
        const auto adopted = draft.authoringDirectory.getChildFile("authored-session.aura");
        const bool accepted = returned && waitFor([&] { return draft.session == adopted && !draft.hasEditingDraft(); }, 12000);
        ProcessGraph loaded; PluginLibrary library;
        const bool loadedSaved = accepted && loaded.loadSession(juce::JSON::parse(adopted), library).isEmpty();
        check("native buttons add Warmth, return and save exactly one machine while System remains stopped",
            loadedSaved && loaded.lanes[0]->slots.size() == 1 && loaded.lanes[0]->slots[0]->builtin == "Warmth"
            && loaded.routingConnections().size() == 4 && draft.workspace == SystemControlView::Workspace::system
            && !draft.ownsRoute() && !draft.route.snapshot().processId && draft.defaultLease.canClose()
            && !draft.takeoverRequested && saved.loadFileAsString() == original);
        const auto& savedReadout = draft.programmeReadout.data();
        check("the real save return displays the added effect on the stopped system page",
            accepted && draft.programmeReadout.isShowing() && savedReadout.source == ProgrammeReadout::Source::saved
            && savedReadout.rows.size() == 1 && savedReadout.rows.front().machines.size() == 1
            && savedReadout.rows.front().machines.front().name == juce::String::fromUTF8("温暖染色")
            && draft.screenshot(evidence.getChildFile("native-first-effect-saved.png")).isEmpty());
        const auto beforeEditing = adopted.loadFileAsString();
        const bool stayedOnInterface = draft.start.getBounds() == initialSetup
            && draft.deskManualPair.getBounds() == initialManual && draft.deskManualPair.isShowing()
            && !draft.output.isVisible() && !draft.source.isVisible();
        const bool readyForSetup = accepted && waitFor([&] { return !draft.deviceQueriesPending(); }, 12000);
        const bool setupKey = readyForSetup && draft.start.isShowing() && draft.start.isEnabled()
            && draft.start.getProperties()["auraButtonRole"].toString() == "wiring"
            && draft.start.getButtonText() == juce::String::fromUTF8("设置系统声音")
            && draft.getComponentAt(draft.start.getBounds().getCentre()) == &draft.start;
        check("adding the first effect before wiring keeps the quiet starting level and the same setup key",
            loadedSaved && loaded.master.gainDb.load() == -30.0f && draft.stoppedMasterGain() == -30.0f
            && loaded.presentation()["quietMasterReset"].isBool() && bool(loaded.presentation()["quietMasterReset"])
            && draft.monitorGain.getDoubleClickReturnValue() == -30.0
            && draft.programmeReadout.data().title == juce::String::fromUTF8("我的效果架")
            && setupKey && !draft.firstStartAction.isVisible()
            && draft.screenshot(evidence.getChildFile("native-first-effect-ready.png")).isEmpty());
        check("the setup key and device disclosure stay in their original slots through save and discovery",
            stayedOnInterface && setupKey && draft.start.getBounds() == initialSetup
            && draft.deskManualPair.getBounds() == initialManual && draft.deskManualPair.isEnabled()
            && !draft.output.isVisible() && !draft.source.isVisible());
        const auto beforeSetup = juce::JSON::toString(draft.preferences());
        if (draft.deskManualPair.isShowing()) draft.deskManualPair.onClick();
        const auto outputBox = draft.output.getBounds();
        const bool expanded = draft.output.isShowing() && draft.source.isShowing();
        {
            const juce::ScopedValueSetter<bool> waiting(draft.endpointDeviceListChangesPending, true);
            draft.updateControls();
            check("a device scan keeps an expanded manual pair stable without enabling startup",
                expanded && !draft.start.isEnabled() && draft.start.getBounds() == initialSetup
                && !draft.deskManualPair.isEnabled() && draft.deskManualPair.getToggleState()
                && draft.output.isShowing() && draft.output.getBounds() == outputBox && !draft.ownsRoute());
        }
        draft.updateControls();
        if (draft.deskManualPair.isShowing()) draft.deskManualPair.onClick();
        check("manual choices fold back after the scan without changing the preserved sound",
            draft.start.isEnabled() && draft.start.getBounds() == initialSetup && !draft.source.isVisible()
            && !draft.output.isVisible() && juce::JSON::toString(draft.preferences()) == beforeSetup);
        if (setupKey) draft.start.onClick();
        const auto* setup = draft.systemWiring.get();
        // The endpoint scan may have supplied a complete suggestion before
        // the window attaches. In either state the hidden playback selector
        // must surrender its space immediately, before the first resize.
        const bool suggested = setup && setup->usesInlineRoute() && setup->showsConnectionPreview()
            && !setup->foldedConnection() && setup->connectAndListen.isShowing() && setup->selectOnly.isShowing()
            && setup->stopPlaybackPolicy.isShowing() && draft.holdDirectOutput && !draft.ownsRoute();
        check("first attachment uses the whole input column without waiting for a window resize",
            setup && (setup->usesSelectorRow() || suggested) && !setup->playback.isVisible()
            && setup->input.isShowing() && setup->physical.isShowing() && setup->choosePreset.isShowing()
            && setup->input.getX() == setup->getWidth() - setup->physical.getRight()
            && std::abs(setup->input.getWidth() - setup->physical.getWidth()) <= 1
            && setup->input.getRight() < setup->choosePreset.getX()
            && setup->choosePreset.getRight() < setup->physical.getX());
        check("the saved first effect opens setup without a start, a device change or replacing the saved rack",
            setupKey && draft.inspection == SystemControlView::Inspection::wiring && !draft.start.isEnabled()
            && draft.session == adopted && adopted.loadFileAsString() == beforeEditing
            && !draft.preparedSystemWiring && !draft.takeoverRequested && !draft.ownsRoute()
            && !draft.route.snapshot().processId && draft.defaultLease.canClose()
            && juce::JSON::toString(draft.preferences()) == beforeSetup
            && draft.screenshot(evidence.getChildFile("native-first-effect-wiring.png")).isEmpty());
        if (draft.inspection == SystemControlView::Inspection::wiring) draft.hideInspection();
        if (draft.faceToggle.isShowing()) draft.faceToggle.onClick();
        check("compact resume keeps the saved effect, quiet level and original output without transport changes",
            draft.simpleListening() && centreHits(draft.start) && centreHits(draft.faceToggle)
            && draft.start.getButtonText() == juce::String::fromUTF8("设置输入和输出")
            && draft.frontStatus.getText() == juce::String::fromUTF8("Windows 当前输出  ·  机架未接入")
            && draft.frontDevice.getTitle().contains(juce::String::fromUTF8("核对输入和输出"))
            && draft.session == adopted && adopted.loadFileAsString() == beforeEditing
            && draft.stoppedMasterGain() == -30.f && !draft.preparedSystemWiring && !draft.ownsRoute()
            && draft.screenshot(evidence.getChildFile("daily-saved.png")).isEmpty());
        const bool directEdit = accepted && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("调节效果")
            && draft.getComponentAt(draft.programmeReadout.getBounds().getCentre()) == &draft.programmeReadout;
        const auto openSavedEffect = [&] {
            const auto previous = draft.authored.processId;
            draft.programmeReadout.triggerClick();
            return waitFor([&] { return draft.surfaceAccepted && !draft.workspacePending
                && draft.hasEditingDraft() && draft.authored.processId != previous; }, 18000);
        };
        const auto stayedStopped = [&] {
            return draft.session == adopted && adopted.loadFileAsString() == beforeEditing && !draft.ownsRoute()
                && !draft.route.snapshot().processId && !draft.takeoverRequested && draft.defaultLease.canClose();
        };
        const bool cleanOpened = directEdit && openSavedEffect();
        const auto unusedSnapshot = draft.authoringDirectory.getChildFile("authored-session.aura");
        const auto goHome = [&] {
            if (!centreHits(draft.workspaceSystem)
                || draft.workspaceSystem.getButtonText() != juce::String::fromUTF8("返回主页")) return false;
            draft.workspaceSystem.triggerClick();
            return true;
        };
        const bool cleanReturn = cleanOpened && goHome() && waitFor([&] {
            return !draft.hasEditingDraft() && draft.authoringOutcomeHandled && !draft.workspacePending
                && draft.workspace == SystemControlView::Workspace::system;
        }, 12000);
        check("an unchanged effect inspection returns to the saved sound without a draft, a save or an audio start",
            cleanReturn && stayedStopped() && nativeSlot(freshRoot) == nullptr
            && draft.authored.routeStatus["reason"].toString() == "session-unchanged"
            && (unusedSnapshot.getSize() == 0) && draft.programmeReadout.isShowing()
            && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("调节效果")
            && draft.screenshot(evidence.getChildFile("native-direct-return-unchanged.png")).isEmpty());
        const bool editorReady = cleanReturn && openSavedEffect();
        const auto editSlot = nativeSlot(freshRoot);
        const auto editChild = editSlot ? GetWindow(editSlot, GW_CHILD) : nullptr;
        const auto editPid = draft.authored.processId;
        const auto editCreated = draft.authored.ownerCreated;
        const auto sameDraft = [&] {
            return editChild && editCreated && draft.hasEditingDraft() && nativeSlot(freshRoot) == editSlot
                && GetParent(editChild) == editSlot && draft.authored.processId == editPid
                && draft.authored.ownerCreated == editCreated && stayedStopped();
        };
        const auto editDrive = [&](bool verifyOnly) {
            juce::var report;
            std::atomic<bool> completed{false};
            std::thread caller([&] {
                report = probeBuiltinEditorValue(editChild, editPid, 2.0, BuiltinProbeControl::warmthDrive, verifyOnly);
                completed.store(true, std::memory_order_release);
            });
            const auto ready = [&] { return completed.load(std::memory_order_acquire); };
            while (!ready()) waitFor(ready, 1500);
            caller.join();
            evidence.getChildFile(verifyOnly ? "warmth-drive-resumed.json" : "warmth-drive-edit.json")
                .replaceWithText(juce::JSON::toString(report));
            return bool(report["passed"]);
        };
        const bool changed = editorReady && editDrive(false);
        const bool parked = changed && goHome() && waitFor([&] {
            return draft.workspace == SystemControlView::Workspace::system && !draft.workspacePending
                && !draft.authoringVisible && !IsWindowVisible(editSlot);
        });
        check("changing Warmth Drive returns directly to System and parks the same draft",
            parked && sameDraft() && draft.programmeReadout.isShowing()
            && draft.programmeReadout.actionCaption() == juce::String::fromUTF8("继续调音")
            && draft.screenshot(evidence.getChildFile("native-direct-effect-return.png")).isEmpty());
        const auto draftChoices = [&]
        {
            const auto resume = draft.programmeReadout.actionScreenBounds();
            const auto save = draft.firstStartAction.getScreenBounds();
            return draft.simpleDraftReview() && draft.firstStartAction.isShowing() && draft.firstStartAction.isEnabled()
                && draft.firstStartAction.getButtonText() == juce::String::fromUTF8("保存修改")
                && !draft.start.isVisible() && !draft.start.isEnabled() && !draft.inputPairPlayback.isVisible()
                && !save.intersects(draft.start.getScreenBounds()) && !save.intersects(draft.sessionButton.getScreenBounds())
                && !save.intersects(draft.feedback.getScreenBounds())
                && resume.getRight() < save.getX() && resume.getCentreY() == save.getCentreY()
                && save.getHeight() >= 40 && resume.getHeight() >= 40;
        };
        check("the stopped home places Save beside Continue and clears inert Power and setup", parked && draftChoices() && sameDraft());
        if (parked) draft.programmeReadout.triggerClick();
        const bool resumed = parked && waitFor([&] { return draft.authoringVisible && !draft.workspacePending
            && IsWindowVisible(editSlot) && reportedView(editSlot) == 2; }) && sameDraft();
        const bool sameMachine = resumed && editDrive(true);
        bool visibleResume = false;
        check("Continue editing opens the changed Warmth panel directly on the same child",
            sameMachine && captureChild(editChild, evidence.getChildFile("native-warmth-resumed.png"), visibleResume));
        const auto changedSnapshot = draft.authoringDirectory.getChildFile("authored-session.aura");
        const bool savedChange = sameMachine && invoke("保存并返回") && waitFor([&] {
            return !draft.hasEditingDraft() && draft.session == changedSnapshot && draft.session != adopted;
        }, 12000);
        ProcessGraph reloaded;
        const auto* warmth = savedChange && reloaded.loadSession(juce::JSON::parse(changedSnapshot), library).isEmpty()
            && !reloaded.lanes.empty() && reloaded.lanes[0]->slots.size() == 1
            ? dynamic_cast<const Builtin*>(reloaded.lanes[0]->slots[0]->processor.get()) : nullptr;
        check("Continue editing resumes the same mixer and saving retains the changed Warmth Drive value",
            warmth && warmth->type == "Warmth" && warmth->amount->get() == 2.0f
            && adopted.loadFileAsString() == beforeEditing && !draft.ownsRoute() && draft.defaultLease.canClose());
        const auto editedFile = draft.session;
        check("a user level change keeps setup reachable and preserves the saved rack at its original level",
            warmth && waitFor([&] { return !draft.deviceQueriesPending(); }, 12000)
            && draft.setStoppedMasterGain(-37.5f) && draft.session != editedFile
            && draft.stoppedMasterGain() == -37.5f && double(juce::JSON::parse(editedFile)["master"]["gainDb"]) == -30.0
            && draft.start.isEnabled() && draft.firstPowerOpensWiring() && !draft.ownsRoute());
        // Keep testing the expanded rack's original direct path, too.
        if (draft.simpleListening()) draft.faceToggle.onClick();
        const auto beforeAdd = draft.session, snapshotFile = draft.authoringDirectory.getChildFile("authored-session.aura");
        const auto previousBytes = beforeAdd.loadFileAsString();
        auto* more = findButton(draft.programmeReadout, "programme-append-saved");
        const bool canAppend = more && more->isShowing() && more->isEnabled() && draft.programmeReadout.data().singleSavedInsert()
            && draft.getComponentAt(draft.getLocalPoint(more, more->getLocalBounds().getCentre())) == more;
        if (canAppend) more->triggerClick();
        const bool picker = canAppend && waitFor([&] {
            return draft.surfaceAccepted && !draft.workspacePending && reportedView(nativeSlot(freshRoot)) == 2
                && draft.authoringDirectory.getChildFile("authored-session.aura") != snapshotFile;
        }, 18000);
        const auto addSettings = juce::JSON::parse(draft.authoringDirectory.getChildFile("authoring.json"));
        check("the second effect opens its picker directly and cancel keeps the edited rack and level",
            picker && !addSettings.hasProperty("initialSavedBuiltin") && !addSettings.hasProperty("initialSavedInstance")
            && !addSettings.hasProperty("liveDraft") && invoke("取消") && draft.hasEditingDraft()
            && draft.session == beforeAdd && beforeAdd.loadFileAsString() == previousBytes && !draft.ownsRoute()
            && !draft.takeoverRequested && draft.defaultLease.canClose());
        draft.requestClose();
        check("the new rack draft closes through the normal owner path", waitFor([&] { return draft.canClose(); }, 12000));
        NavigationWindow editing; auto& existing = editing.view();
        existing.preferencesFile = evidence.getChildFile("existing-rack-settings.json");
        existing.stateRoot = evidence.getChildFile("existing-rack-state").getChildFile("routes");
        existing.stateRoot.createDirectory(); existing.session = {}; existing.recentSessions.clear();
        // Use the real stopped preset menu and its delayed completion.
        // A result that arrives after leaving this page must be inert.
        existing.setListeningFace(SystemControlView::ListeningFace::compact);
        if (copied) existing.recentSessions.add(saved.getFullPathName());
        existing.showSoundSettings(true);
        existing.settingsProcessing.onClick();
        const auto chooseRecent = [&](bool navigateAway) {
            if (!copied || !existing.processingPreset.isShowing() || !existing.processingPreset.isEnabled()) return false;
            existing.processingPreset.grabKeyboardFocus();
            existing.processingPreset.onClick();
            auto* popup = juce::Component::getCurrentlyModalComponent();
            if (!popup || !existing.isParentOf(popup)) return false;
            if (navigateAway) existing.selectSettingsSection(SystemControlView::SettingsSection::application);
            popup->exitModalState(10);
            const auto finished = std::make_shared<bool>(false);
            juce::MessageManager::callAsync([finished] { *finished = true; });
            return waitFor([&] { return *finished && !juce::Component::getCurrentlyModalComponent(); }, 1200);
        };
        check("a late processing preset reply cannot replace a rack after a tab change",
            chooseRecent(true) && existing.session == juce::File() && !existing.ownsRoute() && !existing.ownsAuthoring()
            && !existing.processingPreset.isVisible() && !existing.oversampling.isVisible());
        existing.settingsProcessing.onClick();
        const auto selectorSlot = existing.processingPreset.getBounds();
        check("selecting a saved preset replaces the key in place with its real oversampling control",
            chooseRecent(false) && waitFor([&] { return existing.session == saved && existing.oversampling.isEnabled()
                && existing.oversampling.isShowing() && existing.oversampling.hasKeyboardFocus(true); }, 1200)
            && existing.oversampling.getBounds() == selectorSlot && existing.oversampling.getSelectedId() > 0
            && !existing.processingPreset.isVisible() && !existing.ownsRoute() && !existing.ownsAuthoring()
            && !existing.takeoverRequested && existing.defaultLease.canClose() && saved.loadFileAsString() == original
            && existing.screenshot(evidence.getChildFile("daily-preset-selected.png")).isEmpty());
        existing.showSoundSettings(false);
        existing.setListeningFace(SystemControlView::ListeningFace::instrument);
        const auto existingRoot = static_cast<HWND>(editing.getPeer()->getNativeHandle());
        if (existing.editButton.isEnabled()) existing.editButton.onClick();
        check("Edit from System opens the effects rack in the actual child without touching the saved scene",
            copied && waitFor([&] { return existing.surfaceAccepted && reportedView(nativeSlot(existingRoot)) == 2; }, 18000)
            && existing.hasEditingDraft() && !existing.ownsRoute() && saved.loadFileAsString() == original);
        existing.requestClose();
        check("existing rack closes and leaves its saved scene untouched",
            waitFor([&] { return existing.canClose(); }, 12000) && saved.loadFileAsString() == original);
        {
            NavigationWindow quick;
            auto& desk = quick.view();
            desk.preferencesFile = evidence.getChildFile("daily-inserts.json");
            desk.stateRoot = evidence.getChildFile("daily-inserts").getChildFile("routes");
            desk.stateRoot.createDirectory(); desk.session = {}; desk.recentSessions.clear();
            desk.setListeningFace(SystemControlView::ListeningFace::compact);
            const auto frame = static_cast<HWND>(quick.getPeer()->getNativeHandle());
            const auto panel = []() -> juce::Component* {
                auto* box = juce::Component::getCurrentlyModalComponent();
                return box ? box->findChildWithID("listening-effects") : nullptr;
            };
            const auto before = desk.prepareFirstConnection() && waitFor([&] {
                return !desk.deviceQueriesPending() && desk.canNavigateStoppedProgramme();
            }, 12000);
            const auto silent = [&] {
                return !desk.ownsRoute() && !desk.route.snapshot().processId && desk.defaultLease.canClose()
                    && !desk.takeoverRequested && !desk.source.getSelectedId() && !desk.output.getSelectedId();
            };
            const auto showTray = [&] {
                desk.programmeReadout.triggerClick();
                return waitFor([&] { return panel() != nullptr; });
            };
            const auto untouched = juce::JSON::toString(desk.preferences());
            const bool open = before && showTray();
            auto* cancel = open ? findButton(*panel(), "listening-cancel") : nullptr;
            auto* catalog = open ? findButton(*panel(), "listening-library") : nullptr;
            auto* search = open ? findButton(*panel(), "listening-find") : nullptr;
            const auto hit = [&](juce::Component* key) {
                if (!key || !key->isShowing() || !key->isEnabled()) return false;
                const auto at = desk.getLocalArea(key, key->getLocalBounds());
                return desk.getLocalBounds().contains(at) && desk.getComponentAt(at.getCentre()) == key;
            };
            check("the first effect key offers listening choices, search and plugins before starting an editor",
                open && desk.screenshot(evidence.getChildFile("daily-effects.png")).isEmpty()
                && hit(cancel) && hit(catalog) && hit(search) && hit(findButton(*panel(), "listening-add-Warmth"))
                && hit(findButton(*panel(), "listening-add-__curve_minimum__")) && !desk.ownsAuthoring() && silent());
            if (cancel) cancel->triggerClick();
            const auto cancelled = cancel && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); });
            check("cancelling the chooser leaves the rack empty with no sound, device or preference changes",
                cancelled && silent() && !desk.ownsAuthoring() && desk.session == juce::File()
                && !desk.preferencesFile.exists() && juce::JSON::toString(desk.preferences()) == untouched);
            auto* const chooserRoot = cancelled && showTray() ? panel() : nullptr;
            const juce::Component::SafePointer<juce::Component> inlineSearch = chooserRoot ? chooserRoot->findChildWithID("listening-start") : nullptr;
            auto* const field = inlineSearch ? dynamic_cast<juce::TextEditor*>(inlineSearch->findChildWithID("listening-start-query")) : nullptr;
            auto* const results = inlineSearch ? dynamic_cast<juce::ListBox*>(inlineSearch->findChildWithID("listening-start-results")) : nullptr;
            auto* const confirm = inlineSearch ? findButton(*inlineSearch.getComponent(), "listening-start-add") : nullptr;
            auto* const first = chooserRoot ? findButton(*chooserRoot, "listening-add-Warmth") : nullptr;
            const auto fieldWhere = [&] { return desk.getLocalArea(field, field->getLocalBounds()); };
            const auto fieldHere = field ? fieldWhere() : juce::Rectangle<int>();
            const auto together = [&] { return field && results && confirm && first && panel() == chooserRoot
                && fieldWhere() == fieldHere && silent() && !desk.ownsAuthoring() && !desk.preferencesFile.exists()
                && juce::JSON::toString(desk.preferences()) == untouched; };
            auto* firstCard = chooserRoot ? findButton(*chooserRoot, "listening-add-intuitive-tone") : nullptr;
            const bool keyboard = together() && firstCard && field->hasKeyboardFocus(true)
                && desk.getPeer() && desk.getPeer()->handleKeyPress(juce::KeyPress(juce::KeyPress::downKey))
                && firstCard->hasKeyboardFocus(true) && !results->isShowing();
            check("typing is ready on open and Down moves to the first effect without adding it", keyboard && together());
            const auto findContact = [&](const char* id) { return panel() ? findButton(*panel(), id) : nullptr; };
            auto* eqBank = findContact("listening-bank-1");
            auto* mixBank = findContact("listening-bank-2");
            auto* commonBank = findContact("listening-bank-0");
            if (hit(eqBank)) eqBank->triggerClick();
            const bool eqContacts = waitFor([&] { return hit(findContact("listening-add-parametric-eq-linear")); })
                && together() && hit(findContact("listening-add-parametric-eq-linear-short"))
                && hit(findContact("listening-add-High-pass")) && hit(findContact("listening-add-dynamic-eq"))
                && hit(findContact("listening-add-parametric-eq")) && !hit(first) && hit(eqBank)
                && eqBank->getToggleState() && !results->isShowing();
            check("EQ including both linear phase options is browsable without opening a worker",
                eqContacts && desk.screenshot(evidence.getChildFile("daily-equalisers.png")).isEmpty());
            if (eqContacts && first->onClick) first->onClick(); // stale click from the old bank
            if (eqContacts) eqBank->grabKeyboardFocus();
            const bool mixes = eqContacts && chooserRoot->keyPressed(juce::KeyPress(juce::KeyPress::rightKey))
                && waitFor([&] { return hit(findContact("listening-add-stereo-field")); })
                && together() && hit(mixBank) && mixBank->hasKeyboardFocus(false) && mixBank->getToggleState()
                && hit(findContact("listening-add-loudness-meter")) && hit(findContact("listening-add-stereo-compressor"))
                && hit(findContact("listening-add-peak-limiter")) && hit(findContact("listening-add-spectrum-analyzer"))
                && hit(findContact("listening-add-channel-alignment")) && !hit(first);
            check("arrow navigation reaches stereo dynamics and meters without accepting a stale contact",
                mixes && desk.screenshot(evidence.getChildFile("daily-mixing-tools.png")).isEmpty());
            if (hit(commonBank)) commonBank->triggerClick();
            check("one tap returns to the six common effects in the same chooser",
                waitFor([&] { return hit(first); }) && together() && hit(commonBank) && commonBank->getToggleState());
            const bool beforeTyping = together() && hit(first) && !results->isShowing() && !confirm->isShowing()
                && desk.getLocalBounds().contains(fieldHere)
                && chooserRoot->keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0})
                && field->hasKeyboardFocus(true);
            if (beforeTyping) field->setText(juce::String::fromUTF8("低音"));
            const bool three = beforeTyping && waitFor([&] { return results->isShowing() && results->getListBoxModel()->getNumRows() == 3; })
                && together() && !first->isShowing() && !confirm->isEnabled() && !results->getBounds().intersects(confirm->getBounds());
            check("an inline topic offers directions in the same chooser before creating a draft",
                three && desk.screenshot(evidence.getChildFile("daily-listening-topic.png")).isEmpty());
            if (three) field->setText(juce::String::fromUTF8("人声听不清"));
            const bool phraseReady = three && waitFor([&] { return confirm->isEnabled(); })
                && together() && results->getListBoxModel()->getNumRows() == 1 && hit(confirm);
            check("a specific phrase can be reviewed without a stack of modals or an automatic change",
                phraseReady && desk.screenshot(evidence.getChildFile("daily-listening-match.png")).isEmpty());
            if (phraseReady) field->setText("EQ");
            const bool named = phraseReady && waitFor([&] { return hit(confirm) && confirm->getButtonText().contains("EQ"); })
                && together() && results->getListBoxModel()->getNumRows() == 1;
            check("the same field also identifies an effect by name without editing or opening another window",
                named && desk.screenshot(evidence.getChildFile("daily-effect-name.png")).isEmpty());
            if (named) field->setText("Linear Phase EQ");
            const bool linear = named && waitFor([&] { return hit(confirm)
                && confirm->getButtonText().contains(juce::String::fromUTF8("线性相位")); });
            check("the English linear phase alias shows one explicit latency warning before any change", linear
                && together() && results->getListBoxModel()->getNumRows() == 1
                && results->getListBoxModel()->getNameForRow(0).contains(juce::String::fromUTF8("延迟")));
            if (phraseReady) field->setText("no-such-listening-control");
            const bool miss = phraseReady && waitFor([&] { return results->getListBoxModel()->getNumRows() == 0 && !confirm->isEnabled(); })
                && hit(findButton(*inlineSearch.getComponent(), "listening-search-library")) && !results->isShowing()
                && desk.screenshot(evidence.getChildFile("daily-lookup-plugin.png")).isEmpty()
                && together() && desk.getPeer() && desk.getPeer()->handleKeyPress(juce::KeyPress(juce::KeyPress::escapeKey));
            const bool backToCards = miss && waitFor([&] { return field->isEmpty() && !results->isShowing() && hit(first); });
            check("Escape after a miss removes stale targets and returns to the same six effects",
                backToCards && together() && !confirm->isShowing());
            auto* findKey = panel() ? findButton(*panel(), "listening-find") : nullptr;
            if (inlineSearch && hit(findKey)) findKey->triggerClick();
            auto* closeSearch = inlineSearch ? findButton(*inlineSearch.getComponent(), "listening-start-cancel") : nullptr;
            const bool found = inlineSearch && findKey && waitFor([&] { return hit(closeSearch); }) && together()
                && results->getListBoxModel()->getNumRows() == 6 && !hit(first);
            if (found) closeSearch->triggerClick();
            const bool common = found && waitFor([&] { return hit(first); }) && together();
            auto* closeTray = panel() ? findButton(*panel(), "listening-cancel") : nullptr;
            if (closeTray) closeTray->triggerClick();
            const bool returnedHome = common && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); });
            check("examples and common effects share the same dismissible chooser",
                returnedHome && silent() && desk.simpleListening() && !desk.ownsAuthoring() && !desk.preferencesFile.exists());
            const auto query = juce::String::fromUTF8("五段均衡");
            auto* librarySearch = returnedHome && showTray() ? panel()->findChildWithID("listening-start") : nullptr;
            auto* input = librarySearch ? dynamic_cast<juce::TextEditor*>(librarySearch->findChildWithID("listening-start-query")) : nullptr;
            auto* libraryKey = librarySearch ? findButton(*librarySearch, "listening-search-library") : nullptr;
            if (input) input->setText(query);
            auto* directKey = librarySearch ? findButton(*librarySearch, "listening-start-add") : nullptr;
            const bool catalogueReady = input && waitFor([&] { return hit(libraryKey) && hit(directKey) && directKey->getButtonText().contains(query); })
                && !desk.ownsAuthoring() && silent() && desk.screenshot(evidence.getChildFile("daily-search-all.png")).isEmpty();
            if (catalogueReady) libraryKey->triggerClick();
            const bool openingLibrary = catalogueReady && waitFor([&] { return desk.showingCabinetStartup() || desk.surfaceAccepted; })
                && desk.showingCabinetStartup();
            check("opening the library from daily listening leaves a single Home contact and no idle power switch",
                openingLibrary && desk.wakingRack && desk.openingSubject == juce::String::fromUTF8("效果库")
                && !desk.start.isShowing() && !desk.editButton.isShowing()
                && desk.feedback.getHeight() == 24 && hit(&desk.workspaceSystem)
                && desk.workspaceSystem.getButtonText() == juce::String::fromUTF8("返回主页") && silent()
                && desk.screenshot(evidence.getChildFile("daily-rack-opening.png")).isEmpty());
            const bool inLibrary = catalogueReady && waitFor([&] { return desk.surfaceAccepted && !desk.workspacePending
                && desk.hasEditingDraft() && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto catalogFile = desk.authoringDirectory.getChildFile("authored-session.aura");
            const bool back = inLibrary && invokeIn(desk, frame, "取消", query, true) && waitFor([&] {
                return desk.simpleListening() && !desk.workspacePending && !desk.ownsAuthoring();
            }, 12000);
            check("cancelling the full plugin library returns to the untouched listening face",
                back && !desk.wakingRack && desk.session == juce::File() && silent() && catalogFile.getSize() == 0
                && desk.authored.routeStatus["reason"] == juce::var("session-unchanged"));
            auto* pick = desk.simpleListening() && showTray() ? findButton(*panel(), "listening-add-Warmth") : nullptr;
            if (pick) pick->triggerClick();
            check("a direct effect names its destination immediately without showing the query or starting audio",
                pick && waitFor([&] { return desk.showingCabinetStartup() || desk.surfaceAccepted; })
                && desk.showingCabinetStartup() && desk.openingSubject == juce::String::fromUTF8("温暖染色") && silent());
            const bool editing = pick && waitFor([&] { return desk.surfaceAccepted && !desk.workspacePending
                && desk.hasEditingDraft() && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto config = juce::JSON::parse(desk.authoringDirectory.getChildFile("authoring.json"));
            const auto target = desk.authoringDirectory.getChildFile("authored-session.aura");
            check("choosing Warmth opens one stopped draft, without saving or selecting endpoints",
                editing && desk.openingSubject.isEmpty() && silent() && desk.session == juce::File()
                // The isolated editor exclusively reserves a new, empty file.
                && target.existsAsFile() && target.getSize() == 0 && !desk.preferencesFile.exists()
                && config["firstListeningChoice"] == juce::var("Warmth")
                && config["focusedPanel"] == juce::var(true) && !config.hasProperty("liveDraft"));
            const auto editorProcess = desk.authored.processId;
            const auto toolContact = desk.faceToggle.getBounds();
            const auto compactRail = [&] {
                return hit(&desk.workspaceSystem) && desk.workspaceSystem.getButtonText() == juce::String::fromUTF8("返回主页")
                    && hit(&desk.setupButton) && hit(&desk.faceToggle)
                    && desk.faceToggle.getButtonText() == juce::String::fromUTF8("更多工具")
                    && !desk.workspaceMixer.isShowing() && !desk.workspaceNodes.isShowing()
                    && !desk.signalButton.isShowing() && !desk.soundSettings.isShowing();
            };
            const bool closedRail = editing && compactRail();
            check("compact authoring leaves Home, Tools and Tutorial on the parent rail", closedRail
                && desk.screenshot(evidence.getChildFile("daily-frame.png")).isEmpty());
            if (closedRail) desk.faceToggle.onClick();
            desk.updateControls();
            const bool toolsOut = closedRail && hit(&desk.workspaceNodes) && hit(&desk.signalButton)
                && hit(&desk.soundSettings) && hit(&desk.faceToggle) && hit(&desk.setupButton)
                && hit(&desk.workspaceSystem) && desk.faceToggle.getBounds() == toolContact
                && !desk.liveAuditionStatus.getBounds().intersects(desk.signalButton.getBounds())
                && !desk.liveAuditionStatus.getBounds().intersects(desk.workspaceNodes.getBounds());
            check("extra tools unfold in the same rail without moving the editor or taking over audio",
                toolsOut && desk.authored.processId == editorProcess && silent() && !desk.workspacePending);
            if (desk.rackToolsOpen) desk.faceToggle.onClick();
            check("folding tools again returns to the same unsaved instrument",
                compactRail() && desk.authored.processId == editorProcess && desk.hasEditingDraft()
                && desk.session == juce::File{} && target.getSize() == 0 && silent());
            const bool savedDirect = editing && invokeIn(desk, frame, "保存并返回")
                && waitFor([&] { return desk.session == target && !desk.ownsAuthoring(); }, 12000);
            ProcessGraph chain; PluginLibrary plugins;
            check("save directly from the effect returns to the same face with one Warmth and the quiet master",
                savedDirect && desk.simpleListening() && silent() && desk.stoppedMasterGain() == -30.f
                && chain.loadSession(juce::JSON::parse(target), plugins).isEmpty()
                && !chain.lanes.empty() && chain.lanes[0]->slots.size() == 1
                && chain.lanes[0]->slots[0]->builtin == "Warmth" && chain.routingConnections().size() == 4);
            const auto priorRack = target.loadFileAsString();
            const auto insertNext = [&]() {
                auto* add = findButton(desk.programmeReadout, "programme-append-saved");
                if (!hit(add)) return false;
                add->triggerClick();
                return waitFor([&] { return panel() != nullptr; });
            };
            const bool nextOpen = savedDirect && waitFor([&] { return desk.canNavigateStoppedProgramme(); })
                && insertNext();
            desk.updateControls();
            auto* chooser = nextOpen ? panel() : nullptr;
            auto* stopAdd = chooser ? findButton(*chooser, "listening-cancel") : nullptr;
            const auto* modal = juce::Component::getCurrentlyModalComponent();
            bool layered = modal && chooser && modal->isParentOf(chooser);
            if (layered)
                for (auto* key : std::array<juce::Component*, 3>{&desk.workspaceMixer, &desk.setupButton, &desk.faceToggle})
                {
                    const auto shared = desk.getLocalArea(chooser, chooser->getLocalBounds().reduced(4))
                                            .getIntersection(key->getBounds());
                    if (!key->isShowing() || shared.isEmpty()) continue;
                    const auto* top = desk.getComponentAt(shared.getCentre());
                    layered &= top && (top == modal || modal->isParentOf(top));
                }
            check("refresh never raises navigation through the effect chooser", layered && hit(stopAdd));
            check("adding another effect offers the same choices beside the rack before opening an editor",
                nextOpen && hit(stopAdd) && hit(findButton(*panel(), "listening-add-crossfeed"))
                && hit(findButton(*panel(), "listening-library")) && hit(findButton(*panel(), "listening-find"))
                && panel()->getDescription().contains(juce::String::fromUTF8("温暖染色"))
                && !desk.ownsAuthoring() && silent()
                && desk.screenshot(evidence.getChildFile("daily-next.png")).isEmpty());
            if (stopAdd) stopAdd->triggerClick();
            const bool unchanged = stopAdd && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); })
                && desk.session == target && target.loadFileAsString() == priorRack && !desk.ownsAuthoring() && silent();
            check("cancelling an append leaves the existing rack and master untouched", unchanged && desk.stoppedMasterGain() == -30.f);
            const auto submitQuery = [&](const juce::String& query, const juce::String& label) {
                if (!insertNext()) return false;
                const juce::Component::SafePointer<juce::Component> edit = panel()->findChildWithID("listening-start");
                auto* input = edit ? dynamic_cast<juce::TextEditor*>(edit->findChildWithID("listening-start-query")) : nullptr;
                auto* action = edit ? findButton(*edit.getComponent(), "listening-start-add") : nullptr;
                if (!input || !action || !input->isShowing()) return false;
                input->setText(query);
                if (!waitFor([&] { return edit && hit(action) && action->getButtonText().contains(label); })
                    || desk.ownsAuthoring() || !silent()) return false;
                action->triggerClick();
                return true;
            };
            const bool another = unchanged && submitQuery("crossfeed", juce::String::fromUTF8("耳机空间"));
            const bool editNext = another && waitFor([&] { return desk.surfaceAccepted && !desk.workspacePending
                && desk.hasEditingDraft() && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto secondConfig = juce::JSON::parse(desk.authoringDirectory.getChildFile("authoring.json"));
            const auto updated = desk.authoringDirectory.getChildFile("authored-session.aura");
            check("a second effect binds the displayed last machine before editing a new copy",
                editNext && updated != target && desk.session == target && silent()
                && secondConfig["firstListeningChoice"] == juce::var("crossfeed")
                && secondConfig["afterListeningInsert"].toString() == juce::JSON::parse(target)["lanes"][0]["slots"][0]["instanceId"].toString()
                && updated.getSize() == 0 && target.loadFileAsString() == priorRack);
            const bool switchFirst = editNext && invokeIn(desk, frame, "切换到 01  温暖染色");
            const bool switchSecond = switchFirst && invokeIn(desk, frame, "切换到 02  耳机空间");
            check("the mounted pair exposes both effect names directly without saving or changing playback",
                switchSecond && silent() && updated.getSize() == 0 && target.loadFileAsString() == priorRack);
            const auto pairChild = nativeSlot(frame);
            const auto pairPid = desk.authored.processId;
            const bool rackView = switchSecond && invokeIn(desk, frame, "效果架");
            check("the effect rack key stays in this same open draft, separate from Home and Save",
                rackView && pairChild && nativeSlot(frame) == pairChild && desk.authored.processId == pairPid
                && desk.hasEditingDraft() && desk.workspace == SystemControlView::Workspace::mixer
                && silent() && updated.getSize() == 0 && target.loadFileAsString() == priorRack);
            const bool savedNextPair = editNext && invokeIn(desk, frame, "保存并返回")
                && waitFor([&] { return desk.session == updated && !desk.ownsAuthoring(); }, 12000);
            ProcessGraph duo;
            auto stereoChain = [&](const auto& first, const auto& second) {
                const auto wires = duo.routingConnections();
                const auto pair = [&](const juce::String& from, const juce::String& to) {
                    for (int ch : {0,1})
                        if (std::find(wires.begin(), wires.end(), ProcessGraph::RouteConnection{from, ch, to, ch, 0}) == wires.end()) return false;
                    return true;
                };
                return wires.size() == 6 && pair("INPUT", first.instanceId) && pair(first.instanceId, second.instanceId)
                    && pair(second.instanceId, "OUTPUT");
            };
            check("the second effect reaches the output after Warmth, with the old rack intact",
                savedNextPair && desk.simpleListening() && silent() && desk.stoppedMasterGain() == -30.f
                && duo.loadSession(juce::JSON::parse(updated), plugins).isEmpty()
                && !duo.lanes.empty() && duo.lanes[0]->slots.size() == 2
                && duo.lanes[0]->slots[0]->builtin == "Warmth" && duo.lanes[0]->slots[1]->builtin == "crossfeed"
                && stereoChain(*duo.lanes[0]->slots[0], *duo.lanes[0]->slots[1]) && target.loadFileAsString() == priorRack
                && desk.programmeReadout.data().savedChain()
                && desk.screenshot(evidence.getChildFile("daily-two.png")).isEmpty());
            auto* finder = findButton(desk.programmeReadout, "programme-find");
            check("a complete two-effect row has only the effect names and add, with search still on the keyboard",
                savedNextPair && (!finder || !finder->isShowing()) && desk.programmeReadout.data().draftSearch
                && hit(findButton(desk.programmeReadout, "programme-saved-0"))
                && hit(findButton(desk.programmeReadout, "programme-saved-1"))
                && hit(findButton(desk.programmeReadout, "programme-append-saved")));
            const auto pairBefore = updated.loadFileAsString();
            const auto bass = juce::String::fromUTF8("低音轰头");
            const bool voice = savedNextPair && waitFor([&] { return desk.canNavigateStoppedProgramme(); })
                && submitQuery(bass, juce::String::fromUTF8("添加到草稿"))
                && waitFor([&] { return desk.surfaceAccepted && !desk.workspacePending && desk.hasEditingDraft()
                    && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto third = juce::JSON::parse(desk.authoringDirectory.getChildFile("authoring.json"));
            const auto backToPair = desk.authoringDirectory.getChildFile("authored-session.aura");
            const bool exactInsert = voice && silent() && desk.session == updated && backToPair != updated
                && backToPair.getSize() == 0 && third["initialVoicing"].toString() == bass
                && third["firstListeningChoice"].toString() == "intuitive-voicing"
                && third["afterListeningInsert"].toString() == juce::JSON::parse(updated)["lanes"][0]["slots"][1]["instanceId"].toString();
            check("a phrase on a saved pair opens the intended new fader without changing the playing or saved rack",
                exactInsert && pairBefore == updated.loadFileAsString() && !third.hasProperty("liveDraft"));
            const bool undoAppend = exactInsert && invokeIn(desk, frame, "效果架", bass)
                && invokeIn(desk, frame, "撤销添加") && invokeIn(desk, frame, "保存并返回")
                && waitFor([&] { return desk.session == backToPair && !desk.hasEditingDraft(); }, 12000);
            ProcessGraph restored;
            check("undoing the third insert restores the original stereo order, quiet gain and files",
                undoAppend && silent() && restored.loadSession(juce::JSON::parse(backToPair), plugins).isEmpty()
                && restored.master.gainDb.load() == -30.f && !restored.lanes.empty() && restored.lanes[0]->slots.size() == 2
                && restored.lanes[0]->slots[0]->builtin == "Warmth" && restored.lanes[0]->slots[1]->builtin == "crossfeed"
                && restored.routingConnections() == duo.routingConnections() && target.loadFileAsString() == priorRack
                && updated.loadFileAsString() == pairBefore);
            const auto retainedPair = backToPair.loadFileAsString();
            const bool five = undoAppend && waitFor([&] { return desk.canNavigateStoppedProgramme(); })
                && submitQuery("PEQ", juce::String::fromUTF8("五段均衡"))
                && waitFor([&] { return desk.surfaceAccepted && desk.hasEditingDraft()
                    && !desk.workspacePending && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto eqFile = desk.authoringDirectory.getChildFile("authored-session.aura");
            const auto eqSetup = juce::JSON::parse(desk.authoringDirectory.getChildFile("authoring.json"));
            const bool directEq = five && silent() && eqFile != backToPair && eqFile.getSize() == 0
                && eqSetup["firstListeningChoice"] == juce::var("parametric-eq") && !eqSetup.hasProperty("initialInsertSearch");
            check("named five band EQ opens its own draft without a catalogue or a saved edit", directEq);
            const bool savedEq = directEq && invokeIn(desk, frame, "保存并返回")
                && waitFor([&] { return desk.session == eqFile && !desk.hasEditingDraft(); }, 12000);
            ProcessGraph triple;
            check("saving the named effect preserves its quiet predecessors and appends the real five band processor",
                savedEq && silent() && triple.loadSession(juce::JSON::parse(eqFile), plugins).isEmpty()
                && triple.master.gainDb.load() == -30.f && !triple.lanes.empty() && triple.lanes[0]->slots.size() == 3
                && triple.lanes[0]->slots[0]->builtin == "Warmth" && triple.lanes[0]->slots[1]->builtin == "crossfeed"
                && triple.lanes[0]->slots[2]->builtin == "parametric-eq" && backToPair.loadFileAsString() == retainedPair
                && updated.loadFileAsString() == pairBefore && target.loadFileAsString() == priorRack);
            const auto priorEq = eqFile.loadFileAsString();
            const auto fourth = savedEq && waitFor([&] { return desk.canNavigateStoppedProgramme(); }) && insertNext();
            if (auto* eqTab = fourth ? findContact("listening-bank-1") : nullptr) eqTab->triggerClick();
            const auto linearKey = [&] { return findContact("listening-add-parametric-eq-linear-short"); };
            const bool linearChoice = fourth && waitFor([&] { return hit(linearKey()); }) && silent() && !desk.ownsAuthoring();
            if (linearChoice) linearKey()->triggerClick();
            const bool editingLinear = linearChoice && waitFor([&] { return desk.surfaceAccepted && desk.hasEditingDraft()
                && !desk.workspacePending && reportedView(nativeSlot(frame)) == 2; }, 18000);
            const auto linearSetup = juce::JSON::parse(desk.authoringDirectory.getChildFile("authoring.json"));
            const auto linearFile = desk.authoringDirectory.getChildFile("authored-session.aura");
            check("selecting short linear phase EQ opens the right editor after the saved rack with no audio change",
                editingLinear && silent() && desk.session == eqFile && linearFile != eqFile && linearFile.getSize() == 0
                && linearSetup["firstListeningChoice"] == juce::var("parametric-eq-linear-short")
                && !linearSetup.hasProperty("initialInsertSearch") && eqFile.loadFileAsString() == priorEq);
            const bool savedLinear = editingLinear && invokeIn(desk, frame, "保存并返回")
                && waitFor([&] { return desk.session == linearFile && !desk.hasEditingDraft(); }, 12000);
            ProcessGraph quad;
            check("the EQ contact saves one additional linear phase processor at the tail",
                savedLinear && silent() && quad.loadSession(juce::JSON::parse(linearFile), plugins).isEmpty()
                && quad.master.gainDb.load() == -30.f && !quad.lanes.empty() && quad.lanes[0]->slots.size() == 4
                && quad.lanes[0]->slots.back()->builtin == "parametric-eq-linear-short" && eqFile.loadFileAsString() == priorEq);
            desk.requestClose();
            check("listening chooser releases its child after save", waitFor([&] { return desk.canClose(); }, 12000));
        }
        NavigationWindow home;
        auto& idle = home.view();
        idle.preferencesFile = evidence.getChildFile("listening-setup.json");
        idle.stateRoot = evidence.getChildFile("listening-state").getChildFile("routes");
        idle.stateRoot.createDirectory(); idle.session = {}; idle.recentSessions.clear();
        const auto host = static_cast<HWND>(home.getPeer()->getNativeHandle());
        const auto noStream = [&] {
            return !idle.ownsRoute() && !idle.route.snapshot().processId && !idle.takeoverRequested && idle.defaultLease.canClose();
        };
        const auto callout = []() -> juce::Component* {
            if (auto* box = juce::Component::getCurrentlyModalComponent())
                return box->findChildWithID("listening-start");
            return nullptr;
        };
        const bool ready = idle.prepareFirstConnection() && waitFor([&] {
            return !idle.deviceQueriesPending() && idle.canSearchStoppedRack();
        }, 12000);
        const auto before = juce::JSON::toString(idle.preferences());
        const bool opened = ready && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0})
            && waitFor([&] { return callout() != nullptr; });
        auto* cancel = opened ? findButton(*callout(), "listening-start-cancel") : nullptr;
        if (cancel) cancel->triggerClick();
        check("Ctrl+F before wiring can be cancelled without opening a draft or changing setup",
            cancel && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); })
            && noStream() && !idle.ownsAuthoring() && idle.session == juce::File{}
            && juce::JSON::toString(idle.preferences()) == before);
        auto* key = findButton(idle.programmeReadout, "programme-find");
        const bool reachable = key && key->isShowing() && key->isEnabled()
            && idle.getComponentAt(idle.getLocalPoint(key, key->getLocalBounds().getCentre())) == key;
        if (reachable) key->triggerClick();
        auto* panel = reachable && waitFor([&] { return callout() != nullptr; }) ? callout() : nullptr;
        auto* query = panel ? dynamic_cast<juce::TextEditor*>(panel->findChildWithID("listening-start-query")) : nullptr;
        auto* add = panel ? findButton(*panel, "listening-start-add") : nullptr;
        const auto phrase = juce::String::fromUTF8("低音轰头");
        if (query) query->setText(phrase);
        const bool located = query && add && waitFor([&] { return add->isEnabled(); })
            && add->getButtonText().contains(juce::String::fromUTF8("草稿"));
        check("a first listening search previews the direction before creating anything",
            located && noStream() && !idle.ownsAuthoring() && idle.session == juce::File{}
            && idle.screenshot(evidence.getChildFile("native-stopped-search.png")).isEmpty());
        auto* leave = panel ? findButton(*panel, "listening-start-cancel") : nullptr;
        if (leave) leave->triggerClick();
        const bool closedQuery = located && waitFor([&] { return !juce::Component::getCurrentlyModalComponent(); });
        idle.setListeningFace(SystemControlView::ListeningFace::compact);
        if (closedQuery) idle.programmeReadout.triggerClick();
        const auto inlinePanel = [&]() -> juce::Component* {
            auto* box = juce::Component::getCurrentlyModalComponent();
            auto* page = box ? box->findChildWithID("listening-effects") : nullptr;
            return page ? page->findChildWithID("listening-start") : nullptr;
        };
        auto* here = closedQuery && waitFor([&] { return inlinePanel() != nullptr; }) ? inlinePanel() : nullptr;
        auto* inlineField = here ? dynamic_cast<juce::TextEditor*>(here->findChildWithID("listening-start-query")) : nullptr;
        auto* place = here ? findButton(*here, "listening-start-add") : nullptr;
        if (inlineField) inlineField->setText(phrase);
        const bool inlineReady = inlineField && place && waitFor([&] { return place->isShowing() && place->isEnabled(); })
            && noStream() && !idle.ownsAuthoring();
        if (inlineReady) place->triggerClick();
        const bool editingVoice = inlineReady && waitFor([&] {
            return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2;
        }, 18000);
        const auto config = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
        const auto slot = nativeSlot(host);
        const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
        check("the selected phrase goes to the new stopped rack with no live route",
            editingVoice && child && idle.hasEditingDraft() && noStream() && config["initialVoicing"].toString() == phrase
            && !config.hasProperty("liveDraft") && !config.hasProperty("initialStarterEffect"));
        const bool undone = editingVoice && invokeIn(idle, host, "效果架", phrase) && invokeIn(idle, host, "撤销添加")
            && invokeIn(idle, host, "保存并返回");
        const auto output = idle.authoringDirectory.getChildFile("authored-session.aura");
        const bool returnedEmpty = undone && waitFor([&] { return idle.session == output && !idle.hasEditingDraft(); }, 12000);
        ProcessGraph clean;
        check("undo before listening restores the empty stereo path and quiet gain in the saved rack",
            returnedEmpty && noStream() && clean.loadSession(juce::JSON::parse(output), library).isEmpty()
            && clean.routingConnections().size() == 2 && clean.master.gainDb.load() == -30.f
            && clean.master.slots.empty() && std::all_of(clean.lanes.begin(), clean.lanes.end(),
                [](const auto& lane) { return lane->slots.empty(); }));
        idle.setListeningFace(SystemControlView::ListeningFace::instrument);
        const auto widthPhrase = juce::String::fromUTF8("声场太窄");
        const auto searchWidth = [&](bool existing) {
            if (!waitFor([&] { return !idle.deviceQueriesPending() && idle.canSearchStoppedRack(); }, 12000)) return false;
            auto* find = findButton(idle.programmeReadout, "programme-find");
            if (!find || !find->isShowing() || !find->isEnabled()
                || idle.getComponentAt(idle.getLocalPoint(find, find->getLocalBounds().getCentre())) != find) return false;
            if (existing)
            {
                if (!idle.screenshot(evidence.getChildFile("native-saved-voicing.png")).isEmpty()) return false;
                find->triggerClick();
            }
            else if (!idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0})) return false;
            if (!waitFor([&] { return callout() != nullptr; })) return false;
            auto* field = dynamic_cast<juce::TextEditor*>(callout()->findChildWithID("listening-start-query"));
            auto* action = findButton(*callout(), "listening-start-add");
            if (!field || !action) return false;
            field->setText(widthPhrase);
            if (!waitFor([&] { return action->isEnabled(); }) || !noStream() || idle.ownsAuthoring()
                || !action->getButtonText().contains(juce::String::fromUTF8(existing ? "定位推子" : "草稿"))) return false;
            if (existing && idle.screenshot(evidence.getChildFile("native-locate-voicing.png")).isNotEmpty()) return false;
            action->triggerClick();
            if (!waitFor([&] { return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2; }, 18000))
                return false;
            const auto settings = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
            return noStream() && settings["initialVoicing"].toString() == widthPhrase
                && !settings.hasProperty("liveDraft") && (existing ? settings["initialSavedBuiltin"].toString() == "intuitive-voicing"
                    : !settings.hasProperty("initialSavedBuiltin"));
        };
        const auto widthValue = [&](bool verify, const char* receipt = "saved-width-read.json") {
            const auto parent = nativeSlot(host);
            const auto surface = parent ? GetWindow(parent, GW_CHILD) : nullptr;
            const auto pid = idle.authored.processId;
            if (!surface || !pid || pid == GetCurrentProcessId()) return false;
            juce::var report;
            std::atomic<bool> done{false};
            std::thread worker([&] {
                report = probeBuiltinEditorValue(surface, pid, .26, BuiltinProbeControl::stageWidth, verify);
                done.store(true, std::memory_order_release);
            });
            const auto complete = [&] { return done.load(std::memory_order_acquire); };
            while (!complete()) waitFor(complete, 1500);
            worker.join();
            evidence.getChildFile(verify ? receipt : "saved-width-set.json")
                .replaceWithText(juce::JSON::toString(report));
            return bool(report["passed"]);
        };
        const auto cleanBytes = output.loadFileAsString();
        const bool added = returnedEmpty && searchWidth(false) && widthValue(false)
            && invokeIn(idle, host, "收起面板", widthPhrase) && invokeIn(idle, host, "保存并返回");
        const auto voicedFile = idle.authoringDirectory.getChildFile("authored-session.aura");
        const bool savedVoice = added && waitFor([&] { return idle.session == voicedFile && !idle.hasEditingDraft(); }, 12000);
        check("saved direct stereo can add one voicing and edit width without replacing the original rack",
            savedVoice && idle.savedProgramme.savedVoicing() && output != voicedFile && cleanBytes == output.loadFileAsString()
            && noStream() && idle.stoppedMasterGain() == -30.0f);
        const auto voicedBytes = voicedFile.loadFileAsString();
        const bool seen = savedVoice && searchWidth(true) && widthValue(true);
        const auto unused = idle.authoringDirectory.getChildFile("authored-session.aura");
        check("saved listening search opens the existing fader at +26%, then returns without a second machine or save",
            seen && invokeIn(idle, host, "返回系统", widthPhrase) && waitFor([&] {
                return !idle.hasEditingDraft() && idle.authoringOutcomeHandled && !idle.workspacePending
                    && idle.workspace == SystemControlView::Workspace::system;
            }, 12000) && idle.authored.routeStatus["reason"].toString() == "session-unchanged"
            && noStream() && idle.session == voicedFile && !voicedBytes.isEmpty() && voicedBytes == voicedFile.loadFileAsString()
            && unused.getSize() == 0 && idle.savedProgramme.savedVoicing());
        // Two real saved processors, deliberately stored in the opposite order to the cables.
        const auto pairFile = evidence.getChildFile("saved-pair.aura");
        ProcessGraph pair;
        juce::String voiceId, warmthId;
        const bool paired = [&] {
            if (!savedVoice || !loadedSaved || loaded.lanes[0]->slots.size() != 1
                || pair.loadSession(juce::JSON::parse(voicedFile), library).isNotEmpty()
                || pair.lanes.empty() || pair.lanes[0]->slots.size() != 1) return false;
            auto& row = pair.lanes[0]->slots;
            voiceId = row.front()->instanceId;
            warmthId = loaded.lanes[0]->slots.front()->instanceId;
            row.push_back(std::move(loaded.lanes[0]->slots.front()));
            loaded.lanes[0]->slots.clear();
            if (pair.setRoutingConnections({{"INPUT",0,warmthId,0,0},{"INPUT",1,warmthId,1,0},
                {warmthId,0,voiceId,0,0},{warmthId,1,voiceId,1,0},{voiceId,0,"OUTPUT",0,0},{voiceId,1,"OUTPUT",1,0}}).isNotEmpty()
                || !pairFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(pairFile);
            return waitFor([&] { return idle.session == pairFile && idle.canSearchStoppedRack(); }, 5000);
        }();
        const auto pairBytes = pairFile.loadFileAsString();
        const auto clicked = [&](int i, const juce::String& id) -> juce::Button* {
            auto* contact = findButton(idle.programmeReadout, "programme-saved-" + juce::String(i));
            const auto& data = idle.programmeReadout.data();
            return data.savedChain() && data.rows[0].machines[size_t(i)].savedInstance == id
                && contact && contact->isShowing() && contact->isEnabled()
                && idle.getComponentAt(idle.getLocalPoint(contact, contact->getLocalBounds().getCentre())) == contact ? contact : nullptr;
        };
        auto* warmthKey = paired ? clicked(0, warmthId) : nullptr;
        const bool inOrder = warmthKey && clicked(1, voiceId) && noStream()
            && idle.screenshot(evidence.getChildFile("native-saved-pair.png")).isEmpty();
        check("saved insert keys follow the two real cables, not storage order", inOrder);
        check("a verified saved chain keeps the add key beside the individual effects",
            inOrder && findButton(idle.programmeReadout, "programme-append-saved"));
        const auto readyForEditor = [&](const juce::String& id) {
            if (!waitFor([&] { return idle.surfaceAccepted && !idle.workspacePending && reportedView(nativeSlot(host)) == 2; }, 18000)) return false;
            const auto settings = juce::JSON::parse(idle.authoringDirectory.getChildFile("authoring.json"));
            return settings["initialSavedInstance"].toString() == id && !settings.hasProperty("liveDraft") && noStream();
        };
        const auto backFromPair = [&](const juce::String& text) {
            return invokeIn(idle, host, "返回系统", text) && waitFor([&] {
                return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack();
            }, 12000) && idle.authored.routeStatus["reason"].toString() == "session-unchanged" && noStream()
                && idle.session == pairFile && pairFile.loadFileAsString() == pairBytes;
        };
        if (inOrder) warmthKey->triggerClick();
        const bool visited = inOrder && readyForEditor(warmthId) && backFromPair({});
        check("clicking saved insert 01 opens it and returns without writing or starting audio", visited);
        const bool searched = visited && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0}) && waitFor([&] {
            auto* box = juce::Component::getCurrentlyModalComponent();
            return box && box->findChildWithID("cabinet-machine-search");
        });
        auto* finder = searched ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* field = finder ? dynamic_cast<juce::TextEditor*>(finder->findChildWithID("cabinet-machine-query")) : nullptr;
        auto* results = finder ? dynamic_cast<juce::ListBox*>(finder->findChildWithID("cabinet-machine-results")) : nullptr;
        if (field) field->setText(widthPhrase, false);
        if (field && field->onTextChange) field->onTextChange();
        const bool found = field && results && results->getListBoxModel() && results->getListBoxModel()->getNumRows() == 1 && results->getSelectedRow() == 0 && field->onReturnKey
            && idle.screenshot(evidence.getChildFile("native-saved-pair-find.png")).isEmpty();
        if (found) field->onReturnKey();
        else if (field && field->onEscapeKey) field->onEscapeKey();
        check("hearing search reaches insert 02 at its saved +26% and leaves both machines intact",
            found && readyForEditor(voiceId) && widthValue(true, "pair-width-read.json") && backFromPair(widthPhrase));
        auto ambiguous = juce::JSON::parse(pairFile);
        auto* wires = ambiguous["routing"]["connections"].getArray();
        if (wires && !wires->isEmpty())
        {
            const auto duplicate = wires->getFirst().clone();
            wires->add(duplicate);
            idle.updateSessionTitle(ambiguous, false);
            idle.updateControls();
        }
        check("ambiguous routing withdraws the saved stereo shortcuts without changing the source", paired
            && wires && wires->size() == 7 && !idle.programmeReadout.data().savedChain()
            && !findButton(idle.programmeReadout, "programme-saved-0")
            && !findButton(idle.programmeReadout, "programme-append-saved") && pairFile.loadFileAsString() == pairBytes);
        const auto staleFile = evidence.getChildFile("replaced-pair.aura");
        const bool staged = paired && !staleFile.exists() && staleFile.replaceWithText(pairBytes);
        if (staged) idle.selectSession(staleFile);
        auto* staleKey = staged ? clicked(1, voiceId) : nullptr;
        const bool replaced = staleKey && staleKey->onClick && staleFile.replaceWithText(voicedBytes);
        if (replaced) staleKey->onClick();
        check("a replaced source cannot open the old second insert or silently edit the first", replaced
            && noStream() && !idle.hasEditingDraft() && !idle.workspacePending && !idle.ownsAuthoring()
            && staleFile.loadFileAsString() == voicedBytes && pairFile.loadFileAsString() == pairBytes);
        // Both inserts live in storage lane 1. The cable projection puts
        // Voicing in the second parallel strip instead.
        const auto parallelFile = evidence.getChildFile("saved-branches.aura");
        const bool branched = [&] {
            if (!paired || pair.lanes.size() != 1) return false;
            pair.addLane();
            if (pair.lanes.size() != 2) return false;
            pair.lanes[0]->name = "Amber";
            pair.lanes[1]->name = "Glass";
            std::vector<ProcessGraph::RouteConnection> edges;
            for (int branch = 0; branch < 2; ++branch)
            {
                const auto lane = pair.lanes[size_t(branch)]->instanceId;
                const auto effect = branch ? voiceId : warmthId;
                for (int c = 0; c < 2; ++c)
                {
                    edges.push_back({"INPUT", c, effect, c, 0});
                    edges.push_back({effect, c, lane, c, 0});
                    edges.push_back({lane, c, "MIX", c, branch});
                }
            }
            for (int c = 0; c < 2; ++c) edges.push_back({"MIX", c, "OUTPUT", c, 0});
            if (pair.setRoutingConnections(edges).isNotEmpty()
                || !parallelFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(parallelFile);
            return idle.canSearchStoppedRack() && idle.programmeReadout.data().savedGroups;
        }();
        const auto branchBytes = parallelFile.loadFileAsString();
        const auto& banks = idle.programmeReadout.data().rows;
        const bool correctBank = branched && banks.size() == 2 && banks[0].channelNumber == 1 && banks[1].channelNumber == 2
            && banks[1].name == "Glass" && banks[1].machines.size() == 1 && banks[1].machines[0].savedInstance == voiceId
            && !findButton(idle.programmeReadout, "programme-saved-0") && findButton(idle.programmeReadout, "programme-find")
            && noStream() && idle.screenshot(evidence.getChildFile("native-branches.png")).isEmpty();
        check("parallel racks keep their actual strip addresses without a false serial order", correctBank);
        auto* amberKey = findButton(idle.programmeReadout, "programme-strip-0");
        auto* glassKey = findButton(idle.programmeReadout, "programme-strip-1");
        const bool direct = correctBank && amberKey && glassKey && amberKey->getTitle().contains("Amber")
            && glassKey->getTitle().contains("Glass") && glassKey->isShowing() && glassKey->isEnabled()
            && idle.getComponentAt(idle.getLocalPoint(glassKey, glassKey->getLocalBounds().getCentre())) == glassKey;
        if (direct) glassKey->triggerClick();
        check("Glass reaches its only panel from home even though that plug-in is stored in Amber",
            direct && readyForEditor(voiceId) && invokeIn(idle, host, "返回系统", {})
                && waitFor([&] { return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack(); }, 12000)
                && idle.session == parallelFile && parallelFile.loadFileAsString() == branchBytes && noStream());
        const bool lookup = correctBank && idle.keyPressed({'F', juce::ModifierKeys::ctrlModifier, 0}) && waitFor([&] {
            auto* box = juce::Component::getCurrentlyModalComponent();
            return box && box->findChildWithID("cabinet-machine-search");
        });
        auto* branchBox = lookup ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* queryBox = branchBox ? dynamic_cast<juce::TextEditor*>(branchBox->findChildWithID("cabinet-machine-query")) : nullptr;
        auto* rows = branchBox ? dynamic_cast<juce::ListBox*>(branchBox->findChildWithID("cabinet-machine-results")) : nullptr;
        const auto matches = [&](const juce::String& query) {
            if (!queryBox || !queryBox->onTextChange || !rows || !rows->getListBoxModel()) return -1;
            queryBox->setText(query, false);
            queryBox->onTextChange();
            return rows->getListBoxModel()->getNumRows();
        };
        check("the strip qualifier is exact, preserves negation and agrees with its actual channel number",
            matches("Amber " + widthPhrase) == 0 && matches("Gla " + widthPhrase) == 0
            && matches("Glass not too bright") == 0 && matches("channel 1 " + widthPhrase) == 0
            && matches("channel 2 " + widthPhrase) == 1);
        matches("Glass " + widthPhrase);
        const bool one = queryBox && rows && rows->getListBoxModel() && rows->getListBoxModel()->getNumRows() == 1
            && rows->getSelectedRow() == 0 && queryBox->onReturnKey
            && idle.screenshot(evidence.getChildFile("native-glass-width.png")).isEmpty();
        if (one) queryBox->onReturnKey();
        else if (queryBox && queryBox->onEscapeKey) queryBox->onEscapeKey();
        check("strip plus listening search edits the right saved fader and leaves the parallel route untouched",
            one && readyForEditor(voiceId) && widthValue(true, "branch-width-read.json")
            && invokeIn(idle, host, "返回系统", widthPhrase)
            && waitFor([&] { return !idle.hasEditingDraft() && !idle.workspacePending && idle.canSearchStoppedRack(); }, 12000)
            && idle.session == parallelFile && parallelFile.loadFileAsString() == branchBytes && noStream());
        const auto stackedFile = evidence.getChildFile("saved-parallel-stack.aura");
        const bool stacked = [&] {
            juce::String copy;
            if (!branched || !idle.canSearchStoppedRack() || pair.duplicateSlot(0, 1, 1, library, &copy).isNotEmpty()) return false;
            const auto amber = pair.lanes[0]->instanceId, glass = pair.lanes[1]->instanceId;
            std::vector<ProcessGraph::RouteConnection> edges;
            for (int c = 0; c < 2; ++c)
            {
                edges.push_back({"INPUT", c, warmthId, c, 0}); edges.push_back({warmthId, c, amber, c, 0});
                edges.push_back({"INPUT", c, copy, c, 0}); edges.push_back({copy, c, voiceId, c, 0});
                edges.push_back({voiceId, c, glass, c, 0}); edges.push_back({amber, c, "MIX", c, 0});
                edges.push_back({glass, c, "MIX", c, 1}); edges.push_back({"MIX", c, "OUTPUT", c, 0});
            }
            if (pair.setRoutingConnections(edges).isNotEmpty()
                || !stackedFile.replaceWithText(juce::JSON::toString(pair.session()))) return false;
            idle.selectSession(stackedFile);
            auto* key = findButton(idle.programmeReadout, "programme-strip-1");
            if (!key || !key->isShowing() || !key->isEnabled() || !key->getTitle().contains("Glass")) return false;
            key->triggerClick();
            return waitFor([&] {
                auto* box = juce::Component::getCurrentlyModalComponent();
                return box && box->findChildWithID("cabinet-machine-search");
            });
        }();
        const auto stackedBytes = stackedFile.loadFileAsString();
        auto* scope = stacked ? juce::Component::getCurrentlyModalComponent()->findChildWithID("cabinet-machine-search") : nullptr;
        auto* strip = scope ? findButton(*scope, "cabinet-scope-strip") : nullptr;
        auto* all = scope ? findButton(*scope, "cabinet-scope-all") : nullptr;
        auto* foundRows = scope ? dynamic_cast<juce::ListBox*>(scope->findChildWithID("cabinet-machine-results")) : nullptr;
        auto* searchField = scope ? dynamic_cast<juce::TextEditor*>(scope->findChildWithID("cabinet-machine-query")) : nullptr;
        const auto countRows = [&] { return foundRows && foundRows->getListBoxModel() ? foundRows->getListBoxModel()->getNumRows() : -1; };
        const bool scoped = strip && all && strip->getToggleState() && strip->getTitle().contains("Glass")
            && countRows() == 2 && idle.screenshot(evidence.getChildFile("native-branch-stack.png")).isEmpty();
        if (scoped && all->onClick) all->onClick();
        const bool expandedScope = scoped && countRows() == 3 && all->getToggleState();
        if (expandedScope && strip->onClick) strip->onClick();
        check("a multi-insert strip opens only its effects, swaps to the whole rack and back",
            expandedScope && countRows() == 2 && strip->getToggleState() && noStream());
        if (searchField && searchField->onEscapeKey) searchField->onEscapeKey();
        check("dismissing a strip list leaves both rack files and audio alone", stacked
            && waitFor([&] { return idle.canSearchStoppedRack(); }) && !idle.ownsAuthoring()
            && !stackedBytes.isEmpty() && stackedFile.loadFileAsString() == stackedBytes
            && parallelFile.loadFileAsString() == branchBytes && noStream());
        idle.selectSession(voicedFile);
        // Switch away before the worker can even show an exit prompt.
        idle.workspaceNodes.onClick();
        const auto openingPid = idle.authored.processId;
        const bool canPark = openingPid && idle.showingCabinetStartup() && idle.workspaceNodes.getToggleState()
            && idle.editButton.isEnabled() && idle.editButton.isShowing()
            && idle.editButton.getButtonText() == juce::String::fromUTF8("返回系统输出")
            && idle.getComponentAt(idle.editButton.getBounds().getCentre()) == &idle.editButton;
        if (canPark) idle.editButton.onClick();
        const bool parkedEarly = canPark && !idle.authoringVisible && !idle.workspacePending
            && idle.workspaceSystem.getToggleState() && waitFor([&] {
                return idle.surfaceAccepted && !idle.authoringVisible && !IsWindowVisible(nativeSlot(host));
            }, 18000);
        check("return during startup keeps a hidden draft and the saved sound intact",
            parkedEarly && idle.hasEditingDraft() && idle.authored.processId == openingPid
            && idle.session == voicedFile && voicedFile.loadFileAsString() == voicedBytes && noStream());
        if (parkedEarly) idle.workspaceNodes.onClick();
        check("the original child is ready on the requested page after a cold return",
            parkedEarly && waitFor([&] {
                return idle.authoringVisible && !idle.workspacePending && IsWindowVisible(nativeSlot(host))
                    && reportedView(nativeSlot(host)) == 1;
            }) && idle.authored.processId == openingPid && idle.workspaceNodes.getToggleState() && noStream());
        idle.requestClose();
        check("draft listening test releases its own isolated editor", waitFor([&] { return idle.canClose(); }, 12000));
    }
    NavigationWindow window; auto& view = window.view();
    if (profile) window.centreWithSize(1280, 840);
    view.preferencesFile = evidence.getChildFile("control-settings.json");
    view.stateRoot = evidence.getChildFile("state").getChildFile("routes");
    view.stateRoot.createDirectory(); view.session = {}; view.recentSessions.clear();
    if (profile) {
        view.selectSession(profileSession);
        check("profile selects the verified copy through the normal session setter", view.session == profileSession);
    }

    const auto click = [&](const char* id) { if (auto* button = findButton(view, id)) { button->triggerClick(); return true; } return false; };
    const auto root = static_cast<HWND>(window.getPeer()->getNativeHandle());
    check(profile ? "Nodes opens the selected profile session" : "Nodes directly creates an editable empty cabinet",
        (!profile || view.session == profileSession) && click("workspace-nodes")
        && waitFor([&] { return view.hasEditingDraft() && reportedView(nativeSlot(root)) == 1
            && (!profile || (view.surfaceAccepted && !view.workspacePending)); }, 18000));
    const auto slot = nativeSlot(root); const auto child = slot ? GetWindow(slot, GW_CHILD) : nullptr;
    DWORD pid = 0; if (child) GetWindowThreadProcessId(child, &pid);
    const auto process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid) : nullptr;
    const auto created = process ? nativeProcessCreation(process) : 0;
    check("cabinet is an actual separate live child", slot && child && process && pid != GetCurrentProcessId()
        && GetParent(child) == slot && created != 0 && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
    bool mixerVisiblePixels = false, nodesVisiblePixels = false;
    if (profile) {
        const auto slotProperty = "AuraCabinetHost-" + view.authoringHost.description()["nonce"].toString();
        const auto sameScene = [&] {
            DWORD childOwner = 0, slotOwner = 0;
            return process && created && pid != GetCurrentProcessId() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT
                && nativeProcessCreation(process) == created && IsWindow(child) && GetWindowThreadProcessId(child, &childOwner) && childOwner == pid
                && IsWindow(slot) && GetWindowThreadProcessId(slot, &slotOwner) && slotOwner == GetCurrentProcessId()
                && GetParent(slot) == root && GetParent(child) == slot && IsWindowVisible(child)
                && GetPropW(slot, slotProperty.toWideCharPointer()) == reinterpret_cast<HANDLE>(uintptr_t(1))
                && view.authored.processId == pid && view.authored.ownerCreated == created && view.surfaceAccepted
                && view.authored.routeStatus["surface"]["hwnd"].toString() == juce::String(uint64_t(reinterpret_cast<uintptr_t>(child)))
                && view.authoringHost.accepts(view.authored.routeStatus["surface"], pid)
                && view.session == profileSession && view.hasEditingDraft() && !view.workspacePending && reportedView(slot) == 1
                && !view.ownsRoute() && !view.audioRunning();
        };
        const bool identity = sameScene();
        check("profile admits exact child creation, HWND, nonce and selected Nodes session", identity);
        const bool armed = identity && view.beginUiResponsivenessProfile(parentProfile, 20000, 30000).wasOk();
        check("full parent observer starts after strict child admission", armed);
        if (armed) {
            // Child arming precedes this identity poll. Actual report QPC windows define overlap, not the nominal delays.
            // Pump the existing initialise-time message loop; no screenshots, tab switches or route admission during sampling.
            bool stable = true, ready = false; juce::var parentReport, childReport; uint64_t nextPoll = 0;
            const bool reports = waitFor([&] {
                if (ready) return true; // waitFor calls its predicate once more after leaving the pump.
                const auto now = GetTickCount64(); if (now < nextPoll) return false; nextPoll = now + 100;
                stable = stable && sameScene(); if (!stable) return ready = true;
                if (!parentProfile.existsAsFile() || !childProfile.existsAsFile()) return false;
                parentReport = juce::JSON::parse(parentProfile); childReport = juce::JSON::parse(childProfile);
                return ready = parentReport.isObject() && childReport.isObject();
            }, 55000);
            check("profile keeps the same live Nodes scene without an audio route", stable && sameScene());
            check("both existing observers naturally complete within the bounded wait", reports && stable
                && parentReport["reason"].toString() == "completed" && childReport["reason"].toString() == "completed"
                && parentReport["captured"] == juce::var(true) && childReport["captured"] == juce::var(true)
                && static_cast<juce::int64>(parentReport["pid"]) == GetCurrentProcessId()
                && static_cast<juce::int64>(childReport["pid"]) == pid
                && double(parentReport["captureWallMs"]) >= 20000 && double(childReport["captureWallMs"]) >= 20000
                && childReport["apiWheelRequested"] == juce::var(true) && childReport["apiWheelCalls"].size() > 0);
        }
    }
    if (!profile && slot && child && process) {
        const auto switchStarted = juce::Time::getMillisecondCounterHiRes();
        check("Mixer tab switches the same child in one click", click("workspace-mixer") && waitFor([&] { return reportedView(slot) == 2; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        checks.getReference(checks.size() - 1).getDynamicObject()->setProperty("triggerToReportedMixerMs",
            juce::Time::getMillisecondCounterHiRes() - switchStarted);
        check("native mixer PrintWindow output retained (compositor pixels not assumed)", captureChild(child, evidence.getChildFile("native-draft-mixer.png"), mixerVisiblePixels));
        check("System tab parks rather than cancels draft", click("workspace-system") && waitFor([&] { return !IsWindowVisible(slot); })
            && view.hasEditingDraft() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        check("Nodes tab resumes exact parked child", click("workspace-nodes") && waitFor([&] { return IsWindowVisible(slot) && reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        check("native node PrintWindow output retained (compositor pixels not assumed)", captureChild(child, evidence.getChildFile("native-draft-nodes.png"), nodesVisiblePixels));
        check("parent persistent navigation captured", view.screenshot(evidence.getChildFile("native-parent-navigation.png")).isEmpty());
        const bool parkedNodes = click("workspace-system") && waitFor([&] { return !IsWindowVisible(slot); });
        if (parkedNodes && view.programmeReadout.isShowing()) view.programmeReadout.triggerClick();
        check("programme resumes the same parked draft in its last acknowledged Nodes view",
            parkedNodes && waitFor([&] { return IsWindowVisible(slot) && reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot && !view.ownsRoute());
        check("Effect Rack switches the resumed draft without replacing the child",
            click("workspace-mixer") && waitFor([&] { return reportedView(slot) == 2; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
        check("Advanced Wiring still returns to the same draft without replacing the child",
            click("workspace-nodes") && waitFor([&] { return reportedView(slot) == 1; })
            && nativeProcessCreation(process) == created && GetParent(child) == slot);
    }
    // Actual child continuity; only route admission below is emulated. No
    // audio stream/default change or physical-stop claim follows from this.
    const auto admitRoute = [&] {
        view.observed.phase = RouteProcess::Phase::active; view.observed.cleanupComplete = false;
        view.observed.processId = GetCurrentProcessId(); view.observed.ownerCreated = nativeProcessCreation(GetCurrentProcess());
        view.routeDirectory = view.stateRoot.getChildFile("emulated-active-route");
    };
    if (!profile && process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        admitRoute(); view.authoringForRunning = true; view.graphFlow = SystemControlView::GraphFlow::editing;
        view.startStop();
        check("manual audio Stop preserves the exact live cabinet as an offline draft", view.hasEditingDraft()
            && !view.authoringForRunning && view.graphFlow == SystemControlView::GraphFlow::idle
            && view.retainedStoppedDraftCurrent() && GetParent(child) == slot
            && nativeProcessCreation(process) == created && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        admitRoute(); view.startStop(); view.pollGraphEditing();
        check("repeated Stop and graph polling preserve that same child", view.hasEditingDraft()
            && view.retainedStoppedDraftCurrent() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT && GetParent(child) == slot);
        view.startStop();
        check("audio cannot restart before retained cabinet is saved or discarded", !view.route.snapshot().processId
            && view.hasEditingDraft() && WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
        check("stopped cabinet still switches to mixer without replacing child", click("workspace-mixer")
            && waitFor([&] { return reportedView(slot) == 2; }) && GetParent(child) == slot && nativeProcessCreation(process) == created);
    }
    // Explicit test-owner cleanup remains noninteractive and bounded; no user
    // discard action or new audio route is inferred from a view switch.
    profileInput.close();
    view.requestClose();
    check("owned draft naturally closes after explicit owner shutdown", waitFor([&] { return view.canClose(); }, 12000)
        && (!process || WaitForSingleObject(process, 0) == WAIT_OBJECT_0));
    if (process) CloseHandle(process);
    // Save/checkpoint precedence is tested separately with admitted terminal
    // records and real isolated files, not claimed as a native child Save action.
    {
        auto saved = std::make_unique<SystemControlView>(false); saved->stopTimer();
        saved->preferencesFile = evidence.getChildFile("precedence-settings.json");
        saved->stateRoot = evidence.getChildFile("precedence"); saved->stateRoot.createDirectory();
        const auto rootDirectory = saved->stateRoot;
        const auto scene = "{\"schema\":1,\"protection\":false,\"lanes\":[{}],\"master\":{},\"audio\":{}}";
        const auto arm = [&] {
            saved->closing = saved->stopAfterControls = saved->snapshotAccepted = false;
            saved->supersededStoppedRoute = {}; saved->routeDirectory = rootDirectory.getChildFile("old-route");
            saved->authoringDirectory = rootDirectory.getChildFile("retained-draft");
            saved->routeDirectory.createDirectory(); saved->authoringDirectory.createDirectory();
            saved->session = rootDirectory.getChildFile("original.aura"); saved->session.replaceWithText(scene);
            saved->routeDirectory.getChildFile("worker-session.aura").replaceWithText(scene);
            saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText(scene);
            saved->observed = {}; saved->observed.phase = RouteProcess::Phase::stopped;
            saved->observed.cleanupComplete = saved->observed.exitCodeValid = true;
            auto* stopped = new juce::DynamicObject(); stopped->setProperty("sessionSnapshotSaved", true);
            saved->observed.routeStatus = juce::var(stopped);
            saved->authored = {}; saved->authored.phase = RouteProcess::Phase::stopped;
            saved->authored.cleanupComplete = saved->authored.exitCodeValid = true;
            saved->authored.processId = 17; saved->authored.ownerCreated = 23;
            auto* authored = new juce::DynamicObject(); authored->setProperty("sessionSnapshotSaved", true);
            saved->authored.routeStatus = juce::var(authored); saved->authoringForRunning = false;
            saved->retainedStoppedDraft = SystemControlView::RetainedStoppedDraft{
                saved->routeDirectory, saved->authoringDirectory, saved->authored.processId, saved->authored.ownerCreated};
        };
        arm(); const auto original = saved->session;
        saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText("{}");
        check("invalid draft cannot acquire priority over old checkpoint", !saved->acceptAuthoredSession()
            && saved->session == original && saved->supersededStoppedRoute == juce::File() && !saved->snapshotAccepted);
        saved->authoringDirectory.getChildFile("authored-session.aura").replaceWithText(scene);
        check("valid saved retained draft becomes next session without claiming worker checkpoint", saved->acceptAuthoredSession()
            && saved->session == saved->authoringDirectory.getChildFile("authored-session.aura")
            && saved->supersededStoppedRoute == saved->routeDirectory && !saved->snapshotAccepted);
        const auto chosen = saved->session;
        check("late old worker checkpoint cannot overwrite the saved retained draft", !saved->acceptStoppedSession() && saved->session == chosen);
        arm();
        saved->authoringForRunning = true;
        saved->graphFlow = SystemControlView::GraphFlow::editing;
        saved->authored.routeStatus.getDynamicObject()->setProperty("reason", "preset-saved");
        const auto previousSequence = saved->pendingGraphSequence;
        check("saving a preset during live editing leaves the route graph and selected sound alone", saved->acceptAuthoredSession()
            && saved->session == original && saved->graphFlow == SystemControlView::GraphFlow::idle
            && saved->pendingGraphSequence == previousSequence && !saved->pendingGraphSession.exists());
        arm();
        saved->authored.routeStatus.getDynamicObject()->setProperty("reason", "preset-saved");
        const auto preset = saved->authoringDirectory.getChildFile("authored-session.aura");
        const bool savedForLater = saved->acceptAuthoredSession();
        const auto preferences = juce::JSON::parse(saved->preferencesFile);
        check("saving a preset through a Stop race keeps current and restart input separate from the copy", savedForLater
            && saved->session == original && saved->supersededStoppedRoute == juce::File()
            && preferences["session"].toString() == original.getFullPathName()
            && preferences["recentSessions"][0].toString() == preset.getFullPathName()
            && saved->acceptStoppedSession() && saved->session == saved->routeDirectory.getChildFile("worker-session.aura"));
        arm(); saved->authored.cleanupComplete = false; saved->authored.phase = RouteProcess::Phase::active;
        check("already finished old worker waits while retained child still edits", !saved->acceptStoppedSession());
        saved->authored.cleanupComplete = true; saved->authored.phase = RouteProcess::Phase::stopped;
        check("draft still wins when old worker completed first", saved->acceptAuthoredSession() && !saved->acceptStoppedSession()
            && saved->session == saved->authoringDirectory.getChildFile("authored-session.aura"));
        arm(); saved->authored.routeStatus.getDynamicObject()->setProperty("sessionSnapshotSaved", false);
        check("discarded draft allows the verified old checkpoint", !saved->acceptAuthoredSession() && saved->acceptStoppedSession()
            && saved->session == saved->routeDirectory.getChildFile("worker-session.aura") && saved->snapshotAccepted);
        arm(); saved->authored.forced = true;
        check("forced editor exit cannot manufacture a saved retained draft", !saved->acceptAuthoredSession()
            && saved->supersededStoppedRoute == juce::File() && saved->acceptStoppedSession());
        arm(); const auto binding = *saved->retainedStoppedDraft;
        saved->authored.ownerCreated++;
        check("retained draft binding rejects a changed editor creation", !saved->retainedStoppedDraftCurrent());
        saved->authored.ownerCreated = binding.created; saved->authoringDirectory = rootDirectory.getChildFile("another-editor");
        check("retained draft binding rejects another editor directory", !saved->retainedStoppedDraftCurrent());
        arm(); saved->acceptAuthoredSession(); saved->snapshotAccepted = false;
        saved->routeDirectory = rootDirectory.getChildFile("new-route"); saved->routeDirectory.createDirectory();
        saved->routeDirectory.getChildFile("worker-session.aura").replaceWithText(scene);
        check("saved draft priority cannot suppress another route epoch", saved->acceptStoppedSession()
            && saved->session == saved->routeDirectory.getChildFile("worker-session.aura"));
        saved->observed = {}; saved->authored = {};
    }
    auto* result = new juce::DynamicObject(); result->setProperty("checks", checks); result->setProperty("failed", failed);
    result->setProperty("childPid", juce::int64(pid)); result->setProperty("childCreated", juce::String(created));
    result->setProperty("mixerPrintWindowContainsPixels", mixerVisiblePixels);
    result->setProperty("nodesPrintWindowContainsPixels", nodesVisiblePixels);
    result->setProperty("scope", profile
        ? "Full SystemControl parent and identity-bound authoring child, fixed Nodes session; existing observers only. Synthetic JUCE wheel calls and an initialise-time nested message pump are not physical input, ordinary event-loop qualification, DWM FPS or GPU completion. No active audio route is admitted. Save/checkpoint precedence checks occur after owner cleanup."
        : "Actual native parent and separate authoring child; manual-stop route admission emulated. Save/checkpoint precedence uses isolated admitted terminal fixtures. No physical audio-stop, child Save, device playback or third-party editor qualification.");
    return juce::var(result);
}
}
