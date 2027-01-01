#include "ClapPlugin.h"
#include <algorithm>
#include <array>
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/gui.h>
#include <clap/ext/latency.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/thread-check.h>
#include <cmath>
#include <cstring>
#include <map>
#include <limits>
#if JUCE_WINDOWS
#include <windows.h>
#endif

namespace aura
{
namespace
{
thread_local const void *audioInstance = nullptr;
struct AudioScope
{
    const void *previous;
    explicit AudioScope(const void *p) : previous(audioInstance)
    {
        audioInstance = p;
    }
    ~AudioScope()
    {
        audioInstance = previous;
    }
};
bool mainThread()
{
    auto *m = juce::MessageManager::getInstanceWithoutCreating();
    return m && m->isThisTheMessageThread();
}
struct Module
{
    juce::DynamicLibrary library;
    const clap_plugin_entry_t *entry = nullptr;
    const clap_plugin_factory_t *factory = nullptr;
    bool initialised = false;
    ~Module()
    {
        if (initialised)
            entry->deinit();
    }
};
// Access exclusively on message thread. One entry init/deinit pair per loaded DLL.
std::shared_ptr<Module> loadModule(const juce::File &file, juce::String &error)
{
    static std::map<juce::String, std::weak_ptr<Module>> modules;
    const auto path = file.getFullPathName();
    if (auto existing = modules[path].lock())
        return existing;
    auto m = std::make_shared<Module>();
    if (!m->library.open(path))
    {
        error = "Cannot load CLAP library: " + path;
        return {};
    }
    m->entry = static_cast<const clap_plugin_entry_t *>(m->library.getFunction("clap_entry"));
    if (!m->entry || !clap_version_is_compatible(m->entry->clap_version) || !m->entry->init ||
        !m->entry->deinit || !m->entry->get_factory)
    {
        error = "Missing or incompatible CLAP entry";
        return {};
    }
    if (!m->entry->init(path.toRawUTF8()))
    {
        error = "CLAP entry initialization failed";
        return {};
    }
    m->initialised = true;
    m->factory = static_cast<const clap_plugin_factory_t *>(m->entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    if (!m->factory || !m->factory->get_plugin_count || !m->factory->get_plugin_descriptor ||
        !m->factory->create_plugin)
    {
        error = "Missing CLAP plugin factory";
        return {};
    }
    modules[path] = m;
    return m;
}
juce::String descriptorIdRejection(const char *id)
{
    if (!id || !*id)
        return "missing descriptor ID";
    constexpr size_t maximumIdBytes = 4096;
    size_t length = 0;
    while (length <= maximumIdBytes && id[length] != '\0')
        ++length;
    if (length > maximumIdBytes)
        return "descriptor ID exceeds the 4096 byte limit";
    if (!juce::CharPointer_UTF8::isValidString(id, (int)length + 1))
        return "descriptor ID is not valid UTF-8";
    return {};
}
juce::String descriptorRejection(const clap_plugin_descriptor_t *d)
{
    if (!d)
        return "null descriptor";
    if (!d->id || !*d->id || !d->name || !*d->name)
        return "missing descriptor ID or name";
    if (const auto reason = descriptorIdRejection(d->id); reason.isNotEmpty())
        return reason;
    if (!clap_version_is_compatible(d->clap_version))
        return "incompatible descriptor CLAP version";
    bool acceptedCategory = false, instrument = false;
    juce::StringArray features;
    if (d->features)
        for (auto f = d->features; *f; ++f)
        {
            features.add(*f);
            instrument |= std::strcmp(*f, CLAP_PLUGIN_FEATURE_INSTRUMENT) == 0;
            acceptedCategory |= std::strcmp(*f, CLAP_PLUGIN_FEATURE_AUDIO_EFFECT) == 0 ||
                                std::strcmp(*f, CLAP_PLUGIN_FEATURE_ANALYZER) == 0 ||
                                std::strcmp(*f, CLAP_PLUGIN_FEATURE_UTILITY) == 0;
        }
    const auto detail =
        " (features: " + (features.isEmpty() ? juce::String("none") : features.joinIntoString(", ")) + ")";
    if (instrument)
        return "instruments are not supported" + detail;
    if (!acceptedCategory)
        return "requires audio-effect, analyzer or utility category" + detail;
    return {};
}
bool effect(const clap_plugin_descriptor_t *d)
{
    return descriptorRejection(d).isEmpty();
}
juce::PluginDescription describe(const clap_plugin_descriptor_t &d, const juce::File &file)
{
    juce::PluginDescription result;
    result.name = d.name;
    result.descriptiveName = d.description ? d.description : d.name;
    result.pluginFormatName = "CLAP";
    result.category = "Effect";
    result.manufacturerName = d.vendor ? d.vendor : "";
    result.version = d.version ? d.version : "";
    result.fileOrIdentifier = file.getFullPathName();
    result.uniqueId = juce::String::fromUTF8(d.id).hashCode();
    result.deprecatedUid = result.uniqueId;
    result.lastFileModTime = file.getLastModificationTime();
    result.lastInfoUpdateTime = juce::Time::getCurrentTime();
    return result;
}
} // namespace

struct ClapPlugin::Parameter final : juce::HostedAudioProcessorParameter
{
    ClapPlugin &owner;
    clap_param_info_t info;
    const uint32_t index;
    juce::String displayName; // Message-thread metadata; audio uses immutable info.
    std::atomic<float> value{0.0f};
    std::atomic<float> pending{-1.0f};
    Parameter(ClapPlugin &p, clap_param_info_t i, double v, uint32_t n)
        : owner(p), info(i), index(n), displayName(juce::String::fromUTF8(i.name, CLAP_NAME_SIZE))
    {
        value.store(normalise(v));
    }
    float normalise(double v) const
    {
        if (isDiscrete())
        {
            const auto first = std::ceil(info.min_value), last = std::floor(info.max_value);
            if (first == last) return 0.0f;
            // CLAP native values use truncation. JUCE's normalised float is an
            // index on the integer lattice, not an integer boundary to truncate
            // again after lossy float conversion (7/10 would otherwise become 6).
            const auto native = juce::jlimit(first,last,std::trunc(v));
            const auto span = last-first;
            const auto position = std::isfinite(span) ? (native-first)/span
                : (native*.5-first*.5)/(last*.5-first*.5);
            return float(juce::jlimit(0.0,1.0,position));
        }
        return (float)juce::jlimit(0.0, 1.0, (v - info.min_value) / (info.max_value - info.min_value));
    }
    double plain(float v) const
    {
        if (isDiscrete())
        {
            const auto first = std::ceil(info.min_value), last = std::floor(info.max_value);
            if (first == last) return first;
            const auto t = juce::jlimit(0.0,1.0,double(v)), span = last-first;
            // Host sliders select the nearest discrete index. Native text,
            // get_value and plugin events have already been truncated above.
            const auto selected = std::isfinite(span) ? first+std::round(t*span)
                : std::round(first*(1.0-t)+last*t);
            return juce::jlimit(first,last,selected);
        }
        return info.min_value + v * (info.max_value - info.min_value);
    }
    juce::String getParameterID() const override
    {
        return juce::String(info.id);
    }
    float getValue() const override
    {
        return value.load(std::memory_order_relaxed);
    }
    void setValue(float v) override
    {
        if (!std::isfinite(v) || (info.flags & CLAP_PARAM_IS_READONLY))
            return;
        v = juce::jlimit(0.0f, 1.0f, v);
        if (isDiscrete()) v = normalise(plain(v));
        value.store(v, std::memory_order_relaxed);
        pending.store(v, std::memory_order_release);
    }
    float getDefaultValue() const override
    {
        return normalise(info.default_value);
    }
    juce::String getName(int maximum) const override
    {
        return (mainThread() ? displayName : juce::String::fromUTF8(info.name, CLAP_NAME_SIZE)).substring(0, maximum);
    }
    juce::String getLabel() const override
    {
        return {};
    }
    bool isAutomatable() const override
    {
        return (info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0;
    }
    bool isDiscrete() const override { return (info.flags & CLAP_PARAM_IS_STEPPED) != 0; }
    int getNumSteps() const override
    {
        if (!isDiscrete()) return getDefaultNumParameterSteps();
        const auto intervals = std::floor(info.max_value)-std::ceil(info.min_value);
        if (!std::isfinite(intervals) || intervals >= double((std::numeric_limits<int>::max)()-1))
            return getDefaultNumParameterSteps();
        return int(intervals)+1;
    }
    bool isBoolean() const override
    {
        return isDiscrete() && !(info.flags & CLAP_PARAM_IS_ENUM)
            && std::ceil(info.min_value)==0 && std::floor(info.max_value)==1;
    }
    juce::StringArray getAllValueStrings() const override
    {
        juce::StringArray labels;
        const auto steps = getNumSteps();
        // JUCE's default walks every step, including INT_MAX states, and divides
        // by steps-1. Keep small menus useful and huge/single-state ranges safe.
        if (!isDiscrete() || steps > 1000) return labels;
        for (int n=0;n<steps;++n) labels.add(getText(steps==1 ? 0.f : float(n)/float(steps-1),1024));
        return labels;
    }
    juce::String getText(float, int) const override;
    float getValueForText(const juce::String &) const override;
};

struct ClapPlugin::Impl
{
    explicit Impl(ClapPlugin &p) : owner(p)
    {
        host = {CLAP_VERSION, this,      "YourRack", "YourRack",         "",
                YOURRACK_VERSION_STRING, extension, restart, requestProcess, callback};
        input = {this, [](const clap_input_events_t *l) -> uint32_t { return self(l)->eventCount; },
                 [](const clap_input_events_t *l, uint32_t i) -> const clap_event_header_t *
                 {
                     auto *s = self(l);
                     return i < s->eventCount ? &s->events[i].header : nullptr;
                 }};
        output = {this, [](const clap_output_events_t *l, const clap_event_header_t *e) -> bool
                  {
                      auto &s = *static_cast<Impl *>(l->ctx);
                      if (!e || e->space_id != CLAP_CORE_EVENT_SPACE_ID)
                          return false;
                      if (e->type == CLAP_EVENT_PARAM_GESTURE_BEGIN ||
                          e->type == CLAP_EVENT_PARAM_GESTURE_END)
                          return true;
                      if (e->type != CLAP_EVENT_PARAM_VALUE || e->size < sizeof(clap_event_param_value_t))
                          return false;
                      const auto &v = *reinterpret_cast<const clap_event_param_value_t *>(e);
                      if (v.note_id != -1 || v.port_index != -1 || v.channel != -1 || v.key != -1 ||
                          !std::isfinite(v.value))
                          return false;
                      for (auto *p : s.parameters)
                          if (p->info.id == v.param_id)
                          {
                              const float value = p->normalise(v.value);
                              const float previous = p->value.exchange(value, std::memory_order_relaxed);
                              // Read-only meters and unchanged echoes are not
                              // processing edits. Each real transition (also
                              // A->B->A) still invalidates the match.
                              if (!(p->info.flags & CLAP_PARAM_IS_READONLY) && previous != value)
                                  s.owner.notePluginParameterChange();
                              return true;
                          }
                      return false;
                  }};
    }
    ClapPlugin &owner;
    std::shared_ptr<Module> module;
    const clap_plugin_t *plugin = nullptr;
    const clap_plugin_params_t *params = nullptr;
    const clap_plugin_state_t *state = nullptr;
    const clap_plugin_gui_t *gui = nullptr;
    const clap_plugin_latency_t *latency = nullptr;
    clap_host_t host{};
    juce::PluginDescription description;
    juce::String nativeId, error, stateSaveError;
    bool active = false, processing = false;
    int channels = 0, maxFrames = 0;
    std::atomic<bool> failed{false}, restartRequested{false}, pluginRestartRequested{false},
        callbackRequested{false}, flushRequested{false};
    std::atomic<uint32_t> rescanFlags{0};
#if JUCE_WINDOWS
    // A single coalescing resize slot. Session and dimensions share one atomic,
    // so a racing request cannot survive editor closure/recreation (no locks,
    // allocations, message posting or waiting on the audio callback).
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static constexpr uint64_t guiOpenBit = uint64_t{1} << 63;
    static constexpr uint64_t guiDimensionsMask = (uint64_t{1} << 26) - 1;
    static constexpr uint64_t guiSessionMask = ~(guiOpenBit | guiDimensionsMask);
    std::atomic<uint64_t> guiResize{0};
    std::atomic<unsigned> guiClosed{0};
    Editor *editor = nullptr; // Message thread only; callbacks never read this off-thread.
    static bool validGuiSize(uint32_t w, uint32_t h) noexcept
    {
        return w > 0 && h > 0 && w <= 4096 && h <= 4096;
    }
    void setGuiOpen(bool open)
    {
        const auto old = guiResize.load(std::memory_order_acquire);
        const auto session = (old + (uint64_t{1} << 26)) & guiSessionMask;
        guiResize.store(session | (open ? guiOpenBit : 0), std::memory_order_release);
    }
    static bool CLAP_ABI requestGuiResize(const clap_host_t *, uint32_t, uint32_t);
    void serviceGui();
#endif
    bool parameterTopologyInvalid = false, audioTopologyInvalid = false, stateRestoreFailed = false;
    struct PortShape
    {
        clap_id id = CLAP_INVALID_ID;
        uint32_t channels = 0, flags = 0;
        juce::String type;
        bool operator==(const PortShape& other) const
        {
            return id == other.id && channels == other.channels && flags == other.flags && type == other.type;
        }
    };
    std::array<PortShape, 3> portShapes{}; // Main input, main output, optional auxiliary input.
    uint32_t inputPorts = 0, auxiliaryChannels = 0;
    // Main owner opens this construction-only gate after native port validation.
    // It never creates a native CLAP port or changes its activation state.
    bool addingDeclaredAuxiliary = false;
    bool externalAuxiliary = false; // Prepared once while inactive; immutable during processing.
    juce::AudioBuffer<float> inputCopy, auxiliaryInput;
    std::array<float *, 2> inPointers{}, outPointers{}, auxiliaryPointers{};
    std::vector<Parameter *> parameters;
    std::vector<clap_param_info_t> parameterInfo; // Immutable initial provider contract, including unhosted entries.
    std::vector<clap_event_param_value_t> events;
    uint32_t eventCount = 0;
    clap_input_events_t input{};
    clap_output_events_t output{};
    static Impl *self(const clap_input_events_t *e)
    {
        return static_cast<Impl *>(e->ctx);
    }
    static Impl &self(const clap_host_t *h)
    {
        return *static_cast<Impl *>(h->host_data);
    }
    static void CLAP_ABI restart(const clap_host_t *h)
    {
        self(h).pluginRestartRequested.store(true);
    }
    static void CLAP_ABI requestProcess(const clap_host_t *h)
    {
        self(h).flushRequested.store(true);
    }
    static void CLAP_ABI callback(const clap_host_t *h)
    {
        self(h).callbackRequested.store(true);
    }
    static const void *CLAP_ABI extension(const clap_host_t *, const char *id)
    {
        static const clap_host_thread_check_t threads{
            [](const clap_host_t *) -> bool { return mainThread(); },
            [](const clap_host_t *h) -> bool { return audioInstance == &self(h); }};
        static const clap_host_latency_t latencyHost{[](const clap_host_t *h)
                                                     { self(h).restartRequested.store(true); }};
        static const clap_host_params_t paramsHost{
            [](const clap_host_t *h, uint32_t flags)
            {
                auto& s = self(h);
                if (flags & CLAP_PARAM_RESCAN_VALUES)
                {
                    s.owner.notePluginParameterChange();
                    if (mainThread() && !(flags & CLAP_PARAM_RESCAN_ALL))
                    {
                        // A native preset is newer than host edits not yet
                        // consumed by process/flush. Accept it on this main-
                        // thread notice, before later host edits can arrive.
                        for (auto* parameter : s.parameters)
                            parameter->pending.store(-1.0f, std::memory_order_release);
                        s.refreshValues();
                        // A delayed second read could overwrite a newer edit's
                        // displayed value before that edit reaches the plugin.
                        flags &= ~CLAP_PARAM_RESCAN_VALUES;
                    }
                }
                s.rescanFlags.fetch_or(flags);
            },
            [](const clap_host_t *, clap_id, uint32_t) {}, requestProcess};
        static const clap_host_state_t stateHost{[](const clap_host_t* h)
        {
            // CLAP mark_dirty is main-thread only. Never dispatch JUCE's
            // locking listener path from a native processing callback.
            if (!mainThread() || audioInstance == &self(h)) return;
            self(h).owner.updateHostDisplay(juce::AudioProcessorListener::ChangeDetails{}
                .withNonParameterStateChanged(true));
        }};
#if JUCE_WINDOWS
        static const clap_host_gui_t guiHost{
            [](const clap_host_t *) {}, // Drag resizing/hints are deliberately unsupported.
            requestGuiResize,
            [](const clap_host_t *) -> bool { return false; },
            [](const clap_host_t *) -> bool { return false; },
            [](const clap_host_t *h, bool destroyed)
            {
                auto &s = self(h);
                s.guiClosed.fetch_or(destroyed ? 3u : 1u, std::memory_order_release);
                s.guiResize.fetch_and(~guiOpenBit, std::memory_order_acq_rel);
            }};
        if (std::strcmp(id, CLAP_EXT_GUI) == 0)
            return &guiHost;
#endif
        if (std::strcmp(id, CLAP_EXT_THREAD_CHECK) == 0)
            return &threads;
        if (std::strcmp(id, CLAP_EXT_LATENCY) == 0)
            return &latencyHost;
        if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
            return &paramsHost;
        if (std::strcmp(id, CLAP_EXT_STATE) == 0)
            return &stateHost;
        return nullptr;
    }
    bool portsValid(bool initialise = false)
    {
        auto *ports = static_cast<const clap_plugin_audio_ports_t *>(
            plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS));
        const auto invalid = [&]()
        {
            error = initialise ? "CLAP requires a matching mono/stereo main pair and at most one silent mono/stereo auxiliary input"
                               : "CLAP audio port topology changed; remove and reload this plugin";
            if (!initialise) audioTopologyInvalid = true;
            return false;
        };
        if (!ports || !ports->count || !ports->get) return invalid();
        const auto inputs = ports->count(plugin, true);
        clap_audio_port_info_t in{}, out{}, auxiliary{};
        if ((inputs != 1 && inputs != 2) || ports->count(plugin, false) != 1 ||
            !ports->get(plugin, 0, true, &in) || !ports->get(plugin, 0, false, &out) ||
            (in.channel_count != 1 && in.channel_count != 2) || in.channel_count != out.channel_count ||
            !(in.flags & CLAP_AUDIO_PORT_IS_MAIN) || !(out.flags & CLAP_AUDIO_PORT_IS_MAIN))
            return invalid();
        // CLAP permits null/empty port_type for unspecified audio. Channel count
        // bounds every supplied buffer, including the unconnected auxiliary input.
        const auto supportedPort = [](const clap_audio_port_info_t& info)
        {
            const auto expected = info.channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
            return info.id != CLAP_INVALID_ID && (info.channel_count == 1 || info.channel_count == 2)
                && (!info.port_type || !*info.port_type || std::strcmp(info.port_type, expected) == 0);
        };
        if (!supportedPort(in) || !supportedPort(out)) return invalid();
        if (inputs == 2 && (!ports->get(plugin, 1, true, &auxiliary) || !supportedPort(auxiliary)
            || (auxiliary.flags & CLAP_AUDIO_PORT_IS_MAIN) || auxiliary.id == in.id))
            return invalid();
        const auto shape = [](const clap_audio_port_info_t& info)
        { return PortShape{info.id, info.channel_count, info.flags, juce::String(info.port_type ? info.port_type : "")}; };
        const std::array<PortShape, 3> current{shape(in), shape(out), shape(auxiliary)};
        if (!initialise && (inputPorts != inputs || portShapes != current)) return invalid();
        if (initialise)
        {
            inputPorts = inputs;
            channels = (int)in.channel_count;
            auxiliaryChannels = inputs == 2 ? auxiliary.channel_count : 0;
            portShapes = current;
        }
        return true;
    }
    void collectEvents()
    {
        eventCount = 0;
        for (auto *p : parameters)
        {
            auto v = p->pending.exchange(-1.0f, std::memory_order_acq_rel);
            if (v < 0)
                continue;
            auto &e = events[eventCount++];
            e = {};
            e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, CLAP_EVENT_IS_LIVE};
            e.param_id = p->info.id;
            e.cookie = nullptr;
            e.note_id = -1;
            e.port_index = e.channel = e.key = -1;
            e.value = p->plain(v);
        }
    }
    void refreshValues()
    {
        // CLAP params.get_value is main-thread safe even while processing is active.
        jassert(mainThread());
        if (params)
            for (auto *p : parameters)
            {
                double v;
                if (params->get_value(plugin, p->info.id, &v) && std::isfinite(v))
                    p->value.store(p->normalise(v));
            }
    }
    bool refreshParameterInfo()
    {
        jassert(mainThread());
        if (!params || params->count(plugin) != parameterInfo.size()) return false;
        auto current = parameterInfo;
        constexpr uint32_t metadataFlags = CLAP_PARAM_IS_PERIODIC | CLAP_PARAM_IS_HIDDEN;
        for (uint32_t n = 0; n < current.size(); ++n)
        {
            auto& next = current[n];
            if (!params->get_info(plugin, n, &next)) return false;
            const auto& original = parameterInfo[n];
            // INFO permits names, modules, periodic and hidden flags only.
            // Never replace ranges/IDs/cookies/audio flags while processing.
            if (next.id != original.id || next.cookie != original.cookie
                || ((next.flags ^ original.flags) & ~metadataFlags)
                || next.min_value != original.min_value || next.max_value != original.max_value
                || next.default_value != original.default_value)
                return false;
        }
        for (auto* parameter : parameters)
            parameter->displayName = juce::String::fromUTF8(current[parameter->index].name, CLAP_NAME_SIZE);
        return true;
    }
};

juce::String ClapPlugin::Parameter::getText(float v, int maximum) const
{
    char text[256]{};
    auto &i = *owner.impl;
    if (mainThread() && i.params->value_to_text(i.plugin, info.id, plain(v), text, sizeof(text)))
        return juce::String::fromUTF8(text, 256).substring(0, maximum);
    return juce::String(plain(v), 3).substring(0, maximum);
}
float ClapPlugin::Parameter::getValueForText(const juce::String &text) const
{
    double v;
    auto &i = *owner.impl;
    if (mainThread() && i.params->text_to_value(i.plugin, info.id, text.toRawUTF8(), &v) && std::isfinite(v))
        return normalise(v);
    return getValue();
}

#if JUCE_WINDOWS
struct ClapPlugin::Editor final : juce::AudioProcessorEditor, private juce::ComponentListener
{
    Impl &i;
    HWND nativeParent = nullptr;
    juce::ComponentPeer *parentPeer = nullptr;
    std::vector<juce::Component *> ancestors;
    uint32_t physicalWidth = 600, physicalHeight = 400;
    double scale = 1.0;
    bool created = false, attached = false;
    bool accepting = false, changingSize = false, connectionLost = false, shuttingDown = false;
    bool attaching = false, servicing = false;
    explicit Editor(ClapPlugin &p) : AudioProcessorEditor(p), i(*p.impl)
    {
        i.setGuiOpen(false);
        i.guiClosed.store(0);
        created = i.gui->create(i.plugin, CLAP_WINDOW_API_WIN32, false);
        if (created)
        {
            i.editor = this;
            readSize();
        }
        setResizable(false, false);
        setSize((int)physicalWidth, (int)physicalHeight);
    }
    ~Editor() override
    {
        shuttingDown = true;
        i.setGuiOpen(false);
        i.editor = nullptr;
        for (auto *ancestor : ancestors)
            ancestor->removeComponentListener(this);
        if (created)
        {
            i.gui->hide(i.plugin);
            i.gui->destroy(i.plugin);
        }
        if (nativeParent)
            DestroyWindow(nativeParent);
        i.guiClosed.store(0);
    }
    void readSize()
    {
        uint32_t w = 0, h = 0;
        if (i.gui->get_size(i.plugin, &w, &h) && Impl::validGuiSize(w, h))
        {
            physicalWidth = w;
            physicalHeight = h;
        }
    }
    bool placeNativeParent()
    {
        if (!nativeParent || !parentPeer || getPeer() != parentPeer)
            return false;
        const auto origin = parentPeer->getComponent().getLocalPoint(this, juce::Point<int>{});
        // The host's JUCE content occupies integral logical pixels. Keep its
        // dedicated child HWND exact even when physical/scale is fractional.
        if (!SetWindowPos(nativeParent, nullptr, juce::roundToInt(origin.x * scale),
                            juce::roundToInt(origin.y * scale), (int)physicalWidth,
                            (int)physicalHeight, SWP_NOACTIVATE | SWP_NOZORDER))
            return false;
        // A native child does not inherit JUCE's viewport/content-holder clip.
        // Intersect every ancestor so scrolling cannot paint over the bars or
        // neighbouring cabinet controls, without resizing the plugin itself.
        auto visible = getLocalBounds();
        for (auto* ancestor = getParentComponent(); ancestor; ancestor = ancestor->getParentComponent())
            visible = visible.getIntersection(getLocalArea(ancestor, ancestor->getLocalBounds()));
        const auto clipped = visible.toFloat() * float(scale);
        const auto region = CreateRectRgn(juce::jlimit(0, int(physicalWidth), juce::roundToInt(clipped.getX())),
            juce::jlimit(0, int(physicalHeight), juce::roundToInt(clipped.getY())),
            juce::jlimit(0, int(physicalWidth), juce::roundToInt(clipped.getRight())),
            juce::jlimit(0, int(physicalHeight), juce::roundToInt(clipped.getBottom())));
        if (!region) return false;
        if (SetWindowRgn(nativeParent, region, TRUE)) return true; // Windows owns it.
        DeleteObject(region); return false;
    }
    bool applySize(uint32_t w, uint32_t h)
    {
        if (!Impl::validGuiSize(w, h) || changingSize || !nativeParent || !parentPeer)
            return false;
        const juce::ScopedValueSetter<bool> guard(changingSize, true);
        const auto previousWidth = physicalWidth, previousHeight = physicalHeight;
        physicalWidth = w;
        physicalHeight = h;
        setSize((int)std::ceil(w / scale), (int)std::ceil(h / scale));
        if (placeNativeParent())
            return true;
        physicalWidth = previousWidth;
        physicalHeight = previousHeight;
        setSize((int)std::ceil(physicalWidth / scale), (int)std::ceil(physicalHeight / scale));
        placeNativeParent();
        return false;
    }
    void updateScale()
    {
        if (!created || connectionLost || !parentPeer || getPeer() != parentPeer || changingSize)
            return;
        const auto current = parentPeer->getPlatformScaleFactor();
        if (!std::isfinite(current) || current <= 0 || current == scale)
            return;
        scale = current;
        // A plugin may ignore set_scale and query Win32 itself; get_size still
        // reports physical pixels in either case.
        if (i.gui->set_scale)
            i.gui->set_scale(i.plugin, scale);
        readSize();
        applySize(physicalWidth, physicalHeight);
    }
    void updateVisibility()
    {
        const bool open = created && attached && !connectionLost && !i.guiClosed.load() && isShowing()
                          && parentPeer && getPeer() == parentPeer;
        if (open != accepting)
        {
            accepting = open;
            i.setGuiOpen(open);
        }
        if (nativeParent)
            ShowWindow(nativeParent, open ? SW_SHOWNA : SW_HIDE);
    }
    void resized() override { placeNativeParent(); }
    void moved() override { placeNativeParent(); }
    void visibilityChanged() override { updateVisibility(); }
    void componentVisibilityChanged(juce::Component &) override { updateVisibility(); }
    void componentMovedOrResized(juce::Component &, bool, bool) override { placeNativeParent(); }
    void componentBeingDeleted(juce::Component &component) override
    {
        i.setGuiOpen(false);
        accepting = false;
        ancestors.erase(std::remove(ancestors.begin(), ancestors.end(), &component), ancestors.end());
    }
    void parentHierarchyChanged() override
    {
        if (shuttingDown || attaching)
            return;
        for (auto *ancestor : ancestors)
            ancestor->removeComponentListener(this);
        ancestors.clear();
        for (auto *ancestor = getParentComponent(); ancestor; ancestor = ancestor->getParentComponent())
        {
            ancestors.push_back(ancestor);
            ancestor->addComponentListener(this);
        }
        if (!created || attached || getPeer() == nullptr)
        {
            updateVisibility();
            return;
        }
        const juce::ScopedValueSetter<bool> guard(attaching, true);
        parentPeer = getPeer();
        const auto current = parentPeer->getPlatformScaleFactor();
        scale = std::isfinite(current) && current > 0 ? current : 1.0;
        if (i.gui->set_scale)
            i.gui->set_scale(i.plugin, scale);
        readSize();
        // Give CLAP a dedicated child HWND rather than the host's entire window.
        if (nativeParent)
            DestroyWindow(nativeParent);
        nativeParent = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                       0, 0, (int)physicalWidth, (int)physicalHeight,
                                       static_cast<HWND>(parentPeer->getNativeHandle()), nullptr,
                                       GetModuleHandleW(nullptr), nullptr);
        if (!nativeParent || !applySize(physicalWidth, physicalHeight))
        {
            i.error = "CLAP GUI could not create its parent window";
            return;
        }
        clap_window_t window{};
        window.api = CLAP_WINDOW_API_WIN32;
        window.win32 = nativeParent;
        attached = i.gui->set_parent(i.plugin, &window);
        updateVisibility();
        if (attached)
            attached = i.gui->show(i.plugin);
        updateVisibility();
        if (!attached)
            i.error = "CLAP GUI could not attach to its parent window";
    }
    void service()
    {
        // Native/plugin GUI calls can dispatch a nested message loop. Finish the
        // current operation before another timer touches editor resources.
        if (attaching || changingSize || servicing)
            return;
        const juce::ScopedValueSetter<bool> guard(servicing, true);
        const auto closed = i.guiClosed.exchange(0, std::memory_order_acq_rel);
        if (closed)
        {
            connectionLost = true;
            if ((closed & 2) && created)
            {
                i.gui->destroy(i.plugin);
                created = false;
            }
        }
        updateVisibility();
        updateScale();
        auto request = i.guiResize.load(std::memory_order_acquire);
        if (!(request & Impl::guiOpenBit) || !(request & Impl::guiDimensionsMask))
            return;
        const auto empty = request & ~Impl::guiDimensionsMask;
        if (!i.guiResize.compare_exchange_strong(request, empty, std::memory_order_acq_rel))
            return;
        const auto w = (uint32_t)((request >> 13) & 8191u);
        const auto h = (uint32_t)(request & 8191u);
        if (!accepting || !applySize(w, h))
        {
            // Off-thread acceptance acknowledges a request; CLAP requires a
            // main-thread set_size rollback when the host cannot fulfil it.
            if (created && i.gui->set_size)
                i.gui->set_size(i.plugin, physicalWidth, physicalHeight);
        }
    }
};

