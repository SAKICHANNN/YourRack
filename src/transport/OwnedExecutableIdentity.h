#pragma once
#include <juce_core/juce_core.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <string>

namespace aura
{
// Both opened executable files stay pinned through the owned-event signal.
// No FILE_SHARE_DELETE: neither file may be unlinked/renamed while compared.
class OwnedExecutableIdentity
{
public:
    OwnedExecutableIdentity(const juce::File& expected, const wchar_t* actual)
        : expectedHandle(open(expected.getFullPathName().toWideCharPointer())), actualHandle(open(actual)) {}
    ~OwnedExecutableIdentity()
    {
        if (expectedHandle != INVALID_HANDLE_VALUE) CloseHandle(expectedHandle);
        if (actualHandle != INVALID_HANDLE_VALUE) CloseHandle(actualHandle);
    }
    OwnedExecutableIdentity(const OwnedExecutableIdentity&) = delete;
    OwnedExecutableIdentity& operator=(const OwnedExecutableIdentity&) = delete;
    bool matches() const
    {
        if (expectedHandle == INVALID_HANDLE_VALUE || actualHandle == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION legacy[2]{};
        const HANDLE handles[2]{expectedHandle,actualHandle};
        for (size_t i=0;i<2;++i)
        {
            if (GetFileType(handles[i])!=FILE_TYPE_DISK) return false;
            if (!GetFileInformationByHandle(handles[i],&legacy[i])) return false;
            if (legacy[i].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
        }
        FILE_ID_INFO ids[2]{}; bool modern[2]{};
        for (size_t i=0;i<2;++i)
        {
            modern[i]=GetFileInformationByHandleEx(handles[i],FileIdInfo,&ids[i],sizeof(ids[i]))!=FALSE;
            modernErrors[i]=modern[i] ? ERROR_SUCCESS : GetLastError();
        }
        if (modern[0] || modern[1])
        {
            // A successful modern mismatch is final. Never downgrade ReFS128,
            // an asymmetric response, or a different modern identity.
            return modern[0] && modern[1] && ids[0].VolumeSerialNumber==ids[1].VolumeSerialNumber
                && std::any_of(std::begin(ids[0].FileId.Identifier),std::end(ids[0].FileId.Identifier),[](BYTE b){return b!=0;})
                && std::equal(std::begin(ids[0].FileId.Identifier),std::end(ids[0].FileId.Identifier),std::begin(ids[1].FileId.Identifier));
        }
        // Attested on local exFAT: FileIdInfo returns ERROR_INVALID_PARAMETER.
        // No generic error fallback; access failures/unknown filesystems refuse.
        if (modernErrors[0]!=ERROR_INVALID_PARAMETER || modernErrors[1]!=ERROR_INVALID_PARAMETER) return false;
        if ((!legacy[0].nFileIndexHigh && !legacy[0].nFileIndexLow)
            || legacy[0].dwVolumeSerialNumber!=legacy[1].dwVolumeSerialNumber
            || legacy[0].nFileIndexHigh!=legacy[1].nFileIndexHigh || legacy[0].nFileIndexLow!=legacy[1].nFileIndexLow) return false;
        std::wstring volumes[2];
        for (size_t i=0;i<2;++i)
        {
            std::array<wchar_t,32> filesystem{}; DWORD serial=0;
            if (!GetVolumeInformationByHandleW(handles[i],nullptr,0,&serial,nullptr,nullptr,filesystem.data(),DWORD(filesystem.size())))
            { filesystemErrors[i]=GetLastError(); return false; }
            filesystemErrors[i]=ERROR_SUCCESS;
            if (_wcsicmp(filesystem.data(),L"exFAT")!=0 || serial!=legacy[i].dwVolumeSerialNumber) return false;
            volumes[i]=localVolume(handles[i]);
            if (volumes[i].empty()) return false;
        }
        // This compares local volume provenance, not file path text. File
        // identity is the live legacy64 tuple above, never a basename/hash.
        return _wcsicmp(volumes[0].c_str(),volumes[1].c_str())==0;
    }
    juce::String diagnostic() const
    {
        return "FileIdInfo " + juce::String(modernErrors[0]) + "/" + juce::String(modernErrors[1])
            + "; filesystem " + juce::String(filesystemErrors[0]) + "/" + juce::String(filesystemErrors[1]);
    }
private:
    static std::wstring localVolume(HANDLE handle)
    {
        std::array<wchar_t,32768> path{};
        const DWORD count=GetFinalPathNameByHandleW(handle,path.data(),DWORD(path.size()),VOLUME_NAME_GUID);
        if (!count || count>=path.size()) return {};
        const std::wstring full(path.data(),count),prefix=L"\\\\?\\Volume{";
        if (full.size()<prefix.size()+38 || full.compare(0,prefix.size(),prefix)!=0
            || full.compare(prefix.size()+36,2,L"}\\")!=0) return {};
        // A handle-derived Volume GUID prefix excludes UNC/network namespaces.
        return full.substr(0,prefix.size()+38);
    }
    static HANDLE open(const wchar_t* path)
    {
        if (!path || !*path) return INVALID_HANDLE_VALUE;
        return CreateFileW(path,GENERIC_READ,FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    }
    HANDLE expectedHandle,actualHandle;
    mutable std::array<DWORD,2> modernErrors{ERROR_NOT_READY,ERROR_NOT_READY};
    mutable std::array<DWORD,2> filesystemErrors{ERROR_NOT_READY,ERROR_NOT_READY};
};
}
