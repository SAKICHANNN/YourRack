#pragma once
#include <juce_core/juce_core.h>
#include <memory>

namespace aura::setup
{
class IngressSetupSession
{
public:
    enum class Stage { idle, checking, readyToInstall, existingInput, installing, installed, failed };
    enum class EndpointState { unchecked, active, driverPresent, absent, inconclusive };
    static constexpr bool useExistingInput(EndpointState state) noexcept
    {
        return state == EndpointState::active || state == EndpointState::driverPresent;
    }
    struct Snapshot
    {
        Stage stage = Stage::idle;
        juce::String title, detail;
        juce::File transactionDirectory;
        EndpointState endpointState = EndpointState::unchecked;
        juce::String endpointNames;
        bool busy = false, canInstall = false;
    };

    IngressSetupSession(juce::File bundle, juce::String manifestSha256, juce::String compiledScriptsDigest);
    ~IngressSetupSession();
    IngressSetupSession(const IngressSetupSession&) = delete;
    IngressSetupSession& operator=(const IngressSetupSession&) = delete;
    bool startReview();
    bool refreshEndpoint();
    bool startInstall(void* parentNativeWindow);
    void poll();
    Snapshot snapshot() const;
    bool canClose() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