bool CLAP_ABI ClapPlugin::Impl::requestGuiResize(const clap_host_t *h, uint32_t w, uint32_t height)
{
    auto &s = self(h);
    if (!validGuiSize(w, height))
        return false;
    auto old = s.guiResize.load(std::memory_order_acquire);
    if (!(old & guiOpenBit) || s.guiClosed.load(std::memory_order_acquire))
        return false;
    if (audioInstance != &s && mainThread())
    {
        if (!s.editor || !s.editor->isShowing() || !s.editor->accepting)
            return false;
        // Do not allow an older queued request to overwrite a synchronous one.
        const auto empty = old & ~guiDimensionsMask;
        if (!s.guiResize.compare_exchange_strong(old, empty, std::memory_order_acq_rel))
            return false;
        return s.editor->applySize(w, height);
    }
    const auto requested = (old & ~guiDimensionsMask) | (uint64_t{w} << 13) | height;
    return s.guiResize.compare_exchange_strong(old, requested, std::memory_order_acq_rel);
}

void ClapPlugin::Impl::serviceGui()
{
    if (editor)
        editor->service();
}
#endif

ClapPlugin::ClapPlugin() : impl(std::make_unique<Impl>(*this)) {}
ClapPlugin::~ClapPlugin()
{
    jassert(mainThread());
    stopTimer();
    releaseResources();
    if (impl->plugin)
        impl->plugin->destroy(impl->plugin);
}
juce::Array<juce::PluginDescription> ClapPlugin::scan(const juce::File &file, juce::String *diagnostic,
                                                   juce::StringArray *nativeIds)
{
    juce::Array<juce::PluginDescription> found;
    if (diagnostic)
        diagnostic->clear();
    if (nativeIds)
        nativeIds->clear();
    if (!mainThread())
    {
        if (diagnostic)
            *diagnostic = "CLAP scanning requires the message thread";
        return found;
    }
    juce::String error;
    auto module = loadModule(file, error);
    if (!module)
    {
        if (diagnostic)
            *diagnostic = error;
        return found;
    }
    juce::StringArray skipped;
    const auto count = juce::jmin(65536u, module->factory->get_plugin_count(module->factory));
    for (uint32_t n = 0; n < count; ++n)
    {
        const auto *d = module->factory->get_plugin_descriptor(module->factory, n);
        const auto reason = descriptorRejection(d);
        if (reason.isEmpty())
        {
            found.add(describe(*d, file));
            if (nativeIds)
                nativeIds->add(juce::String::fromUTF8(d->id));
        }
        else
            skipped.add((d && d->name ? juce::String(d->name) : "Descriptor " + juce::String(n)) + ": " +
                        reason);
    }
    if (diagnostic && found.isEmpty())
        *diagnostic = count == 0 ? "CLAP factory contains no descriptors" : skipped.joinIntoString("; ");
    return found;
}
std::unique_ptr<ClapPlugin> ClapPlugin::create(const juce::PluginDescription &description,
                                             juce::String &error, const juce::String &nativeId)
{
    error.clear();
    if (!mainThread())
    {
        error = "CLAP creation requires the message thread";
        return {};
    }
    auto result = std::unique_ptr<ClapPlugin>(new ClapPlugin());
    auto &i = *result->impl;
    i.module = loadModule(juce::File(description.fileOrIdentifier), error);
    if (!i.module)
        return {};
    const clap_plugin_descriptor_t *selected = nullptr;
    for (uint32_t n = 0, count = juce::jmin(65536u, i.module->factory->get_plugin_count(i.module->factory));
         n < count; ++n)
    {
        auto *d = i.module->factory->get_plugin_descriptor(i.module->factory, n);
        // A supplied native ID is authoritative; names and hashes may change or collide.
        const bool matches = nativeId.isNotEmpty()
                                 ? d && descriptorIdRejection(d->id).isEmpty() &&
                                       std::strcmp(d->id, nativeId.toRawUTF8()) == 0
                                 : effect(d) &&
                                       juce::String::fromUTF8(d->id).hashCode() == description.uniqueId &&
                                       juce::String(d->name) == description.name;
        if (matches)
        {
            if (selected)
            {
                error = "Ambiguous CLAP descriptor identity";
                return {};
            }
            selected = d;
        }
    }
    if (!selected)
    {
        error = "CLAP descriptor no longer matches the saved identity";
        return {};
    }
    if (const auto reason = descriptorRejection(selected); reason.isNotEmpty())
    {
        error = "Unsupported CLAP descriptor: " + reason;
        return {};
    }
    i.description = describe(*selected, juce::File(description.fileOrIdentifier));
    i.nativeId = juce::String::fromUTF8(selected->id);
    i.plugin = i.module->factory->create_plugin(i.module->factory, &i.host, selected->id);
    if (!i.plugin)
    {
        error = "CLAP factory failed to create plugin";
        return {};
    }
    if (!i.plugin->init(i.plugin))
    {
        error = "CLAP plugin initialization failed";
        return {};
    }
    if (!i.portsValid(true))
    {
        error = i.error;
        return {};
    }
    // Reflect the declared mono/stereo detector port once, default disabled.
    // This exposes no alternate native port configuration or activation edit.
    if (i.channels == 2 && i.inputPorts == 2 && (i.auxiliaryChannels == 1 || i.auxiliaryChannels == 2))
    {
        i.addingDeclaredAuxiliary = true;
        const bool added = result->addBus(true);
        i.addingDeclaredAuxiliary = false;
        if (!added)
        {
            error = "Could not expose the declared CLAP auxiliary input";
            return {};
        }
    }
    // The default AudioPluginInstance owns one disabled input and output bus.
    const auto layout = i.channels == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
    auto mainLayout = result->getBusesLayout();
    mainLayout.inputBuses.getReference(0) = layout;
    mainLayout.outputBuses.getReference(0) = layout;
    if (!result->setBusesLayout(mainLayout))
    {
        error = "Could not establish CLAP channel layout";
        return {};
    }
    result->setRateAndBufferSizeDetails(44100, 512);
    if (result->getTotalNumInputChannels() != i.channels || result->getTotalNumOutputChannels() != i.channels)
    {
        error = "Could not establish CLAP channel layout";
        return {};
    }
    i.description.numInputChannels = i.description.numOutputChannels = i.channels;
    i.params = static_cast<const clap_plugin_params_t *>(i.plugin->get_extension(i.plugin, CLAP_EXT_PARAMS));
    i.state = static_cast<const clap_plugin_state_t *>(i.plugin->get_extension(i.plugin, CLAP_EXT_STATE));
    i.gui = static_cast<const clap_plugin_gui_t *>(i.plugin->get_extension(i.plugin, CLAP_EXT_GUI));
    i.latency =
        static_cast<const clap_plugin_latency_t *>(i.plugin->get_extension(i.plugin, CLAP_EXT_LATENCY));
    if (i.params)
    {
        auto count = i.params->count(i.plugin);
        if (count > 4096)
        {
            error = "CLAP exceeds the bounded 4096 parameter limit";
            return {};
        }
        i.parameterInfo.resize(count);
        for (uint32_t n = 0; n < count; ++n)
        {
            clap_param_info_t info{};
            const bool available = i.params->get_info(i.plugin, n, &info);
            if (!available) info.id = CLAP_INVALID_ID;
            i.parameterInfo[n] = info;
            if (!available || !std::isfinite(info.min_value) ||
                !std::isfinite(info.max_value) || info.max_value <= info.min_value
                || ((info.flags & CLAP_PARAM_IS_STEPPED) && std::ceil(info.min_value)>std::floor(info.max_value)))
                continue;
            double value = info.default_value;
            i.params->get_value(i.plugin, info.id, &value);
            if (!std::isfinite(value))
                value = info.min_value;
            auto p = std::make_unique<Parameter>(*result, info, value, n);
            i.parameters.push_back(p.get());
            result->addHostedParameter(std::move(p));
        }
        i.events.resize(i.parameters.size());
    }
    i.rescanFlags.store(0);
    result->startTimerHz(30);
    return result;
}
const juce::String ClapPlugin::getName() const
{
    return impl->description.name;
}
juce::String ClapPlugin::getNativeId() const
{
    return impl->nativeId;
}
void ClapPlugin::fillInPluginDescription(juce::PluginDescription &d) const
{
    d = impl->description;
}
bool ClapPlugin::isBusesLayoutSupported(const BusesLayout &l) const
{
    const auto& i = *impl;
    if (l.inputBuses.size() != getBusCount(true) || l.outputBuses.size() != 1
        || l.getMainInputChannelSet() != l.getMainOutputChannelSet()
        || (i.channels == 0 ? (l.getMainInputChannels() != 1 && l.getMainInputChannels() != 2)
                            : l.getMainInputChannels() != i.channels)) return false;
    if (l.inputBuses.size() == 2)
    {
        const auto auxiliary = i.auxiliaryChannels == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
        if (i.channels != 2 || i.inputPorts != 2 || (i.auxiliaryChannels != 1 && i.auxiliaryChannels != 2)
            || (!l.inputBuses[1].isDisabled() && l.inputBuses[1] != auxiliary)) return false;
    }
    else if (l.inputBuses.size() != 1) return false;
    // Host-side detector routing is prepared state, never a live bus mutation.
    return !i.active || l == getBusesLayout();
}
bool ClapPlugin::canAddBus(bool isInput) const
{
    const auto& i = *impl;
    return mainThread() && isInput && i.addingDeclaredAuxiliary && !i.active && !i.processing
        && i.channels == 2 && i.inputPorts == 2 && (i.auxiliaryChannels == 1 || i.auxiliaryChannels == 2)
        && getBusCount(true) == 1 && getBusCount(false) == 1;
}
bool ClapPlugin::canApplyBusCountChange(bool isInput, bool isAdding, BusProperties& properties)
{
    if (!isAdding || !canAddBus(isInput)) return false;
    properties.busName = "Sidechain";
    properties.defaultLayout = impl->auxiliaryChannels == 1 ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo();
    properties.isActivatedByDefault = false;
    return true;
}
void ClapPlugin::prepareToPlay(double sampleRate, int maximum)
{
    jassert(mainThread());
    auto &i = *impl;
    releaseResources();
    i.failed.store(false);
    if (i.audioTopologyInvalid || i.stateRestoreFailed)
    {
        i.failed.store(true);
        return;
    }
    if (!i.plugin || sampleRate <= 0 || maximum <= 0 || !i.portsValid()
        || !isBusesLayoutSupported(getBusesLayout()))
    {
        if (!i.audioTopologyInvalid) i.error = "Invalid CLAP activation layout or block size";
        i.failed.store(true);
        return;
    }
    if (i.parameterTopologyInvalid)
    {
        i.failed.store(true);
        return;
    }
    i.error.clear();
    i.maxFrames = maximum;
    i.externalAuxiliary = getBusCount(true) == 2 && !getChannelLayoutOfBus(true, 1).isDisabled();
    i.inputCopy.setSize(i.channels, maximum);
    if (i.auxiliaryChannels)
    {
        i.auxiliaryInput.setSize((int)i.auxiliaryChannels, maximum);
        i.auxiliaryInput.clear();
        for (uint32_t c = 0; c < i.auxiliaryChannels; ++c)
            i.auxiliaryPointers[c] = i.auxiliaryInput.getWritePointer((int)c);
    }
    if (!i.plugin->activate(i.plugin, sampleRate, 1, (uint32_t)maximum))
    {
        i.error = "CLAP activation failed";
        i.failed.store(true);
        return;
    }
    i.active = true;
    setLatencySamples(i.latency ? (int)juce::jmin(i.latency->get(i.plugin), (uint32_t)INT_MAX) : 0);
    // A latency.changed notification during activate is satisfied by this read.
    // Leaving it pending would repeatedly stop plugins that announce on activation.
    i.restartRequested.store(false);
}
void ClapPlugin::releaseResources()
{
    jassert(mainThread());
    auto &i = *impl;
    if (i.processing)
    {
        AudioScope scope(&i);
        i.plugin->stop_processing(i.plugin);
        i.processing = false;
    }
    if (i.active)
    {
        i.plugin->deactivate(i.plugin);
        i.active = false;
    }
}
void ClapPlugin::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &midi)
{
    midi.clear();
    auto &i = *impl;
    AudioScope scope(&i);
    if (!i.active || i.failed.load() || buffer.getNumChannels() < i.channels ||
        (i.externalAuxiliary && buffer.getNumChannels() < i.channels + int(i.auxiliaryChannels)) ||
        buffer.getNumSamples() > i.maxFrames)
    {
        buffer.clear();
        return;
    }
    if (buffer.getNumSamples() == 0)
        return;
    if (!i.processing)
    {
        i.processing = i.plugin->start_processing(i.plugin);
        if (!i.processing)
        {
            i.failed.store(true);
            buffer.clear();
            return;
        }
    }
    for (int c = 0; c < i.channels; ++c)
    {
        i.inputCopy.copyFrom(c, 0, buffer, c, 0, buffer.getNumSamples());
        i.inPointers[(size_t)c] = i.inputCopy.getWritePointer(c);
        i.outPointers[(size_t)c] = buffer.getWritePointer(c);
    }
    i.collectEvents();
    i.flushRequested.store(false);
    // Native ports remain active: their optional deactivation may be refused.
    // Copy the graph's detector before processing can overwrite output0/1.
    // Otherwise re-clear every sample, even after a provider wrote into input.
    if (i.externalAuxiliary)
        for (uint32_t c = 0; c < i.auxiliaryChannels; ++c)
            i.auxiliaryInput.copyFrom(int(c), 0, buffer, int(c) + i.channels, 0, buffer.getNumSamples());
    else if (i.auxiliaryChannels) i.auxiliaryInput.clear(0, buffer.getNumSamples());
    std::array<clap_audio_buffer_t, 2> inputs{{
        {i.inPointers.data(), nullptr, (uint32_t)i.channels, 0, 0},
        {i.auxiliaryPointers.data(), nullptr, i.auxiliaryChannels, 0,
         i.externalAuxiliary ? uint64_t{0} : (uint64_t{1} << i.auxiliaryChannels) - 1}}};
    clap_audio_buffer_t out{i.outPointers.data(), nullptr, (uint32_t)i.channels, 0, 0};
    clap_process_t process{-1,       (uint32_t)buffer.getNumSamples(), nullptr, inputs.data(), &out, i.inputPorts, 1, &i.input,
                           &i.output};
    if (i.plugin->process(i.plugin, &process) == CLAP_PROCESS_ERROR)
    {
        i.failed.store(true);
        buffer.clear();
    }
}
bool ClapPlugin::hasEditor() const
{
#if JUCE_WINDOWS
    if (impl->gui && impl->gui->is_api_supported(impl->plugin, CLAP_WINDOW_API_WIN32, false)) return true;
#endif
    return !impl->parameters.empty();
}
juce::AudioProcessorEditor *ClapPlugin::createEditor()
{
    jassert(mainThread());
#if JUCE_WINDOWS
    if (impl->gui && impl->gui->is_api_supported(impl->plugin, CLAP_WINDOW_API_WIN32, false))
    {
        auto e = std::make_unique<Editor>(*this);
        if (e->created)
            return e.release();
    }
#endif
    return impl->parameters.empty() ? nullptr : new juce::GenericAudioProcessorEditor(*this);
}
void ClapPlugin::getStateInformation(juce::MemoryBlock &data)
{
    jassert(mainThread());
    data.reset();
    auto &i = *impl;
    i.stateSaveError.clear();
    if (!i.state)
    {
        i.stateSaveError = "CLAP plugin does not provide state persistence";
        return;
    }
    if (!i.active && i.params)
    {
        i.collectEvents();
        i.params->flush(i.plugin, &i.input, &i.output);
    }
    struct StateOutput
    {
        juce::MemoryBlock bytes;
        bool failed = false;
    } temporary;
    clap_ostream_t stream{&temporary, [](const clap_ostream_t *s, const void *bytes, uint64_t size) -> int64_t
                          {
                              auto &output = *static_cast<StateOutput *>(s->ctx);
                              constexpr uint64_t limit = 8 * 1024 * 1024;
                              // A provider's save=true cannot undo a failed write.
                              // Keep the failure sticky until this operation ends.
                              if (output.failed || size > limit || size > limit - output.bytes.getSize()
                                  || (size && !bytes))
                              {
                                  output.failed = true;
                                  return -1;
                              }
                              if (!size) return 0;
                              try { output.bytes.append(bytes, (size_t)size); }
                              catch (...)
                              {
                                  output.failed = true;
                                  return -1; // Never unwind an allocation failure through the C callback.
                              }
                              return (int64_t)size;
                          }};
    if (i.state->save(i.plugin, &stream) && !temporary.failed)
        data.swapWith(temporary.bytes);
    else
        i.stateSaveError = "CLAP state save failed";
}
void ClapPlugin::setStateInformation(const void *data, int size)
{
    jassert(mainThread());
    auto &i = *impl;
    i.stateSaveError.clear(); // A previous save outcome is not a load outcome.
    if (size > 8 * 1024 * 1024)
    {
        i.error = "CLAP state exceeds the 8 MiB limit";
        return;
    }
    if (i.audioTopologyInvalid)
        return; // A changed topology needs a new instance, never automatic repair.
    if (!i.state || size < 0 || (size > 0 && data == nullptr) || i.active)
    {
        i.error = "CLAP state load requires a stopped, inactive plugin with state support";
        return;
    }
    juce::MemoryInputStream input(data, (size_t)size, false);
    clap_istream_t stream{&input, [](const clap_istream_t *s, void *out, uint64_t length) -> int64_t
                          {
                              return static_cast<juce::MemoryInputStream *>(s->ctx)->read(
                                  out, (int)juce::jmin(length, (uint64_t)INT_MAX));
                          }};
    const bool loaded = i.state->load(i.plugin, &stream);
    i.stateRestoreFailed = !loaded;
    if (!loaded)
    {
        i.error = "CLAP state load failed";
        i.failed.store(true); // A rejected load may already have changed plugin state.
    }
    else
    {
        for (auto *p : i.parameters)
            p->pending.store(-1.0f);
        i.error.clear();
    }
    // Even a failed provider load may mutate its ports. Never repair a saved
    // layout by automatically selecting a new configuration.
    if (!i.portsValid())
    {
        i.audioTopologyInvalid = true;
        i.failed.store(true);
    }
    i.refreshValues();
}
bool ClapPlugin::consumeRestartRequest() noexcept
{
    const bool latency = impl->restartRequested.exchange(false);
    const bool plugin = impl->pluginRestartRequested.exchange(false);
    return latency || plugin;
}
void ClapPlugin::observeParameterChanges(std::atomic<uint64_t>* counter) noexcept
{
    jassert(mainThread());
    parameterChanges = counter;
}
void ClapPlugin::notePluginParameterChange() noexcept
{
    // Output events may run on audio. JUCE listener dispatch takes a lock;
    // notify this fixed-lifetime graph observer directly instead.
    if (parameterChanges) parameterChanges->fetch_add(1, std::memory_order_acq_rel);
}
bool ClapPlugin::activationFailed() const noexcept
{
    return impl->failed.load();
}
bool ClapPlugin::restartPending() const noexcept
{
    return impl->restartRequested.load() || impl->pluginRestartRequested.load();
}
juce::String ClapPlugin::getStateSaveError() const
{
    jassert(mainThread());
    return impl->stateSaveError;
}
juce::String ClapPlugin::getLastError() const
{
    jassert(mainThread());
    if (impl->failed.load() && impl->error.isEmpty()) return "CLAP audio processing failed";
    return impl->error.isNotEmpty() ? impl->error : impl->stateSaveError;
}
void ClapPlugin::timerCallback()
{
    auto &i = *impl;
    if (i.callbackRequested.exchange(false))
        i.plugin->on_main_thread(i.plugin);
#if JUCE_WINDOWS
    i.serviceGui();
#endif
    const auto flags = i.rescanFlags.exchange(0);
    // ALL invalidates topology. INFO only changes noncritical metadata, but
    // still verify the immutable contract in case a provider mislabels it.
    if ((flags & CLAP_PARAM_RESCAN_ALL)
        || ((flags & CLAP_PARAM_RESCAN_INFO) && !i.refreshParameterInfo()))
    {
        i.parameterTopologyInvalid = true;
        i.failed.store(true);
        i.error = "CLAP parameter topology changed; remove and reload this plugin";
    }
    else if (flags & (CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_TEXT))
        updateHostDisplay(juce::AudioProcessorListener::ChangeDetails{}.withParameterInfoChanged(true));
    if (flags & CLAP_PARAM_RESCAN_VALUES)
        i.refreshValues();
    if (!i.active && i.params)
    {
        i.collectEvents();
        if (i.eventCount || i.flushRequested.exchange(false))
            i.params->flush(i.plugin, &i.input, &i.output);
    }
}
} // namespace aura
