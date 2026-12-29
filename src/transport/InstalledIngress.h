#pragma once
#include "EndpointCatalog.h"

namespace aura
{
enum class InstalledIngressKind { fxSound, vbCable, yourRack, vbCableLoopback };
struct InstalledIngress
{
    AudioEndpoint endpoint;
    std::wstring instanceId;
    AudioEndpoint playback;
    InstalledIngressKind kind = InstalledIngressKind::fxSound;
};
struct InstalledIngresses
{
    int32_t error = 0;
    uint32_t unavailable = 0;
    std::vector<InstalledIngress> entries;
    bool knownDriverPresent = false; // Hardware and service identified, with or without a usable endpoint.
};
// S_OK when a known present MEDIA devnode is identified, S_FALSE after a
// complete search without a match, or a failing HRESULT if inconclusive.
int32_t queryKnownIngressDrivers();
// Explicit, read-only discovery of known installed ingress families. FxSound
// uses a render loopback endpoint. VB-CABLE pairs one capture receiver with
// each recognized render choice on the same typed PnP instance. If there is
// no unique capture receiver, a verified VB-CABLE render is offered on its
// own as a loopback endpoint.
// Topology -> connected filter's typed PnP instance -> hardware ID and service.
// No friendly-name/GUID inference, trust/signature claim, audio activation,
// installation, settings/default writes or automatic routing.
InstalledIngresses queryInstalledIngresses();
// Recognize an exact VB-CABLE playback pin on the selected capture adapter.
// Failed or ambiguous discovery cannot establish a relationship.
bool installedCablePlaybackFeedsCapture(const std::wstring& captureId, const std::wstring& playbackId);
// A positive identity check for the render-only sink, with no stream open.
bool isYourRackVirtualSink(const std::wstring& renderId);
}
