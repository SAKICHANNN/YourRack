#pragma once
#include <juce_core/juce_core.h>

namespace aura::setup
{
struct InstallationResult
{
    bool success = false, partial = false;
    juce::String operation, target, error;
    juce::StringArray leftovers;
    int installedFiles = 0, removedFiles = 0;
    juce::var toJson() const;
};

// Metadata is accepted only after the target's non-reparse ancestry, receipt,
// target binding, and exact SHA256.json bytes have been validated. This does
// not claim that a user-modified payload is still identical to the release.
struct UserInstallationInfo
{
    juce::String target, version, installId, manifestSha256, uninstallerSha256;
};

juce::Result validateUserInstallation(const juce::String& targetDir,
                                     const juce::String& expectedManifestSha256,
                                     UserInstallationInfo&, bool requireStopped = false);

InstallationResult installUserApplication(const juce::String& payloadDir,
                                          const juce::String& freshTargetDir,
                                          const juce::String& expectedManifestSha256,
                                          const juce::String& version,
                                          const juce::String& uninstallerFile);
InstallationResult uninstallUserApplication(const juce::String& targetDir,
                                            const juce::String& expectedManifestSha256);
}
