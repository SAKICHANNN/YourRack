#pragma once
#if defined(_WIN32)
#include <windows.h>
#include <cwchar>

namespace aura::setup::detail
{
// Deletion only. The caller already holds and physically validates this object
// and pins its ancestry. Extra data or uncertain enumeration must be preserved.
// False with error==0 means extra streams; a nonzero error is native uncertainty.
inline bool onlyDefaultDataStreams(HANDLE object, const wchar_t* path, bool directory, DWORD& error) noexcept
{
    error = ERROR_SUCCESS;
    DWORD flags = 0;
    if (!GetVolumeInformationByHandleW(object, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0))
    { error = GetLastError(); return false; }
    // exFAT/FAT cannot contain ADS. An unsupported enumeration result alone is
    // not sufficient to infer this: require the actual held volume capability.
    if (!(flags & FILE_NAMED_STREAMS)) return true;
    WIN32_FIND_STREAM_DATA data{};
    const auto search = FindFirstStreamW(path, FindStreamInfoStandard, &data, 0);
    if (search == INVALID_HANDLE_VALUE)
    {
        error = GetLastError();
        if (directory && error == ERROR_HANDLE_EOF) { error = ERROR_SUCCESS; return true; }
        return false;
    }
    bool clean = false;
    if (!directory && std::wcscmp(data.cStreamName, L"::$DATA") == 0)
    {
        if (!FindNextStreamW(search, &data))
        {
            error = GetLastError();
            clean = error == ERROR_HANDLE_EOF;
            if (clean) error = ERROR_SUCCESS;
        }
    }
    FindClose(search); // Do not let cleanup replace the captured enumeration error.
    return clean;
}
}
#endif
