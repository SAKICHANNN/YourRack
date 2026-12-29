#include "deployment/RootDeviceCreation.h"
#include <iostream>
#include <vector>
struct Fake {
    std::string fail;
    std::vector<std::string> calls;
    std::vector<std::wstring> recordedIds;
    std::vector<bool> registrationResults;
    bool step(const std::string& s) { calls.push_back(s); return s != fail; }
    bool confirmAbsent() { return step("absent"); }
    bool reserve() { return step("reserve"); }
    bool setHardwareId() { return step("hardware"); }
    std::wstring instanceId() { return step("instance") ? L"ROOT\\AURA_VIRTUAL_AUDIO\\0000" : L""; }
    bool registerDevice() { return step("register"); }
    bool record(const char* phase, const std::wstring& id, bool registered) {
        recordedIds.push_back(id); registrationResults.push_back(registered); return step(phase);
    }
};
int main()
{
    int failed = 0;
    const std::vector<std::string> expected {"absent","begin","reserve","hardware","instance","before-register","register","register-result"};
    Fake good; if (!aura::deployment::createRootDevice(good) || good.calls != expected
        || good.recordedIds != std::vector<std::wstring>{L"", L"ROOT\\AURA_VIRTUAL_AUDIO\\0000", L"ROOT\\AURA_VIRTUAL_AUDIO\\0000"}
        || good.registrationResults != std::vector<bool>{false,false,true}) ++failed;
    for (size_t i = 0; i < expected.size(); ++i) {
        Fake fake; fake.fail = expected[i];
        if (aura::deployment::createRootDevice(fake)) ++failed;
        auto trace = std::vector<std::string>(expected.begin(), expected.begin() + i + 1);
        if (expected[i] == "register") trace.push_back("register-result");
        if (fake.calls != trace) ++failed;
        if (expected[i] == "register" && fake.registrationResults.back() != false) ++failed;
    }
    std::cout << "Root creation sequencing cases=9, failed=" << failed << ", nativeMutationCalls=0\n";
    return failed ? 1 : 0;
}
