#include "UserInstallation.h"
#include "UserShellIntegration.h"
#include <cstdio>
#include <exception>

namespace
{
int run(const juce::StringArray& args)
{
    aura::setup::InstallationResult result;
    result.operation = "arguments";
    try
    {
        if (args.size() == 6 && args[0] == "install")
            result = aura::setup::installUserApplication(args[1], args[2], args[3], args[4], args[5]);
        else if (args.size() == 3 && args[0] == "uninstall")
            result = aura::setup::uninstallUserApplication(args[1], args[2]);
        else if (args.size() == 3 && args[0] == "shell-install")
            result = aura::setup::installUserShellIntegration(args[1], args[2]);
        else if (args.size() == 3 && args[0] == "shell-uninstall")
            result = aura::setup::uninstallUserShellIntegration(args[1], args[2]);
        else result.error = "Usage: install <payloadDir> <freshTargetDir> <expectedManifestSha256> <vDigits> <uninstallerFile> | uninstall <targetDir> <expectedManifestSha256> | shell-install <targetDir> <expectedManifestSha256> | shell-uninstall <targetDir> <expectedManifestSha256>";
    }
    catch (const std::exception& e) { result.error = juce::String::fromUTF8(e.what()); }
    catch (...) { result.error = "Unexpected maintenance failure."; }
    const auto json = juce::JSON::toString(result.toJson(), true) + "\n";
    const auto written = std::fwrite(json.toRawUTF8(), 1, static_cast<size_t>(json.getNumBytesAsUTF8()), stdout);
    if (std::fflush(stdout) != 0 || written != static_cast<size_t>(json.getNumBytesAsUTF8())) return 1;
    return result.success ? 0 : (result.partial ? 2 : 1);
}
}

#if JUCE_WINDOWS
int wmain(int argc, wchar_t* argv[])
{
    juce::StringArray args;
    for (int i = 1; i < argc; ++i) args.add(juce::String(argv[i]));
    return run(args);
}
#else
int main(int argc, char* argv[])
{
    juce::StringArray args;
    for (int i = 1; i < argc; ++i) args.add(juce::String::fromUTF8(argv[i]));
    return run(args);
}
#endif
