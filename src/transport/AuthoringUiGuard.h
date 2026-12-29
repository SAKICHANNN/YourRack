#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace aura
{
// Kernel-only backup for an embedded authoring HWND blocking its owner UI.
// The background thread never touches HWNDs, JSON or RouteProcess fields.
class AuthoringUiGuard final
{
public:
    struct RetainedProcess { DWORD id = 0; HANDLE handle = nullptr; };
    struct Result
    {
        DWORD rootPid = 0, snapshotError = 0, terminationError = 0, closeError = 0;
        uint64_t ownerCreated = 0, firedAt = 0;
        bool fired = false, stopDeadline = false, snapshotComplete = true;
        std::vector<RetainedProcess> descendants;
        ~Result();
        Result() = default;
        Result(const Result&) = delete;
        Result& operator=(const Result&) = delete;
    };
    AuthoringUiGuard() = default;
    ~AuthoringUiGuard();
    AuthoringUiGuard(const AuthoringUiGuard&) = delete;
    AuthoringUiGuard& operator=(const AuthoringUiGuard&) = delete;
    // Establish before resuming the exact, already assigned root process.
    bool start(HANDLE job, HANDLE process, DWORD rootPid, uint64_t ownerCreated,
               DWORD uiFreshnessMs, DWORD& error);
    void touch(uint64_t now) noexcept;
    void armStop(uint64_t stopAt, DWORD stopGraceMs) noexcept;
    // Disarms an unclaimed deadline. Already claimed termination runs to its
    // immutable result. No positive wait/join on the owner thread.
    void requestRelease() noexcept;
    // nullptr until the worker has closed its job/process duplicates. Exactly
    // one result is transferred; caller adopts or closes its retained handles.
    std::unique_ptr<Result> takeResult() noexcept;
private:
    struct State;
    std::shared_ptr<State> state;
};
}
