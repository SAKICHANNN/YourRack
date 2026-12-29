#include "setup/UserInstallation.h"
#include <juce_cryptography/juce_cryptography.h>
#include <windows.h>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace aura::setup
{
void withUserInstallationDirectoryPinForTest(const juce::String&, bool, const std::function<void(HANDLE)>&);
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 2;
    const juce::File report(argv[1]), parent = report.getParentDirectory();
    if (!juce::File::isAbsolutePath(juce::String(argv[1])) || report.exists() || !parent.isDirectory()
        || parent == parent.getParentDirectory()) return 2;
    const auto root = parent.getChildFile("pin-cases-" + juce::Uuid().toString());
    if (!CreateDirectoryW(root.getFullPathName().toWideCharPointer(), nullptr)) return 2;
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const char* name, bool passed, DWORD error = 0)
    {
        auto* item = new juce::DynamicObject; item->setProperty("name", name); item->setProperty("passed", passed);
        item->setProperty("nativeError", juce::int64(error)); cases.add(juce::var(item)); failed += !passed;
        if (!passed) std::cerr << name << " FAILED " << error << '\n';
    };
    auto renameAndRestore = [&](const juce::File& source, const juce::File& destination)
    {
        if (!source.isAChildOf(root) || !destination.isAChildOf(root) || destination.exists())
            throw std::runtime_error("Only fresh fixture paths may move.");
        const bool moved = MoveFileW(source.getFullPathName().toWideCharPointer(), destination.getFullPathName().toWideCharPointer()) != FALSE;
        const DWORD error = moved ? 0 : GetLastError();
        if (moved && !MoveFileW(destination.getFullPathName().toWideCharPointer(), source.getFullPathName().toWideCharPointer()))
            throw std::runtime_error("Original fixture rename could not be restored; no further work.");
        return std::pair<bool, DWORD>{moved, error};
    };
    try
    {
        for (const bool deletable : {false, true})
        {
            const auto container = root.getChildFile(deletable ? "deletable" : "ordinary");
            const auto target = container.getChildFile(juce::String::fromUTF8("pins 记录"));
            if (target.createDirectory().failed()) throw std::runtime_error("Fixture directory creation failed.");
            aura::setup::withUserInstallationDirectoryPinForTest(target.getFullPathName(), deletable, [&](HANDLE handle)
            {
                BY_HANDLE_FILE_INFORMATION info{};
                check("actual cached directory pin has a valid original handle", GetFileInformationByHandle(handle, &info)
                    && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT));
                const auto leafMove = renameAndRestore(target, container.getChildFile("moved-target"));
                check(deletable ? "deletable target rename refused" : "ordinary target rename refused", !leafMove.first && leafMove.second == ERROR_SHARING_VIOLATION, leafMove.second);
                const auto parentMove = renameAndRestore(container, root.getChildFile(deletable ? "moved-deletable" : "moved-ordinary"));
                check(deletable ? "deletable ancestry rename refused" : "ordinary ancestry rename refused", !parentMove.first && parentMove.second == ERROR_SHARING_VIOLATION, parentMove.second);
                const HANDLE writer = CreateFileW(target.getFullPathName().toWideCharPointer(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                const DWORD writerError = writer == INVALID_HANDLE_VALUE ? GetLastError() : 0;
                if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
                check("pinned directory refuses competing metadata writer", writer == INVALID_HANDLE_VALUE && writerError == ERROR_SHARING_VIOLATION, writerError);
                const auto child = target.getChildFile("child.txt");
                const HANDLE output = CreateFileW(child.getFullPathName().toWideCharPointer(), GENERIC_READ | GENERIC_WRITE, 0,
                    nullptr, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                DWORD childError = output == INVALID_HANDLE_VALUE ? GetLastError() : 0;
                bool childWritten = false;
                if (output != INVALID_HANDLE_VALUE)
                {
                    const char bytes[] = "owned fixture"; DWORD written = 0;
                    childWritten = WriteFile(output, bytes, sizeof(bytes) - 1, &written, nullptr)
                        && written == sizeof(bytes) - 1 && FlushFileBuffers(output);
                    if (!childWritten) childError = GetLastError();
                    if (!CloseHandle(output)) { childError = GetLastError(); childWritten = false; }
                }
                check("pinned parents permit direct child creation and exact read", childWritten && child.loadFileAsString() == "owned fixture", childError);
            });
            const auto releasedMove = renameAndRestore(target, container.getChildFile("released-target"));
            check("released pin permits directory rename and exact restoration", releasedMove.first, releasedMove.second);
            check("released directory retains original child bytes", target.getChildFile("child.txt").loadFileAsString() == "owned fixture");
        }
        const auto payload = root.getChildFile("payload"), target = root.getChildFile("installed");
        const auto app = payload.getChildFile("YourRack.exe"), nested = payload.getChildFile("assets/curves/response.dat");
        if (nested.getParentDirectory().createDirectory().failed() || !app.replaceWithText("synthetic application bytes")
            || !nested.replaceWithText("synthetic response bytes")) throw std::runtime_error("Payload fixture creation failed.");
        auto* entries = new juce::DynamicObject;
        entries->setProperty("YourRack.exe", juce::SHA256(app).toHexString());
        entries->setProperty("assets/curves/response.dat", juce::SHA256(nested).toHexString());
        const auto manifest = payload.getChildFile("SHA256.json");
        if (!manifest.replaceWithText(juce::JSON::toString(juce::var(entries)))) throw std::runtime_error("Manifest fixture creation failed.");
        const auto expected = juce::SHA256(manifest).toHexString();
        const auto uninstaller = root.getChildFile("uninstaller.fixture");
        if (!uninstaller.replaceWithText("synthetic uninstaller bytes")) throw std::runtime_error("Uninstaller fixture creation failed.");
        const auto installed = aura::setup::installUserApplication(payload.getFullPathName(), target.getFullPathName(), expected, "v1232", uninstaller.getFullPathName());
        check("miniature public install copies nested payload with pinned parents", installed.success && !installed.partial && installed.installedFiles == 3
            && target.getChildFile("assets/curves/response.dat").loadFileAsString() == "synthetic response bytes");
        aura::setup::UserInstallationInfo binding;
        check("miniature public validation preserves manifest and target binding", aura::setup::validateUserInstallation(target.getFullPathName(), expected, binding).wasOk()
            && binding.manifestSha256 == expected && binding.version == "v1232");
        const auto removed = aura::setup::uninstallUserApplication(target.getFullPathName(), expected);
        check("miniature uninstall releases deepest pins and deletes its original root", removed.success && !removed.partial && removed.removedFiles == 3 && !target.exists());
        check("fixture cleanup preserves original source and auxiliary bytes", app.loadFileAsString() == "synthetic application bytes"
            && nested.loadFileAsString() == "synthetic response bytes" && uninstaller.loadFileAsString() == "synthetic uninstaller bytes");
    }
    catch (const std::exception& e) { check(e.what(), false); }
    auto* result = new juce::DynamicObject; result->setProperty("cases", cases); result->setProperty("failed", failed);
    result->setProperty("root", root.getFullPathName()); result->setProperty("scope", "Fresh owned synthetic file fixtures only; no shell, registry, real installation or executable launch.");
    return report.replaceWithText(juce::JSON::toString(juce::var(result))) ? (failed ? 1 : 0) : 3;
}
