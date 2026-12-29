#include "PluginLibrary.h"
#include "SpectralProcessor.h"
#include "ColorProcessor.h"
#include "MatrixIrProcessor.h"
#include "GraphicEqProcessor.h"
#include "ParametricEqProcessor.h"
#include "CrossfeedProcessor.h"
#include "ChannelAlignmentProcessor.h"
#include "PeakLimiterProcessor.h"
#include "CompressorProcessor.h"
#include "DynamicEqProcessor.h"
#include "IntuitiveProcessor.h"
#include "TransparentToneProcessor.h"
#include "QShelfProcessor.h"
#include "BandLimitProcessor.h"
#include "StereoFieldProcessor.h"
#include "MidSideProcessor.h"
#include "LoudnessProcessor.h"
#include "SpectrumProcessor.h"
#include "SampleRates.h"
#include "Vst3Identity.h"
#include <cmath>
namespace aura
{
PluginLibrary::SampleRateEligibility PluginLibrary::SampleRateLimits::eligibility(double rate) const noexcept
{
    if (!std::isfinite(rate) || rate <= 0) return SampleRateEligibility::rejected;
    if (!accepts) return SampleRateEligibility::unknown;
    return rate >= minimum && rate <= maximum && accepts(rate)
        ? SampleRateEligibility::allowed : SampleRateEligibility::rejected;
}
PluginLibrary::PluginLibrary(FormatLoading loading)
{
    if (loading == FormatLoading::eager) juce::addDefaultFormatsToManager(formats);
}
void PluginLibrary::ensureHostedFormat(const juce::String& name)
{
    for (const auto* format : formats.getFormats())
        if (format->getName() == name) return;
   #if JUCE_INTERNAL_HAS_VST3
    if (name == "VST3") formats.addFormat(std::make_unique<juce::VST3PluginFormat>());
   #endif
   #if JUCE_INTERNAL_HAS_LV2
    if (name == "LV2") formats.addFormat(std::make_unique<juce::LV2PluginFormat>());
   #endif
}
juce::Array<PluginRecord> PluginLibrary::scan(const juce::File &f)
{
    lastScanError.clear();
    juce::Array<PluginRecord> found;
    if (f.hasFileExtension("clap"))
    {
#if AURA_ENABLE_CLAP
        juce::StringArray ids;
        const auto descriptions = ClapPlugin::scan(f, &lastScanError, &ids);
        for (int i = 0; i < descriptions.size(); ++i)
        { PluginRecord record(descriptions[i]); record.nativeId = ids[i]; found.add(std::move(record)); }
#else
        lastScanError = "CLAP provider is disabled in this build.";
#endif
        return found;
    }
    if (f.hasFileExtension("vst3")) ensureHostedFormat("VST3");
    else if (f.hasFileExtension("lv2")) ensureHostedFormat("LV2");
    for (auto *format : formats.getFormats())
    {
        if (!format->fileMightContainThisPluginType(f.getFullPathName()))
            continue;
        juce::OwnedArray<juce::PluginDescription> result;
        format->findAllTypesForFile(result, f.getFullPathName());
        for (auto *d : result)
        {
            PluginRecord record(*d);
            if (d->pluginFormatName == "LV2") record.nativeId = d->fileOrIdentifier;
            if (d->pluginFormatName == "VST3")
            {
                auto instance = create(*d, 48000, 256);
                if (instance->processor) record.nativeId = vst3::instanceCid(*instance->processor);
            }
            found.add(std::move(record));
            if (d->pluginFormatName == "LV2")
                lv2Bundles.set(d->fileOrIdentifier, f.getFullPathName());
        }
    }
    if (found.isEmpty())
        lastScanError = "No supported descriptors in this file or bundle.";
    return found;
}
const std::array<PluginLibrary::BuiltinDescriptor, 33>& PluginLibrary::builtins()
{
    // Reuse the same predicates and bounds that govern processor preparation.
    // These descriptors can be queried without creating any processor.
    static const SampleRateLimits spectralRates{SpectralProcessor::minimumSampleRate,
        SpectralProcessor::maximumSampleRate, &SpectralProcessor::validSampleRate};
    static const SampleRateLimits colorRates{ColorProcessor::minimumSampleRate,
        ColorProcessor::maximumSampleRate, &ColorProcessor::validSampleRate};
    static const SampleRateLimits eqRates{ParametricEqKernel::minimumSampleRate,
        ParametricEqKernel::maximumSampleRate, &ParametricEqKernel::validRate};
    static const SampleRateLimits crossfeedRates{CrossfeedKernel::minimumSampleRate,
        CrossfeedKernel::maximumSampleRate, &CrossfeedKernel::validRate};
    static const SampleRateLimits nominalRates{double(internalProcessingSampleRates.front()),
        double(internalProcessingSampleRates.back()), &supportedInternalProcessingSampleRate};
    static const SampleRateLimits compressorRates{CompressorKernel::minimumSampleRate,
        CompressorKernel::maximumSampleRate, &CompressorKernel::validRate};
    static const SampleRateLimits dynamicEqRates{DynamicEqProcessor::minimumSampleRate,
        DynamicEqProcessor::maximumSampleRate, &DynamicEqProcessor::validSampleRate};
    static const SampleRateLimits intuitiveRates{IntuitiveKernel::minimumSampleRate,
        IntuitiveKernel::maximumSampleRate, &IntuitiveKernel::validRate};
    static const SampleRateLimits toneRates{TransparentToneKernel::minimumSampleRate,
        TransparentToneKernel::maximumSampleRate, &TransparentToneKernel::validRate};
    static const std::array<BuiltinDescriptor, 33> entries{{
        {"Trim", "Trim", "Trim / gain", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<Builtin>("Trim"); }},
        {"Warmth", "Warmth", "Warmth / saturation", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<Builtin>("Warmth"); }},
        {"High-pass", "High-pass", "High-pass / rumble filter", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<Builtin>("High-pass"); }},
        {"spectral-resonance", "Spectral Resonance", "Spectral Resonance / dynamic cuts", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<SpectralProcessor>(); }, false, spectralRates},
        {"harmonic-color-4x", "Harmonic Color 4x", "Harmonic Color / 4x FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ColorProcessor>(4); }, false, colorRates},
        {"harmonic-color-8x", "Harmonic Color 8x", "Harmonic Color / 8x FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ColorProcessor>(8); }, false, colorRates},
        {"parametric-eq", "Parametric EQ", "Parametric EQ / five-band tone", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ParametricEqProcessor>(); }, false, eqRates},
        {"parametric-eq-linear", "Linear Parametric EQ", "Linear Parametric EQ / five-band FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ParametricEqProcessor>(ParametricEqProcessor::PhaseMode::linearPhase); }, false, eqRates},
        {"parametric-eq-linear-short", "Short Linear Parametric EQ", "Short Linear Parametric EQ / five-band FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ParametricEqProcessor>(ParametricEqProcessor::PhaseMode::linearPhase, true); }, false, eqRates},
        {"crossfeed", "Crossfeed", "Crossfeed / adjustable headphone space", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<CrossfeedProcessor>(); }, false, crossfeedRates},
        {"channel-alignment", "Channel Alignment", "Channel Alignment / gain, polarity and timing", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ChannelAlignmentProcessor>(); }, false, nominalRates},
        {"precision-alignment", "Precision Alignment", "Precision Alignment / fractional speaker timing", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<ChannelAlignmentProcessor>(true); }, false, nominalRates},
        {"peak-limiter", "Peak Limiter", "Peak Limiter / linked sample peak", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<PeakLimiterProcessor>(); }, false, nominalRates},
        {"low-q-shelf", "Low Q Shelf", "Low Q Shelf / adjustable resonance", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(false); }, false, nominalRates},
        {"high-q-shelf", "High Q Shelf", "High Q Shelf / adjustable resonance", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(true); }, false, nominalRates},
        {"low-q-shelf-linear", "Low Q Shelf (Linear Phase)", "Low Q Shelf / linear-phase FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(false, QShelfProcessor::Phase::linear); }, false, nominalRates},
        {"high-q-shelf-linear", "High Q Shelf (Linear Phase)", "High Q Shelf / linear-phase FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(true, QShelfProcessor::Phase::linear); }, false, nominalRates},
        {"low-q-shelf-linear-short", "Low Q Shelf (Short Linear Phase)", "Low Q Shelf / short linear-phase FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(false, QShelfProcessor::Phase::shortLinear); }, false, nominalRates},
        {"high-q-shelf-linear-short", "High Q Shelf (Short Linear Phase)", "High Q Shelf / short linear-phase FIR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<QShelfProcessor>(true, QShelfProcessor::Phase::shortLinear); }, false, nominalRates},
        {"stereo-field", "Stereo Field", "Stereo Field / width and mono", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<StereoFieldProcessor>(); }, false, nominalRates},
        {"ms-encode", "Mid/Side Encoder", "M/S Encode / LR to MS", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<MidSideProcessor>(MidSideMode::encode); }, false, nominalRates},
        {"ms-decode", "Mid/Side Decoder", "M/S Decode / MS to LR", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<MidSideProcessor>(MidSideMode::decode); }, false, nominalRates},
        {"loudness-meter", "Loudness Meter", "Loudness Meter / momentary, short-term and integrated", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<LoudnessProcessor>(); }, false, nominalRates},
        {"matrix-ir", "Matrix IR", "Matrix IR / speaker and room response", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<MatrixIrProcessor>(); }, true, nominalRates},
        {"graphic-eq", "Curve EQ", "Curve EQ / imported minimum-phase correction", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<GraphicEqProcessor>(); }, true, nominalRates},
        {"spectral-resonance-short", "Spectral Resonance Short", "Spectral Resonance Short / shorter analysis window", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<SpectralProcessor>(SpectralProcessor::AnalysisMode::shortWindow); }, false, spectralRates},
        {"spectral-resonance-bass", "Spectral Resonance Bass", "Spectral Bass / long-window music processing", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<SpectralProcessor>(SpectralProcessor::AnalysisMode::bassLong); }, false, spectralRates},
        {"spectrum-analyzer", "Spectrum Analyzer", "Spectrum Analyzer / stereo frequency observation", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<SpectrumProcessor>(); }, false, nominalRates},
        {"band-limit", "Band Limit", "Band Limit / low and high cut", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<BandLimitProcessor>(); }, false, nominalRates},
        {"stereo-compressor", "Stereo Compressor", "Stereo Compressor / linked dynamics", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<CompressorProcessor>(); }, false, compressorRates},
        {"intuitive-voicing", "Intuitive Voicing", "Intuitive Voicing / 直觉调音", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<IntuitiveProcessor>(); }, false, intuitiveRates},
        {"intuitive-tone", "Transparent Tone", "Transparent Tone / 透明音色", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<TransparentToneProcessor>(); }, false, toneRates},
        {"dynamic-eq", "Dynamic EQ", "Dynamic EQ / linked causal bell", 1, []() -> std::unique_ptr<juce::AudioProcessor> { return std::make_unique<DynamicEqProcessor>(); }, false, dynamicEqRates},
    }};
    return entries;
}
const PluginLibrary::BuiltinDescriptor* PluginLibrary::findBuiltin(const juce::String& id, int version)
{
    for (const auto& entry : builtins())
        if (id == entry.id && version == entry.version) return &entry;
    return nullptr;
}
std::unique_ptr<Slot> PluginLibrary::builtin(const juce::String &name)
{
    auto slot = std::make_unique<Slot>();
    slot->builtin = name;
    slot->description.name = name;
    slot->description.pluginFormatName = "Internal";
    slot->identity = session::identity("Internal", "builtin", name);
    slot->locator = session::locator("unknown", "", "");
    if (const auto* entry = findBuiltin(name))
    {
        slot->description.name = entry->name;
        slot->processor = entry->create();
    }
    else slot->error = "Unsupported built-in effect: " + name;
    return slot;
}
namespace
{
juce::AudioProcessor::BusesLayout sidechainLayout(const juce::AudioProcessor& processor)
{
    auto layout = processor.getBusesLayout();
    for (auto& bus : layout.inputBuses) bus = juce::AudioChannelSet::disabled();
    for (auto& bus : layout.outputBuses) bus = juce::AudioChannelSet::disabled();
    if (layout.inputBuses.size() >= 2 && !layout.outputBuses.isEmpty())
    {
        layout.inputBuses.getReference(0) = juce::AudioChannelSet::stereo();
        // Retain the provider's declared detector shape; never select an
        // alternate mono/stereo layout as an implicit fallback.
        layout.inputBuses.getReference(1) = processor.getBus(true, 1)->getLastEnabledLayout();
        layout.outputBuses.getReference(0) = juce::AudioChannelSet::stereo();
    }
    return layout;
}
}
bool PluginLibrary::supportsExternalSidechain(const juce::AudioProcessor& processor)
{
    const auto stereo = juce::AudioChannelSet::stereo();
    return processor.getBusCount(true) >= 2 && processor.getBusCount(false) >= 1
        && processor.getBus(true, 0)->getLastEnabledLayout() == stereo
        && (processor.getBus(true, 1)->getLastEnabledLayout() == stereo
            || processor.getBus(true, 1)->getLastEnabledLayout() == juce::AudioChannelSet::mono())
        && processor.getBus(false, 0)->getLastEnabledLayout() == stereo;
}
bool PluginLibrary::validAudioLayout(const juce::AudioProcessor& processor, bool externalSidechain)
{
    const auto layout = processor.getBusesLayout();
    if (layout.inputBuses.isEmpty() || layout.outputBuses.isEmpty()) return false;
    const int inputs = layout.inputBuses[0].size(), outputs = layout.outputBuses[0].size();
    if (externalSidechain)
    {
        if (layout.inputBuses.size() < 2 || layout.inputBuses[0] != juce::AudioChannelSet::stereo()
            || (layout.inputBuses[1] != juce::AudioChannelSet::stereo() && layout.inputBuses[1] != juce::AudioChannelSet::mono())
            || layout.outputBuses[0] != juce::AudioChannelSet::stereo()
            || processor.getTotalNumInputChannels() != 2 + layout.inputBuses[1].size()
            || processor.getTotalNumOutputChannels() != 2) return false;
    }
    else if (inputs < 1 || inputs > 2 || outputs < 1 || outputs > 2) return false;
    for (int bus = externalSidechain ? 2 : 1; bus < layout.inputBuses.size(); ++bus)
        if (!layout.inputBuses[bus].isDisabled()) return false;
    for (int bus = 1; bus < layout.outputBuses.size(); ++bus)
        if (!layout.outputBuses[bus].isDisabled()) return false;
    return true;
}
bool PluginLibrary::configureAudioLayout(juce::AudioProcessor& processor, bool externalSidechain, bool requireStereo)
{
    if (externalSidechain)
        return supportsExternalSidechain(processor) && processor.setBusesLayout(sidechainLayout(processor))
            && validAudioLayout(processor, true);
    const auto setMain = [&](const juce::AudioChannelSet& channels)
    {
        auto layout = processor.getBusesLayout();
        if (layout.inputBuses.isEmpty() || layout.outputBuses.isEmpty()) return false;
        for (auto& bus : layout.inputBuses) bus = juce::AudioChannelSet::disabled();
        for (auto& bus : layout.outputBuses) bus = juce::AudioChannelSet::disabled();
        layout.inputBuses.getReference(0) = channels;
        layout.outputBuses.getReference(0) = channels;
        return processor.setBusesLayout(layout) && processor.getTotalNumInputChannels() == channels.size()
            && processor.getTotalNumOutputChannels() == channels.size() && validAudioLayout(processor, false);
    };
    return setMain(juce::AudioChannelSet::stereo()) || (!requireStereo && setMain(juce::AudioChannelSet::mono()));
}
std::unique_ptr<Slot> PluginLibrary::create(const juce::PluginDescription &desc, double sr, int bs,
                                            const juce::String &sourceBundle, const juce::String& nativeId,
                                            bool externalSidechain)
{
    auto s = std::make_unique<Slot>();
    s->externalSidechain = externalSidechain;
    s->description = desc;
    s->identity = session::identity(desc.pluginFormatName,
        desc.pluginFormatName == "LV2" ? "lv2-uri" : desc.pluginFormatName == "CLAP" && nativeId.isNotEmpty() ? "clap-id"
            : desc.pluginFormatName == "VST3" && nativeId.isNotEmpty() ? "vst3-cid" : "legacy-juce32",
        desc.pluginFormatName == "LV2" ? desc.fileOrIdentifier : (desc.pluginFormatName == "CLAP" || desc.pluginFormatName == "VST3") && nativeId.isNotEmpty()
            ? (desc.pluginFormatName == "VST3" ? nativeId.toUpperCase() : nativeId) : juce::String(desc.uniqueId));
    s->locator = session::locator(session::platform(), desc.fileOrIdentifier, sourceBundle);
    if (externalSidechain && !supportsExternalSidechainFormat(desc.pluginFormatName))
    { s->error = "External sidechain requires a supported stereo VST3 or CLAP effect."; return s; }
    if (!pluginFormatEnabled(desc.pluginFormatName))
    {
        s->sourceBundle = sourceBundle;
        s->error = desc.pluginFormatName + " provider is disabled or unavailable in this build.";
        return s; // Caller retains the complete missing session record and opaque state.
    }
    if (desc.isInstrument)
    {
        s->error = "Instrument plugins are not supported in the system-output effect chain.";
        return s;
    }
    if (desc.pluginFormatName == "VST3" && nativeId.isNotEmpty() && !vst3::validCid(nativeId))
    { s->error = "Invalid VST3 component CID."; return s; }
    if (desc.pluginFormatName == "LV2")
    {
        s->sourceBundle = sourceBundle.isNotEmpty() ? sourceBundle : lv2Bundles[desc.fileOrIdentifier];
        s->locator = session::locator(session::platform(), desc.fileOrIdentifier, s->sourceBundle);
        if (s->sourceBundle.isNotEmpty())
        {
            juce::File bundle(s->sourceBundle);
            if (!bundle.isDirectory() || !bundle.hasFileExtension("lv2"))
            {
                s->error = "LV2 source bundle is missing: " + s->sourceBundle;
                return s;
            }
            bool matched = false;
            for (const auto &discovered : scan(bundle))
                matched |= discovered.pluginFormatName == "LV2" &&
                           discovered.fileOrIdentifier == desc.fileOrIdentifier;
            if (!matched)
            {
                s->error = "LV2 URI was not found in the recorded source bundle.";
                return s;
            }
        }
    }
#if AURA_ENABLE_CLAP
    if (desc.pluginFormatName == "CLAP")
        s->processor = ClapPlugin::create(desc, s->error, nativeId);
    else
#endif
    {
        ensureHostedFormat(desc.pluginFormatName);
        s->processor = formats.createPluginInstance(desc, sr, bs, s->error);
    }
    if (s->processor && desc.pluginFormatName == "VST3" && nativeId.isNotEmpty())
    {
        const auto actual = vst3::instanceCid(*s->processor);
        if (actual.isEmpty() || !actual.equalsIgnoreCase(nativeId))
        {
            s->error = actual.isEmpty() ? "VST3 component identity could not be verified; state was not restored."
                : "VST3 component CID changed; state was not restored.";
            s->processor.reset();
        }
    }
    if (s->processor)
    {
        if (!configureAudioLayout(*s->processor, externalSidechain))
        {
            s->error = externalSidechain ? "Plugin does not support stereo main input/output and one mono/stereo sidechain."
                : "Only mono/stereo audio effects with disabled auxiliary buses are supported.";
            s->processor.reset();
        }
    }
    if (!s->processor && s->error.isEmpty())
        s->error = "Plugin unavailable or unsupported.";
    s->locator = session::locator(session::platform(), desc.fileOrIdentifier, s->sourceBundle);
#if AURA_ENABLE_CLAP
    if (auto* clap = dynamic_cast<ClapPlugin*>(s->processor.get()))
    {
        s->identity = session::identity("CLAP", "clap-id", clap->getNativeId());
        clap->fillInPluginDescription(s->description);
        // Recreating an unchanged instance is not a new catalog scan. Keep
        // the recorded scan time only when every other native field agrees;
        // updated binaries/metadata retain their fresh description and time.
        if (desc.lastInfoUpdateTime.toMilliseconds() != 0)
        {
            auto recordedTime = s->description;
            recordedTime.lastInfoUpdateTime = desc.lastInfoUpdateTime;
            if (recordedTime.createXml()->isEquivalentTo(desc.createXml().get(), true))
                s->description.lastInfoUpdateTime = desc.lastInfoUpdateTime;
        }
    }
#endif
    if (s->processor && desc.pluginFormatName == "LV2")
    {
        if (s->processor->getParameters().size() > 4096)
        { s->error = "LV2 host parameter count exceeds the session limit."; s->processor.reset(); }
        else s->lv2HostValues = std::make_unique<Lv2HostParameters>(*s->processor);
    }
    return s;
}
void PluginLibrary::remember(const juce::PluginDescription &d)
{
    remember(PluginRecord(d));
}
void PluginLibrary::remember(const PluginRecord &d, bool refreshMetadata)
{
    const bool native = (d.pluginFormatName == "CLAP" || d.pluginFormatName == "LV2" || d.pluginFormatName == "VST3") && d.nativeId.isNotEmpty();
    for (auto &existing : catalog)
        if (existing.pluginFormatName == d.pluginFormatName && existing.fileOrIdentifier == d.fileOrIdentifier
            && (((d.pluginFormatName == "VST3" ? existing.nativeId.equalsIgnoreCase(d.nativeId) : existing.nativeId == d.nativeId) && (native || existing.isDuplicateOf(d)))
                || (d.pluginFormatName == "VST3" && existing.isDuplicateOf(d)
                    && ((native && existing.nativeId.isEmpty()) || (!refreshMetadata && d.nativeId.isEmpty())))))
        {
            if (refreshMetadata) existing = d;
            if (existing.pluginFormatName == "VST3") existing.nativeId = existing.nativeId.toUpperCase();
            return;
        }
    catalog.add(d);
    if (d.pluginFormatName == "VST3") catalog.getReference(catalog.size() - 1).nativeId = d.nativeId.toUpperCase();
}
juce::var PluginLibrary::descriptionsToJson(const juce::Array<PluginRecord> &a) const
{
    juce::Array<juce::var> result;
    for (auto &d : a)
    {
        auto *record = new juce::DynamicObject();
        record->setProperty("description", d.createXml()->toString());
        record->setProperty("nativeId", d.nativeId);
        record->setProperty("sourceBundle",
                            d.pluginFormatName == "LV2" ? lv2Bundles[d.fileOrIdentifier] : "");
        result.add(juce::var(record));
    }
    return juce::var(result);
}
juce::Array<PluginRecord> PluginLibrary::descriptionsFromJson(const juce::var &v)
{
    juce::Array<PluginRecord> out;
    if (auto *a = v.getArray())
        for (auto &item : *a)
            if (auto xml = juce::parseXML(item.isObject() ? item["description"].toString() : item.toString()))
            {
                PluginRecord d;
                if (d.loadFromXml(*xml))
                {
                    if (item.isObject() && !item["nativeId"].isVoid())
                    {
                        if (!item["nativeId"].isString() || item["nativeId"].toString().getNumBytesAsUTF8() > 4096) continue;
                        d.nativeId = item["nativeId"].toString();
                        if (d.pluginFormatName == "VST3" && d.nativeId.isNotEmpty() && !vst3::validCid(d.nativeId)) continue;
                        if (d.pluginFormatName == "VST3") d.nativeId = d.nativeId.toUpperCase();
                        if (d.pluginFormatName == "LV2" && d.nativeId.isNotEmpty() && d.nativeId != d.fileOrIdentifier) continue;
                    }
                    if (d.pluginFormatName == "LV2") d.nativeId = d.fileOrIdentifier;
                    if (d.pluginFormatName == "LV2" && item.isObject() && item["sourceBundle"].isString() &&
                        item["sourceBundle"].toString().length() < 32768)
                        lv2Bundles.set(d.fileOrIdentifier, item["sourceBundle"].toString());
                    out.add(d);
                }
            }
    return out;
}
} // namespace aura
