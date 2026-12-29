#include "UiExitBudget.h"
#include <windows.h>
#include <cstring>

namespace aura
{
namespace
{
constexpr DWORD budgetMs = 15000;
struct Budget { HANDLE file; ULONGLONG deadline; DWORD bytes; char timeoutJson[4096]; };
bool writeReceipt(HANDLE file, const char* bytes, DWORD count)
{
    LARGE_INTEGER start{}; DWORD written = 0;
    return SetFilePointerEx(file, start, nullptr, FILE_BEGIN) && WriteFile(file, bytes, count, &written, nullptr)
        && written == count && SetEndOfFile(file) && FlushFileBuffers(file);
}
DWORD WINAPI awaitUiExit(void* raw)
{
    auto* budget = static_cast<Budget*>(raw);
    for (auto now = GetTickCount64(); now < budget->deadline; now = GetTickCount64())
        Sleep(DWORD(budget->deadline - now));
    // No PID lookup, foreign process, JUCE, COM, audio or user-file access.
    // Record the timeout before self-termination; a failed record refuses force.
    const bool recorded = writeReceipt(budget->file, budget->timeoutJson, budget->bytes);
    DWORD error = ERROR_WRITE_FAULT;
    if (recorded)
    {
        TerminateProcess(GetCurrentProcess(), ERROR_TIMEOUT); // Success does not return.
        error = GetLastError();
    }
    CloseHandle(budget->file); HeapFree(GetProcessHeap(), 0, budget);
    return error; // Failure never becomes a claimed completed termination.
}
}
bool armUiExitBudget(const juce::File& directory)
{
    if (directory.createDirectory().failed()) return false;
    auto* budget = static_cast<Budget*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Budget)));
    if (!budget) return false;
    const auto receipt = directory.getChildFile(juce::Uuid().toString() + ".json");
    budget->file = CreateFileW(receipt.getFullPathName().toWideCharPointer(), GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (budget->file == INVALID_HANDLE_VALUE) { HeapFree(GetProcessHeap(), 0, budget); return false; }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    { CloseHandle(budget->file); HeapFree(GetProcessHeap(), 0, budget); return false; }
    auto* fields = new juce::DynamicObject; juce::var report(fields);
    fields->setProperty("schema", "aura-ui-exit-budget-v1");
    fields->setProperty("pid", juce::int64(GetCurrentProcessId()));
    fields->setProperty("created", juce::String((uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime));
    fields->setProperty("executable", juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName());
    fields->setProperty("ownersDefaultsAndFilesReleased", true); fields->setProperty("budgetMs", int(budgetMs));
    budget->deadline = GetTickCount64() + budgetMs;
    fields->setProperty("deadlineTick", juce::String(budget->deadline));
    fields->setProperty("phase", "prepared"); fields->setProperty("terminationRequested", false);
    fields->setProperty("actualOutcome", "unknown");
    const auto initial = juce::JSON::toString(report);
    fields->setProperty("phase", "ui-teardown-budget-expired"); fields->setProperty("terminationRequested", true);
    fields->setProperty("requestedExitCode", int(ERROR_TIMEOUT));
    const auto expired = juce::JSON::toString(report); const auto count = expired.getNumBytesAsUTF8();
    if (count >= sizeof(budget->timeoutJson) || !writeReceipt(budget->file, initial.toRawUTF8(), DWORD(initial.getNumBytesAsUTF8())))
    { CloseHandle(budget->file); HeapFree(GetProcessHeap(), 0, budget); return false; }
    std::memcpy(budget->timeoutJson, expired.toRawUTF8(), count); budget->bytes = DWORD(count);
    const auto thread = CreateThread(nullptr, 0, awaitUiExit, budget, 0, nullptr);
    if (!thread) { CloseHandle(budget->file); HeapFree(GetProcessHeap(), 0, budget); return false; }
    CloseHandle(thread); // OS ends this sleeping thread on normal process exit.
    return true;
}
}
