#pragma once
#include "LoopbackProcessor.h"

namespace aura::measurement
{
// The caller supplies the hash of its immutable, already copied snapshot.
// Construction/destruction belong to the JUCE-initialized helper owner.
std::unique_ptr<LoopbackProcessor> makeSavedRackLoopbackProcessor(
    const std::filesystem::path&, const std::string& expectedSha256, DigitalLoopback::Timing, std::string& error);
}
