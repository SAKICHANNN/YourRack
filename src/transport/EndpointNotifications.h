#pragma once
#include <cstdint>
#include <memory>

namespace aura
{
// Owner-thread lifetime. MMDevice callbacks only publish atomic dirty reasons;
// no endpoint queries, UI access, device changes or audio streams.
class EndpointNotifications final
{
public:
    static constexpr uint32_t propertiesChanged = 1u, deviceListChanged = 2u, streamConfigurationChanged = 4u;
    enum class Subscription { system, manual };
    explicit EndpointNotifications(Subscription = Subscription::system);
    ~EndpointNotifications();
    bool registered() const noexcept;
    int32_t error() const noexcept;
    // Properties still require stopped discovery, but do not prove that any
    // endpoint was added, removed or changed availability.
    uint32_t consumeChanges() noexcept;
    // Default render roles can be re-read while a route owns its devices.
    bool consumeDefaultChanges() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
