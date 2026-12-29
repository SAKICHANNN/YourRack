#pragma once
#include "UserInstallation.h"

namespace aura::setup
{
// Explicit current-user application integration, independent of portable file
// installation. Neither operation changes defaults, startup, drivers or audio.
InstallationResult installUserShellIntegration(const juce::String& targetDir,
                                               const juce::String& expectedManifestSha256);
InstallationResult uninstallUserShellIntegration(const juce::String& targetDir,
                                                 const juce::String& expectedManifestSha256);
}
