// Read-only, all known devices (including non-present). No audio/device start.
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <devpkey.h>
#include <array>
#include <iostream>
#include <string>
#include <vector>
namespace {
std::string quote(const wchar_t* text)
{
    const int count=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text,-1,nullptr,0,nullptr,nullptr);
    if (count <= 0) return "null";
    std::string value(static_cast<size_t>(count),'\0');
    if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text,-1,value.data(),count,nullptr,nullptr)) return "null";
    value.pop_back();
    std::string result="\"";
    for (auto c : value) {
        if (c=='\\' || c=='\"') result+='\\';
        if (static_cast<unsigned char>(c)<32) return "null";
        result+=c;
    }
    return result+'\"';
}
bool validInf(const std::wstring& value)
{
    if (value.size()<8 || value.size()>32 || value.substr(0,3)!=L"oem" || value.substr(value.size()-4)!=L".inf") return false;
    for (size_t i=3;i<value.size()-4;++i) if (value[i]<L'0'||value[i]>L'9') return false;
    return true;
}
}
int wmain(int argc,wchar_t** argv)
{
    if (argc!=3 || !validInf(argv[1])) return 2;
    const std::wstring inf(argv[1]), own(argv[2]);
    const auto set=SetupDiGetClassDevsW(nullptr,nullptr,nullptr,DIGCF_ALLCLASSES);
    if (set==INVALID_HANDLE_VALUE) return 1;
    bool complete=true, ownExists=false, ownInfKnown=false;
    std::wstring ownInf;
    std::vector<std::string> matches, errors;
    DWORD inspected=0;
    for (DWORD index=0;;++index) {
        SP_DEVINFO_DATA info {}; info.cbSize=sizeof(info);
        if (index>=100000) { complete=false; errors.push_back("{\"error\":\"device-count bound\"}"); break; }
        if (!SetupDiEnumDeviceInfo(set,index,&info)) {
            if (GetLastError()!=ERROR_NO_MORE_ITEMS) { complete=false; errors.push_back("{\"error\":\"enumeration failed\"}"); }
            break;
        }
        ++inspected;
        std::array<wchar_t,1024> id {}, value {};
        if (!SetupDiGetDeviceInstanceIdW(set,&info,id.data(),static_cast<DWORD>(id.size()),nullptr)) {
            complete=false; errors.push_back("{\"error\":\"instance query failed\"}"); continue;
        }
        const bool isOwn=_wcsicmp(id.data(),own.c_str())==0;
        if (isOwn) ownExists=true;
        DEVPROPTYPE type=0; DWORD bytes=0;
        const bool got=SetupDiGetDevicePropertyW(set,&info,&DEVPKEY_Device_DriverInfPath,&type,
            reinterpret_cast<BYTE*>(value.data()),static_cast<DWORD>(sizeof(value)),&bytes,0)!=FALSE;
        const DWORD error=got ? 0 : GetLastError();
        // ERROR_NOT_FOUND means the property is absent, not an unreadable binding.
        if (!got && error==ERROR_NOT_FOUND) { if (isOwn) ownInfKnown=true; continue; }
        if (!got || type!=DEVPROP_TYPE_STRING || bytes<sizeof(wchar_t) || bytes>sizeof(value)
            || bytes%sizeof(wchar_t) || value[bytes/sizeof(wchar_t)-1]!=0 || quote(id.data())=="null" || quote(value.data())=="null") {
            complete=false; errors.push_back("{\"instanceId\":"+quote(id.data())+",\"win32Error\":"+std::to_string(error)+"}"); continue;
        }
        if (isOwn) { ownInfKnown=true; ownInf=value.data(); }
        if (_wcsicmp(value.data(),inf.c_str())==0) matches.push_back(quote(id.data()));
    }
    SetupDiDestroyDeviceInfoList(set);
    std::cout << "{\"complete\":" << (complete?"true":"false") << ",\"devicesInspected\":" << inspected
        << ",\"requestedInf\":" << quote(inf.c_str()) << ",\"ownExists\":" << (ownExists?"true":"false")
        << ",\"ownInfKnown\":" << (ownInfKnown?"true":"false") << ",\"ownInf\":" << quote(ownInf.c_str()) << ",\"users\":[";
    for (size_t i=0;i<matches.size();++i) std::cout << (i?",":"") << matches[i];
    std::cout << "],\"errors\":[";
    for (size_t i=0;i<errors.size();++i) std::cout << (i?",":"") << errors[i];
    std::cout << "],\"streamsStarted\":false,\"actionsExecuted\":[]}\n";
    return complete?0:1;
}
