#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <juce_core/juce_core.h>
#include "session/SessionSchema.h"
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>

namespace aura
{
namespace detail
{
inline bool completeLiveReceiptJson(const char* data, size_t bytes)
{
    const auto whitespace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t index = 0;
    while (index < bytes && whitespace(data[index])) ++index;
    if (index == bytes || data[index] != '{') return false;
    // Pinned JUCE's recursive parser accepts trailing input. Bound its depth
    // and require one complete object before using it for grammar validation.
    std::array<char, 64> nesting{}; size_t depth = 0;
    bool quoted = false, escaped = false;
    for (; index < bytes; ++index)
    {
        const char c = data[index];
        if (!c) return false;
        if (quoted)
        {
            if (static_cast<unsigned char>(c) < 32) return false;
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
            continue;
        }
        if (c == '"') quoted = true;
        else if (c == '{' || c == '[')
        {
            if (depth == nesting.size()) return false;
            nesting[depth++] = c;
        }
        else if (c == '}' || c == ']')
        {
            if (!depth || nesting[depth - 1] != (c == '}' ? '{' : '[')) return false;
            if (--depth == 0)
            {
                while (++index < bytes) if (!whitespace(data[index])) return false;
                return true;
            }
        }
    }
    return false;
}
}
// A fixed basename under the caller's owned/trusted route directory. No path
// arrives over IPC, and unsigned conversion covers the entire uint64 range.
inline juce::File liveSessionFile(const juce::File& trustedDirectory, uint64_t sequence)
{
    return trustedDirectory.getChildFile("live-session-" + juce::String(std::to_string(sequence)) + ".aura");
}
inline juce::var makeLiveCapture(uint64_t sequence, DWORD pid, uint64_t created)
{
    auto* metadata = new juce::DynamicObject();
    metadata->setProperty("sequence", juce::String(std::to_string(sequence)));
    metadata->setProperty("workerPid", static_cast<juce::int64>(pid));
    metadata->setProperty("workerCreated", juce::String(std::to_string(created)));
    return juce::var(metadata);
}
// This validates a bounded receipt and its top-level session shape. It does
// not instantiate plugins, validate all graph details, or prove a sandbox.
inline bool readLiveSessionReceipt(const juce::File& file, uint64_t sequence, DWORD pid, uint64_t created,
                                  juce::String* error = nullptr)
{
    if (error) error->clear();
    const auto fail = [&](const juce::String& reason) { if (error) *error = reason; return false; };
    if (!sequence || !pid || !created) return fail("Invalid expected live-save identity.");
    constexpr juce::int64 maximumBytes = 32 * 1024 * 1024;
    const auto length = file.getSize();
    if (!file.existsAsFile() || length <= 0 || length > maximumBytes)
        return fail("Live-save receipt is missing, empty, or exceeds 32 MiB.");
    juce::FileInputStream stream(file);
    if (!stream.openedOk()) return fail("Cannot open live-save receipt: " + stream.getStatus().getErrorMessage());
    juce::MemoryBlock bytes;
    const auto read = stream.readIntoMemoryBlock(bytes, maximumBytes + 1);
    if (read != static_cast<size_t>(length) || read > static_cast<size_t>(maximumBytes)
        || !stream.isExhausted() || stream.getStatus().failed())
        return fail("Live-save receipt is incomplete, changed, or unreadable.");
    if (!detail::completeLiveReceiptJson(static_cast<const char*>(bytes.getData()), bytes.getSize()))
        return fail("Live-save receipt has trailing data, incomplete structure, or excessive nesting.");
    juce::var session;
    const auto parsed = juce::JSON::parse(juce::String::fromUTF8(static_cast<const char*>(bytes.getData()),
                                                              static_cast<int>(bytes.getSize())), session);
    if (parsed.failed() || !session.isObject()) return fail("Live-save receipt is not a complete JSON session.");
    if (!aura::session::shape(session))
        return fail("Live-save receipt has an invalid session shape.");
    const auto metadata = session["liveCapture"];
    const auto worker = metadata["workerPid"];
    if (!metadata.isObject() || !metadata["sequence"].isString() || !metadata["workerCreated"].isString()
        || (!worker.isInt() && !worker.isInt64()) || static_cast<juce::int64>(worker) != static_cast<juce::int64>(pid)
        || metadata["sequence"].toString() != juce::String(std::to_string(sequence))
        || metadata["workerCreated"].toString() != juce::String(std::to_string(created)))
        return fail("Live-save receipt does not match the acknowledged worker and sequence.");
    return true;
}
}
