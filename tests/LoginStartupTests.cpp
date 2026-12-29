#include "app/LoginStartup.h"
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#endif

namespace aura {
juce::var runLoginStartupTests(const juce::File& directory) {
    juce::Array<juce::var> cases; int failed=0;
    auto check=[&](const juce::String& name,bool passed) {
        auto* row=new juce::DynamicObject();row->setProperty("name",name);row->setProperty("passed",passed);
        cases.add(juce::var(row));failed+=!passed;
    };
    auto finish=[&] {
        auto* result=new juce::DynamicObject();result->setProperty("count",cases.size());result->setProperty("failed",failed);
        result->setProperty("actualStartupWrite",false);result->setProperty("audioStreamsStarted",false);result->setProperty("cases",juce::var(cases));return juce::var(result);
    };
#if JUCE_WINDOWS
    const auto actualBefore=LoginStartup::inspect();
    const auto fixture="Software\\AURA.LoginFixture."+juce::Uuid().toString();
    HKEY key=nullptr;DWORD disposition=0;
    const auto opened=RegCreateKeyExW(HKEY_CURRENT_USER,fixture.toWideCharPointer(),0,nullptr,REG_OPTION_VOLATILE,KEY_QUERY_VALUE|KEY_SET_VALUE,nullptr,&key,&disposition);
    check("unique volatile fixture key created outside Run",opened==ERROR_SUCCESS && disposition==REG_CREATED_NEW_KEY);
    if(opened!=ERROR_SUCCESS)return finish();
    if(disposition!=REG_CREATED_NEW_KEY) { RegCloseKey(key);return finish(); }
    constexpr auto name=L"AURA.LoginTray.v1";
    const DWORD sentinel=0x5aa5817e;
    check("unrelated fixture value created",RegSetValueExW(key,L"Unrelated",0,REG_DWORD,reinterpret_cast<const BYTE*>(&sentinel),sizeof(sentinel))==ERROR_SUCCESS);
    const auto folder=directory.getChildFile(juce::String::fromUTF8("Unicode 空格 🎧"));
    const auto executable=folder.getChildFile("YourRack.exe");
    check("Unicode space supplementary path fixture is create-only",!executable.exists()&&folder.createDirectory().wasOk()&&executable.replaceWithText("Fixture only; never executed."));
    using State=LoginStartup::State;
    auto state=LoginStartup::inspectAt(fixture,executable);
    check("no login value means opt-in off",state.state==State::absent);
    check("unconfirmed default snapshot cannot authorize registration",LoginStartup::setAt(fixture,executable,true,LoginStartup::Snapshot{}).failed()
        &&LoginStartup::inspectAt(fixture,executable).state==State::absent);
    check("fixed argument and executable path are quoted",LoginStartup::commandFor(executable)=="\""+executable.getFullPathName()+"\" --login-tray");
    check("explicit registration writes and reads back",LoginStartup::setAt(fixture,executable,true,state).wasOk());
    auto enabled=LoginStartup::inspectAt(fixture,executable);
    const std::wstring wide(LoginStartup::commandFor(executable).toWideCharPointer());
    check("Unicode including surrogate pair persists full UTF16 terminator",enabled.state==State::registered&&enabled.type==REG_SZ&&enabled.bytes.getSize()==(wide.size()+1)*sizeof(wchar_t));
    check("stale absent snapshot cannot overwrite registration",LoginStartup::setAt(fixture,executable,true,state).failed()&&LoginStartup::inspectAt(fixture,executable).bytes==enabled.bytes);
    check("enabled registration is idempotent",LoginStartup::setAt(fixture,executable,true,enabled).wasOk()&&LoginStartup::inspectAt(fixture,executable).bytes==enabled.bytes);
    check("explicit connect mode replaces standby without a second login value",LoginStartup::setAt(fixture,executable,true,enabled,LoginStartup::Mode::connect).wasOk());
    const auto automatic=LoginStartup::inspectAt(fixture,executable);
    check("automatic login has its exact quoted command and mode",automatic.state==State::registered&&automatic.mode==LoginStartup::Mode::connect
        &&LoginStartup::commandFor(executable,LoginStartup::Mode::connect)=="\""+executable.getFullPathName()+"\" --login-connect");
    check("stale standby menu cannot remove automatic registration",LoginStartup::setAt(fixture,executable,false,enabled).failed()
        &&LoginStartup::inspectAt(fixture,executable).bytes==automatic.bytes);
    check("connect mode registration is idempotent",LoginStartup::setAt(fixture,executable,true,automatic,LoginStartup::Mode::connect).wasOk()
        &&LoginStartup::inspectAt(fixture,executable).bytes==automatic.bytes);
    check("explicit mode change restores standby bytes",LoginStartup::setAt(fixture,executable,true,automatic).wasOk()
        &&LoginStartup::inspectAt(fixture,executable).mode==LoginStartup::Mode::standby
        &&LoginStartup::inspectAt(fixture,executable).bytes==enabled.bytes);
    const auto previous=directory.getChildFile("older").getChildFile("AURA Rack.exe");
    check("older executable fixture created without replacing user data",!previous.exists()&&previous.getParentDirectory().createDirectory().wasOk()&&previous.replaceWithText("Previous fixture; never executed."));
    auto oldView=LoginStartup::inspectAt(fixture,previous);
    check("different AURA path is explicit other-version state",oldView.state==State::otherVersion);
    check("explicit update adopts chosen version",LoginStartup::setAt(fixture,previous,true,oldView).wasOk()&&LoginStartup::inspectAt(fixture,previous).state==State::registered);
    check("stale original-version snapshot cannot remove a newer registration",LoginStartup::setAt(fixture,executable,false,enabled).failed()&&LoginStartup::inspectAt(fixture,previous).state==State::registered);
    auto current=LoginStartup::inspectAt(fixture,previous);
    check("explicit disable removes only AURA value",LoginStartup::setAt(fixture,previous,false,current).wasOk()&&LoginStartup::inspectAt(fixture,previous).state==State::absent);
    state=LoginStartup::inspectAt(fixture,executable);
    check("disabled removal is idempotent",LoginStartup::setAt(fixture,executable,false,state).wasOk());
    for (const auto& command : {juce::String("\"C:\\Windows\\notepad.exe\""),LoginStartup::commandFor(executable)+" --extra",executable.getFullPathName()+" --login-tray",
        LoginStartup::commandFor(executable,LoginStartup::Mode::connect)+" --extra",executable.getFullPathName()+" --login-connect"}) {
        const std::wstring text(command.toWideCharPointer());
        const auto written=RegSetValueExW(key,name,0,REG_SZ,reinterpret_cast<const BYTE*>(text.c_str()),DWORD((text.size()+1)*sizeof(wchar_t)));
        auto conflict=LoginStartup::inspectAt(fixture,executable);
        check("unknown/extra/unquoted command collision is preserved",written==0&&conflict.state==State::conflict
            &&LoginStartup::setAt(fixture,executable,true,conflict).failed()&&LoginStartup::setAt(fixture,executable,false,conflict).failed()
            &&LoginStartup::inspectAt(fixture,executable).bytes==conflict.bytes);
    }
    RegSetValueExW(key,name,0,REG_DWORD,reinterpret_cast<const BYTE*>(&sentinel),sizeof(sentinel));
    auto wrongType=LoginStartup::inspectAt(fixture,executable);
    check("wrong registry type is not adopted or deleted",wrongType.state==State::conflict&&LoginStartup::setAt(fixture,executable,false,wrongType).failed()
        &&LoginStartup::inspectAt(fixture,executable).bytes==wrongType.bytes);
    const wchar_t unterminated[]{L'x',L'y'};
    RegSetValueExW(key,name,0,REG_SZ,reinterpret_cast<const BYTE*>(unterminated),sizeof(unterminated));
    check("unterminated string rejected",LoginStartup::inspectAt(fixture,executable).state==State::conflict);
    const wchar_t embedded[]{L'x',0,L'y',0};
    RegSetValueExW(key,name,0,REG_SZ,reinterpret_cast<const BYTE*>(embedded),sizeof(embedded));
    check("embedded null cannot hide extra command",LoginStartup::inspectAt(fixture,executable).state==State::conflict);
    std::wstring huge(33000,L'x');
    RegSetValueExW(key,name,0,REG_SZ,reinterpret_cast<const BYTE*>(huge.c_str()),DWORD((huge.size()+1)*sizeof(wchar_t)));
    auto oversized=LoginStartup::inspectAt(fixture,executable);
    check("oversized value is bounded and cannot be overwritten",oversized.state==State::unavailable&&LoginStartup::setAt(fixture,executable,true,oversized).failed());
    RegDeleteValueW(key,name);
    const auto missing=directory.getChildFile("missing").getChildFile("AURA Rack.exe");
    check("missing executable does not create entry",LoginStartup::setAt(fixture,missing,true,LoginStartup::inspectAt(fixture,missing)).failed()
        &&LoginStartup::inspectAt(fixture,missing).state==State::absent);
    const auto tooLong=directory.getChildFile(juce::String::repeatedString("x",270)).getChildFile("AURA Rack.exe");
    check("Run260 command bound is enforced",LoginStartup::commandFor(tooLong).isEmpty());
    const auto failedKey=fixture+"\\nonvolatile-child";
    check("native create failure does not publish registration",LoginStartup::setAt(failedKey,executable,true,LoginStartup::inspectAt(failedKey,executable)).failed()
        &&LoginStartup::inspectAt(failedKey,executable).state==State::absent);
    DWORD retained=0,size=sizeof(retained),type=0;
    check("all operations preserve unrelated value",RegQueryValueExW(key,L"Unrelated",nullptr,&type,reinterpret_cast<BYTE*>(&retained),&size)==0&&type==REG_DWORD&&retained==sentinel);
    RegCloseKey(key);key=nullptr;
    check("exact owned volatile fixture key removed without recursion",fixture.startsWith("Software\\AURA.LoginFixture.")&&RegDeleteKeyW(HKEY_CURRENT_USER,fixture.toWideCharPointer())==ERROR_SUCCESS);
    const auto actualAfter=LoginStartup::inspect();
    check("real AURA login value remains exact",actualBefore.state!=State::unavailable&&actualAfter.state==actualBefore.state
        &&actualAfter.exists==actualBefore.exists&&actualAfter.type==actualBefore.type&&actualAfter.bytes==actualBefore.bytes);
#else
    juce::ignoreUnused(directory);check("non-Windows registration unavailable",LoginStartup::inspect().state==LoginStartup::State::unavailable);
#endif
    return finish();
}
}
