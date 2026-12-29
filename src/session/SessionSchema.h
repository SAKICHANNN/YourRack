#pragma once
#include <juce_core/juce_core.h>

namespace aura::session
{
inline int version(const juce::var& root)
{
    const auto v = root["schema"];
    if (!root.isObject() || (!v.isInt() && !v.isInt64())) return 0;
    const auto number = static_cast<juce::int64>(v);
    return number == 1 || number == 2 || number == 3 ? int(number) : 0;
}
// Bounded top-level shape only. The graph validates node/state semantics before
// constructing a replacement; ownership receipts retain their separate gates.
inline bool shape(const juce::var& root)
{
    const auto* lanes = root["lanes"].getArray();
    return version(root) != 0 && root["protection"].isBool() && lanes
        && !lanes->isEmpty() && lanes->size() <= 8 && root["master"].isObject()
        && root["audio"].isObject()
        && (version(root) != 3 || (root["routing"].isObject() && root["routing"]["connections"].isArray()
            && root["routing"]["connections"].getArray()->size() <= 2048));
}
inline juce::String platform()
{
#if JUCE_WINDOWS
    return "windows";
#elif JUCE_IOS
    return "ios";
#elif JUCE_MAC
    return "macos";
#elif JUCE_ANDROID
    return "android";
#elif JUCE_LINUX
    return "linux";
#else
    return "unknown";
#endif
}
inline juce::var identity(const juce::String& format, const juce::String& kind,
                          const juce::String& value, int builtinVersion = 1)
{
    auto* o = new juce::DynamicObject();
    o->setProperty("format", format); o->setProperty("kind", kind);
    o->setProperty("value", value); o->setProperty("builtinVersion", builtinVersion);
    return juce::var(o);
}
inline bool validIdentity(const juce::var& value)
{
    return value.isObject() && value["format"].isString() && value["format"].toString().isNotEmpty()
        && value["format"].toString().getNumBytesAsUTF8() <= 128
        && value["kind"].isString() && value["kind"].toString().isNotEmpty()
        && value["kind"].toString().getNumBytesAsUTF8() <= 128
        && value["value"].isString() && value["value"].toString().isNotEmpty()
        && value["value"].toString().getNumBytesAsUTF8() <= 4096;
}
inline juce::String architecture()
{
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#else
    return "unknown";
#endif
}
inline juce::var locator(const juce::String& host, const juce::String& path, const juce::String& bundle)
{
    auto* o = new juce::DynamicObject(); o->setProperty("platform", host);
    o->setProperty("path", path); o->setProperty("sourceBundle", bundle);
    o->setProperty("architecture", host == "unknown" ? juce::String("unknown") : architecture());
    return juce::var(o);
}
inline bool validLocator(const juce::var& v)
{
    return v.isObject() && v["platform"].isString() && v["platform"].toString().isNotEmpty()
        && v["platform"].toString().length() <= 128 && v["path"].isString()
        && v["path"].toString().length() < 32768 && v["sourceBundle"].isString()
        && v["sourceBundle"].toString().length() < 32768
        && (v["architecture"].isVoid() || (v["architecture"].isString() && v["architecture"].toString().length() <= 128));
}
}
