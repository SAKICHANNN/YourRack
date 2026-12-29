#define NOMINMAX
#include <windows.h>
#include "transport/InstalledIngress.h"
#include <sstream>
#include <iomanip>

namespace
{
std::string quote(const std::wstring& value)
{
    std::ostringstream out; out << '"';
    // JSON UTF-16 escapes preserve native identifiers and localized names.
    for (const auto ch : value)
        out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(ch);
    out << '"'; return out.str();
}
}
int wmain(int argc, wchar_t** argv)
{
    if (argc != 4 && !(argc == 5 && std::wstring(argv[4]) == L"--mta")) return 2;
    const auto initialized = CoInitializeEx(nullptr, argc == 5 ? COINIT_MULTITHREADED : COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 4;
    const auto found = aura::queryInstalledIngresses();
    APTTYPE apartment{}; APTTYPEQUALIFIER qualifier{};
    const bool apartmentPreserved = SUCCEEDED(CoGetApartmentType(&apartment, &qualifier))
        && (argc == 5 ? apartment == APTTYPE_MTA : (apartment == APTTYPE_STA || apartment == APTTYPE_MAINSTA));
    CoUninitialize();
    bool expected = false, rejected = true;
    for (const auto& item : found.entries)
    {
        expected |= item.endpoint.id == argv[2] && !item.instanceId.empty()
            && item.endpoint.flow == aura::EndpointFlow::render;
        rejected &= item.endpoint.id != argv[3];
    }
    const bool passed = found.error == 0 && found.unavailable == 0 && expected && rejected && apartmentPreserved;
    std::ostringstream report;
    report << "{\"passed\":" << (passed ? "true" : "false") << ",\"error\":" << found.error
        << ",\"unavailable\":" << found.unavailable << ",\"expectedRecognized\":" << (expected ? "true" : "false")
        << ",\"physicalOutputNotRecognized\":" << (rejected ? "true" : "false")
        << ",\"callerApartmentPreserved\":" << (apartmentPreserved ? "true" : "false")
        << ",\"signatureQualified\":false,\"audioStarted\":false,\"entries\":[";
    bool first = true;
    for (const auto& item : found.entries)
    {
        if (!first) report << ',';
        first = false;
        report << "{\"id\":" << quote(item.endpoint.id) << ",\"name\":" << quote(item.endpoint.name)
            << ",\"instanceId\":" << quote(item.instanceId) << "}";
    }
    report << "]}";
    const auto bytes = report.str();
    const auto file = CreateFileW(argv[1], GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 3;
    DWORD written = 0;
    const bool saved = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return saved ? (passed ? 0 : 1) : 3;
}
