#pragma once
#include "PluginCapabilities.h"
#if AURA_ENABLE_CLAP
#include "ClapPlugin.h"
#endif
#include "ProcessGraph.h"
#include <array>

namespace aura
{
// Carry provider identity through isolated scanner JSON without reducing it to
// PluginDescription's 32-bit hash. Inherited fields remain display/locator hints.
struct PluginRecord : juce::PluginDescription
{
    PluginRecord() = default;
    PluginRecord(const juce::PluginDescription& d) : juce::PluginDescription(d) {}
    juce::String nativeId;
};
class PluginLibrary
{
  public:
    enum class SampleRateEligibility { unknown, allowed, rejected };
    struct SampleRateLimits
    {
        // Zero bounds and no predicate mean no explicit processor rate gate.
        // Known bounds are inclusive, but a predicate may require exact rates.
        double minimum = 0, maximum = 0;
        bool (*accepts)(double) = nullptr;
        // Rate eligibility only: settings, assets, blocks, allocation and DSP
        // preparation/quality still require their existing runtime checks.
        SampleRateEligibility eligibility(double) const noexcept;
    };
    struct BuiltinDescriptor
    {
        const char* id; // Persisted logical identity, independent of UI text.
        const char* name;
        const char* menuLabel;
        int version;
        std::unique_ptr<juce::AudioProcessor> (*create)();
        bool requiresAsset = false; // Authoring must configure before insertion.
        SampleRateLimits sampleRates{};
    };
    static const std::array<BuiltinDescriptor, 33>& builtins();
    static const BuiltinDescriptor* findBuiltin(const juce::String& id, int version = 1);
    enum class FormatLoading { eager, onDemand };
    explicit PluginLibrary(FormatLoading = FormatLoading::eager);
    juce::AudioPluginFormatManager formats;
    juce::Array<PluginRecord> catalog;
    juce::String lastScanError;
    juce::String sourceBundleFor(const PluginRecord& d) const
    { return d.pluginFormatName == "LV2" ? lv2Bundles[d.fileOrIdentifier] : juce::String(); }
    juce::Array<PluginRecord> scan(const juce::File &);
    std::unique_ptr<Slot> create(const juce::PluginDescription &, double, int,
                                 const juce::String &sourceBundle = {}, const juce::String& nativeId = {},
                                 bool externalSidechain = false);
    std::unique_ptr<Slot> create(const PluginRecord& d, double sr, int bs, const juce::String& bundle = {})
    { return create(static_cast<const juce::PluginDescription&>(d), sr, bs, bundle, d.nativeId); }
    // Native providers do not require discovery or external format initialisation.
    static std::unique_ptr<Slot> builtin(const juce::String &);
    // Exact host-owned bus contract, independent of provider state serialization.
    // Query inspects declared bus shapes only: VST3's nominally const support
    // probe actually changes provider buses. Acceptance is checked on a fresh
    // candidate by configureAudioLayout; enabled mode has no mono fallback.
    static bool supportsExternalSidechain(const juce::AudioProcessor&);
    static bool supportsExternalSidechainFormat(const juce::String& format)
    { return format == "VST3" || format == "CLAP"; }
    static bool validAudioLayout(const juce::AudioProcessor&, bool externalSidechain);
    static bool configureAudioLayout(juce::AudioProcessor&, bool externalSidechain, bool requireStereo = false);
    void remember(const juce::PluginDescription &);
    // Only fresh isolated scanner results may refresh existing display metadata.
    // Loading a saved session must not overwrite newer library descriptions.
    void remember(const PluginRecord &, bool refreshMetadata = false);
    juce::var descriptionsToJson(const juce::Array<PluginRecord> &) const;
    juce::Array<PluginRecord> descriptionsFromJson(const juce::var &);

  private:
    void ensureHostedFormat(const juce::String&);
    juce::StringPairArray lv2Bundles;
};
} // namespace aura
