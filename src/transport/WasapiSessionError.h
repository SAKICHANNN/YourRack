#pragma once
#include <cstdint>

namespace aura::transport
{
// Customer HRESULT used only to carry DisconnectReasonFormatChanged through
// the existing first-error path. Windows returns generic invalidation for the closed client.
inline constexpr std::int32_t wasapiSessionFormatChanged = static_cast<std::int32_t>(0xA0047101u);
}
