#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <cstring>
#include <cstdint>

namespace aura::vst3
{
inline bool validCid(const juce::String& cid)
{
    return cid.length() == 32 && cid.containsOnly("0123456789abcdefABCDEF")
        && cid != juce::String::repeatedString("0", 32);
}
// Read only a complete VST3 v1 preset container produced by the hosted instance.
// CID belongs to its component, not its optional edit controller.
inline juce::String presetCid(const juce::MemoryBlock& block)
{
    const auto size = block.getSize();
    if (size < 56 || size > 8 * 1024 * 1024) return {};
    const auto* bytes = static_cast<const unsigned char*>(block.getData());
    auto number = [&](size_t offset, size_t length)
    {
        uint64_t value = 0;
        for (size_t n = 0; n < length; ++n) value |= uint64_t(bytes[offset + n]) << (8 * n);
        return value;
    };
    if (std::memcmp(bytes, "VST3", 4) != 0 || number(4, 4) != 1) return {};
    const auto cid = juce::String::fromUTF8(reinterpret_cast<const char*>(bytes + 8), 32);
    if (!validCid(cid)) return {};
    const uint64_t list = number(40, 8);
    if (list < 48 || list > size - 8 || std::memcmp(bytes + size_t(list), "List", 4) != 0) return {};
    const uint64_t count = number(size_t(list) + 4, 4);
    if (count == 0 || count > 128 || count > (size - size_t(list) - 8) / 20) return {};
    bool component = false;
    for (uint64_t n = 0; n < count; ++n)
    {
        const auto entry = size_t(list) + 8 + size_t(n) * 20;
        const uint64_t offset = number(entry + 4, 8), length = number(entry + 12, 8);
        if (offset < 48 || offset > list || length > list - offset) return {};
        component |= std::memcmp(bytes + entry, "Comp", 4) == 0;
    }
    return component ? cid.toUpperCase() : juce::String();
}
inline juce::String instanceCid(juce::AudioProcessor& processor)
{
    if (auto* plugin = dynamic_cast<juce::AudioPluginInstance*>(&processor))
        if (const auto* client = plugin->getVST3Client()) return presetCid(client->getPreset());
    return {};
}
}
