#pragma once
#include <string>

namespace aura::deployment {
// The adapter owns its device-information set and durable, create-new receipt.
// Never remove an existing node or guess ownership from a matching hardware ID.
template<class Backend> bool createRootDevice(Backend& backend)
{
    if (!backend.confirmAbsent()) return false;
    if (!backend.record("begin", L"", false)) return false;
    if (!backend.reserve()) return false;
    if (!backend.setHardwareId()) return false;
    const auto instance = backend.instanceId();
    if (instance.empty()) return false;
    if (!backend.record("before-register", instance, false)) return false;
    const bool registered = backend.registerDevice();
    const bool recorded = backend.record("register-result", instance, registered);
    return registered && recorded;
}
}
