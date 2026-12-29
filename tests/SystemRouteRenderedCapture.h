#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "transport/SystemRoute.h"
#include "AsioRenderedPcmCapture.h"

namespace aura::test
{
// Development-only cold/control owner. Does not select defaults, launch a
// player, grant the entry event or change the production route's error policy.
class SystemRouteRenderedCapture
{
public:
    static bool requested(DWORD& error) noexcept;
    static bool supported(const SystemRoute::Configuration&) noexcept;
    DWORD prepare(const SystemRoute::Configuration&, const juce::File& status);
    bool poll(const juce::var& status, HANDLE entry, const transport::WorkerProcess&);
    void finish(const juce::var& status) noexcept; // After backend stop/join only.
    void unavailable(DWORD code) noexcept { if (!error) error = code; }
    ~SystemRouteRenderedCapture();
private:
    DWORD write(const wchar_t* name, const juce::var&) noexcept;
    std::unique_ptr<AsioRenderedPcmCapture> capture;
    std::filesystem::path directory;
    uint64_t firstObservedAt = 0;
    DWORD error = ERROR_SUCCESS;
    bool ready = false, gateExceeded = false, elapsed = false, finished = false;
    bool entryObserved = false;
    juce::String previousPhase;
    unsigned marker = 0;
};
}
