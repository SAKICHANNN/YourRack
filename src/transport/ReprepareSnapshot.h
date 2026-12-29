#pragma once
#include "SessionSnapshot.h"
#include "LiveSessionReceipt.h"

namespace aura
{
// Fixed sibling of the stopped snapshot in the fresh, owned worker generation.
// Written ONLY after the snapshot write/flush/close succeeded. File presence,
// exit9 and a valid session alone never establish that success.
inline juce::File reprepareReceiptFile(const juce::File& snapshot)
{ return snapshot.getSiblingFile(snapshot.getFileName() + ".reprepare.json"); }
inline bool writeReprepareReceipt(const juce::File& snapshot, DWORD pid)
{
    const auto text = snapshot.loadFileAsString();
    if (!pid || !session::shape(juce::JSON::parse(text))) return false;
    auto* record = new juce::DynamicObject();
    record->setProperty("schema", "aura-stopped-reprepare-v1");
    record->setProperty("workerPid", static_cast<juce::int64>(pid));
    record->setProperty("snapshotBytes", snapshot.getSize());
    // A content-change guard, not a cryptographic security boundary.
    record->setProperty("snapshotHash", juce::String(text.hashCode64()));
    const juce::var value(record);
    SessionSnapshot receipt;
    return receipt.reserve(reprepareReceiptFile(snapshot)).isEmpty()
        && receipt.write(value).isEmpty();
}
inline bool readReprepareReceipt(const juce::File& snapshot, DWORD pid)
{
    const auto file = reprepareReceiptFile(snapshot);
    if (!pid || !file.existsAsFile() || file.getSize() <= 0 || file.getSize() > 1024
        || !snapshot.existsAsFile() || snapshot.getSize() <= 0 || snapshot.getSize() > 32 * 1024 * 1024) return false;
    const auto text = file.loadFileAsString();
    if (!detail::completeLiveReceiptJson(text.toRawUTF8(), text.getNumBytesAsUTF8())) return false;
    const auto record = juce::JSON::parse(text);
    const auto content = snapshot.loadFileAsString();
    return record["schema"].toString() == "aura-stopped-reprepare-v1"
        && (record["workerPid"].isInt() || record["workerPid"].isInt64())
        && static_cast<juce::int64>(record["workerPid"]) == pid
        && (record["snapshotBytes"].isInt() || record["snapshotBytes"].isInt64())
        && static_cast<juce::int64>(record["snapshotBytes"]) == snapshot.getSize()
        && record["snapshotHash"].isString() && record["snapshotHash"].toString() == juce::String(content.hashCode64())
        && session::shape(juce::JSON::parse(content));
}
}
