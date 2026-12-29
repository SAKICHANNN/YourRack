#pragma once
#include <string>
namespace aura
{
// Exact endpoint, read-only topology/property discovery. No audio client,
// controls, connectors, registry or device configuration are changed.
// Writes a fresh JSON report, including failed-query HRESULTs. False means
// selection/activation/connector-count or output failed; partial fields retain
// their own HRESULTs and must be checked independently by the consumer.
bool inspectEndpointTopology(const std::wstring& endpointId, const std::wstring& outputFile);
// Exact PnP instance; opaque interface paths plus typed SDK reference property.
// False for incomplete enumeration, failed detail/instance queries or no match.
// Reference property errors/type validation and MMDevice mapping HRESULTs are
// independent fields; successful enumeration does not establish a mapping.
bool inspectAudioInterfaces(const std::wstring& instanceId, const std::wstring& outputFile);
}
