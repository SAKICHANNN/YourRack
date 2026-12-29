#pragma once
#include <juce_core/juce_core.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace aura
{
// Worker main-thread only. Reserve a fresh destination before ready; never
// overwrite input/foreign files. Partial output is NOT a saved session.
class SessionSnapshot
{
public:
    ~SessionSnapshot() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    juce::String reserve(const juce::File& destination)
    {
        if (file != INVALID_HANDLE_VALUE || !destination.getParentDirectory().isDirectory())
            return "Invalid snapshot destination.";
        file = CreateFileW(destination.getFullPathName().toWideCharPointer(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        reservationError = file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        return file == INVALID_HANDLE_VALUE ? "Cannot reserve fresh session snapshot: " + juce::String(reservationError) : juce::String();
    }
    DWORD reserveError() const noexcept { return reservationError; }
    // A superseded graph can release its fresh, empty reservation. Never
    // reopen or delete by pathname, or publish this as a saved session.
    juce::String releaseUnused()
    {
        if (file == INVALID_HANDLE_VALUE || rewindBeforeRetry) return "No unused snapshot reservation.";
        return closeReservation();
    }
    juce::String write(const juce::var& session)
    { return writeImpl(session, false); }
    // Authoring retains its live draft and this exact fresh-file reservation
    // on failure. Retry never reopens or replaces a destination by pathname.
    juce::String writeForRetry(const juce::var& session)
    { return writeImpl(session, true); }
private:
    friend struct SessionAuthoringTestAccess;
    juce::String closeReservation()
    {
        if (!CloseHandle(file)) return "Session snapshot close failed: " + juce::String(GetLastError());
        file = INVALID_HANDLE_VALUE;
        return {};
    }
    juce::String writeImpl(const juce::var& session, bool retainOnFailure)
    {
        if (file == INVALID_HANDLE_VALUE) return "Snapshot destination is not reserved.";
        const auto text = juce::JSON::toString(session);
        const auto bytes = text.getNumBytesAsUTF8();
        juce::String error;
        if (!session.isObject() || !bytes || bytes > 32 * 1024 * 1024) error = "Invalid or oversized session snapshot.";
        else
        {
            if (rewindBeforeRetry)
            {
                LARGE_INTEGER beginning{};
                if (!SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN) || !SetEndOfFile(file))
                    error = "Session snapshot retry reset failed: " + juce::String(GetLastError());
            }
            if (error.isNotEmpty()) return error;
            rewindBeforeRetry = retainOnFailure;
            const auto* source = text.toRawUTF8();
            size_t offset = 0;
            while (offset < bytes)
            {
                DWORD written = 0;
                const DWORD amount = static_cast<DWORD>(juce::jmin<size_t>(65536, bytes - offset));
                if (!WriteFile(file, source + offset, amount, &written, nullptr) || !written)
                { error = "Session snapshot write failed: " + juce::String(GetLastError()); break; }
                offset += written;
            }
            if (error.isEmpty() && !FlushFileBuffers(file)) error = "Session snapshot flush failed: " + juce::String(GetLastError());
        }
        if (retainOnFailure && error.isNotEmpty()) return error;
        const auto closeError = closeReservation();
        return error.isNotEmpty() ? error : closeError;
    }
    HANDLE file = INVALID_HANDLE_VALUE;
    DWORD reservationError = ERROR_INVALID_PARAMETER;
    bool rewindBeforeRetry = false;
};
}
