#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <juce_core/juce_core.h>
#include <windows.h>
#include <array>
#include <optional>
#include <string>

namespace aura
{
enum class DefaultRecoveryOrigin { orphan, currentDesktop };
using OrdinaryPlaybackDefaults = std::array<std::wstring, 2>;
inline constexpr char playbackLeftIngressReason[] = "ordinary-playback-left-ingress";
// Desktop control-thread client. The independent guardian is the only default
// role writer; it is deliberately outside RouteProcess's kill-on-close Job.
// No positive process waits, audio initialization, driver or volume changes.
class DefaultOutputLease final
{
public:
    DefaultOutputLease() = default;
    ~DefaultOutputLease();
    DefaultOutputLease(const DefaultOutputLease&) = delete;
    DefaultOutputLease& operator=(const DefaultOutputLease&) = delete;
    bool launch(const juce::File& executable, const juce::File& freshDirectory,
        const juce::File& routeStatusFile, DWORD routePid, uint64_t routeCreated,
        DWORD desktopPid, uint64_t desktopCreated, const std::wstring& targetRenderId,
        const std::wstring& captureId, const std::wstring& physicalId, const std::wstring& entryGate = {},
        const juce::String& sourceMode = "capture", const juce::var& systemRecovery = {},
        bool holdOutputUntilExplicitRestore = false, const juce::var& asioSystemEntry = {},
        const juce::var& heldResume = {}, const std::optional<OrdinaryPlaybackDefaults>& expectedPlayback = {});
    // Explicit user action only; starts a hidden recovery helper, never audio.
    // freshDirectory is a new recovery-UUID child of the source lease folder.
    bool recover(const juce::File& executable, const juce::File& journal,
        const juce::File& freshDirectory, DefaultRecoveryOrigin origin = DefaultRecoveryOrigin::orphan,
        bool explicitDirectRestore = false);
    void poll();
    void requestRestore();
    // Only the separate, explicit "restore original output / bypass MASTER"
    // action may call this. Stop, close and cleanup must use requestRestore().
    bool requestUserRestore();
    // Normal-policy generic loopback only. The exact guardian must acknowledge
    // before the caller stops the old route; the same guardian retains custody.
    bool beginOutputSwitch(const juce::String& toPhysicalId);
    bool outputSwitchArmed() const;
    bool bindOutputSwitch(const juce::File& routeStatusFile, DWORD routePid, uint64_t routeCreated,
        const std::wstring& entryGate, const std::wstring& physicalId);
    void cancelOutputSwitch();
    bool outputSwitchPending() const;
    bool active() const noexcept { return !restoreRequested && phase == "active" && !exited; }
    bool ready() const noexcept { return active(); }
    bool canClose() const noexcept { return !process || exited; }
    bool restorationConfirmedForShutdown() const;
    juce::String message() const { return detail; }
    const juce::var& status() const noexcept { return latest; }
    // These receipts have passed this client's exact guardian PID/creation checks.
    juce::var systemRecoveryBaseline() const;
    bool systemRecoveryRestored(const juce::var& baseline) const;
    juce::File journal() const { return recoveryJournal == juce::File{} ? directory.getChildFile("journal.json") : recoveryJournal; }
private:
    HANDLE process = nullptr, restoreEvent = nullptr, userRestoreEvent = nullptr, outputSwitchEvent = nullptr;
    DWORD guardianPid = 0;
    uint64_t guardianCreated = 0, launchedAt = 0, lastRevision = 0;
    juce::File directory, statusFile, recoveryJournal;
    juce::var latest;
    juce::String phase, detail;
    juce::String outputSwitchToken;
    juce::File outputSwitchDirectory;
    uint64_t outputSwitchDeadline = 0;
    bool outputSwitchBound = false;
    bool restoreRequested = false, exited = true, holdOutputUntilExplicitRestore = false, heldResumeAttempt = false;
};

// Hidden --default-output-guardian entry point. Runs until restoration or a
// retained failure receipt. Host reboot recovery is manual from journal.json;
// there is deliberately no service, registry change, autorun or foreign kill.
int runDefaultOutputGuardian(const juce::File& configuration, const juce::File& status);
int runDefaultOutputRecovery(const juce::File& journal, const juce::File& status,
    DefaultRecoveryOrigin origin = DefaultRecoveryOrigin::orphan, bool explicitDirectRestore = false);
// Native identity checks only: no audio, journal recovery or default-role writer.
int runDefaultRecoveryAuthorityChecks(const juce::File& report, DWORD desktopPid = 0, uint64_t desktopCreated = 0);

struct PendingDefaultRecovery
{
    juce::File journal;
    juce::String message;
    bool recoverable = false;
    bool currentDesktop = false;
    bool directRestoreConfirmationRequired = false;
    std::optional<OrdinaryPlaybackDefaults> originalPlayback;
    juce::String custodyGeneration;
    // Read-only candidate, never an automatic start grant. The guardian must
    // re-read this exact record under the user mutex before moving custody.
    juce::var heldResume;
    // Same authority candidate without requiring its old physical output to be
    // present. An explicit caller must append outputChange={fromPhysicalId,
    // toPhysicalId}; the native guardian rechecks it before moving custody.
    juce::var heldOutputChange;
};
// Read-only, bounded discovery under current-user AURA/Routes only.
PendingDefaultRecovery findPendingDefaultRecovery(const juce::File& stateRoot);
// Read-only full six-role query and a narrow published-WASAPI-fault predicate.
// Neither function creates PolicyConfig, streams, or a default-role writer.
juce::var querySystemRecoveryRoles();
// Six explicit strings; only protected roles may be empty (known absence).
bool validSystemRecoveryRoles(const juce::var& value);
bool systemDeviceLossFault(const juce::var& routeStatus) noexcept;
}
