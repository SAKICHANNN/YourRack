#include "Appearance.h"
#if JUCE_WINDOWS
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace aura::hifi
{
namespace
{
Skin fromToken(const juce::String& token)
{
    return token == "titanium" ? Skin::titanium : token == "modern" ? Skin::modern : Skin::analog;
}
bool valid(Skin value) { return value == Skin::analog || value == Skin::titanium || value == Skin::modern; }
Skin& selected()
{
    static Skin value = fromToken(juce::SystemStats::getEnvironmentVariable("AURA_INTERFACE_SKIN", {}));
    return value;
}
}
Skin currentSkin() { return selected(); }
const char* skinToken(Skin value) noexcept
{
    switch (value)
    {
        case Skin::titanium: return "titanium";
        case Skin::modern: return "modern";
        case Skin::analog: break;
    }
    return "analog";
}
bool setSkin(Skin value)
{
    if (!valid(value)) return false; // Out-of-range casts never reach the environment or the cached selection.
    // Native CreateProcess with no custom environment inherits this block.
    // No user/system environment or registry value is modified.
#if JUCE_WINDOWS
    const wchar_t* token = value == Skin::modern ? L"modern" : value == Skin::titanium ? L"titanium" : L"analog";
    if (!SetEnvironmentVariableW(L"AURA_INTERFACE_SKIN", token)) return false;
#else
    if (setenv("AURA_INTERFACE_SKIN", skinToken(value), 1) != 0) return false;
#endif
    selected() = value;
    return true;
}
}
