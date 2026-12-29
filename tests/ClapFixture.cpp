// Deterministic CLAP test fixture. Exercises adapter contracts, not physical audio.
#include <atomic>
#include <clap/clap.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/audio-ports-activation.h>
#include <clap/ext/latency.h>
#include <clap/ext/params.h>
#include <clap/ext/state.h>
#include <clap/ext/thread-check.h>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace
{
std::atomic<bool> stateFailure{false}, restartOnSave{false};
std::atomic<int> identityMode{0};
std::atomic<int> emptyStateMode{0}; // 1: valid empty state; 2: load rejection.
// Deliberately broken save providers ignore a host write error and return true.
std::atomic<int> stateWriteMode{0}; // 1: one oversized write; 2: cumulative overflow; 3: exact limit; 4: null no-op; 5: null nonzero.
std::atomic<int64_t> stateWriteFailureResult{0}, stateWriteRetryResult{0};
const unsigned char stateLimitBytes[8 * 1024 * 1024]{};
std::atomic<int> portMode{0}; // Fixture-only valid unspecified and invalid layouts.
// 1: stereo auxiliary; 2: mono auxiliary; 3: compat-only activation.
// 4: missing activation; 5: refusal; 6: extra input; 7: extra output;
// 8: auxiliary main flag; 9: surround; 10: invalid ID; 11: duplicate ID;
// 12: oversized auxiliary; 13: malformed activation callbacks.
// 14: external stereo detector; 15: external mono detector (also permits disabled silence).
// Restore mutations: 1 ID, 2 channel count, 3 port count, 4 flags, 5 type,
// 6 subsequent activation refusal, 7 provider load failure after gain mutation.
std::atomic<int> auxiliaryMode{0}, auxiliaryRestoreMutation{0};
std::atomic<int> auxiliaryCalls{0}, auxiliaryZeroProcesses{0}, auxiliaryInvalidCalls{0}, auxiliarySignalProcesses{0};
std::atomic<int> nativeEditMode{0};
std::atomic<double> nativeEditValue{0.5};
std::atomic<bool> readOnlyParameterMode{false};
std::atomic<bool> opaqueFixtureMode{false};
struct ParameterRange
{
    // 0 preserves the legacy fixture; 1 is stepped; 2 is continuous.
    int mode = 0;
    double minimum = 0, maximum = 2, defaultValue = 0.5;
    bool longLabels = false;
};
// Main-thread test control only. Each subsequently created stereo instance
// snapshots this record; audio and existing instances never read it again.
ParameterRange nextStereoParameterRange;
const char longParameterPrefix[] =
    "Long native choice label: This complete label must survive the generic choice menu, "
    "including its final numeric selection after the first one hundred and twenty-eight characters: ";
struct Fixture;
Fixture* lastFixture = nullptr; // Main-thread fixture-only command target.
const char *features[]{CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const clap_plugin_descriptor_t descriptors[]{
    {CLAP_VERSION, "org.aura.fixture.stereo", "AURA Fixture Stereo", "AURA", "", "", "", "1.0",
     "Deterministic stereo gain fixture", features},
    {CLAP_VERSION, "org.aura.fixture.mono", "AURA Fixture Mono", "AURA", "", "", "", "1.0",
     "Deterministic mono gain fixture", features},
    {CLAP_VERSION, "org.aura.fixture.Aa", "AURA ID Collision", "AURA", "", "", "", "1.0", "Collision A", features},
    {CLAP_VERSION, "org.aura.fixture.BB", "AURA ID Collision", "AURA", "", "", "", "1.0", "Collision B", features}};
struct Fixture
{
    clap_plugin_t plugin{};
    const clap_host_t *host;
    const clap_host_thread_check_t *threads = nullptr;
    const ParameterRange parameterRange;
    std::atomic<double> gain{parameterRange.defaultValue};
    std::atomic<double> lastParameterEvent{std::numeric_limits<double>::quiet_NaN()};
    std::atomic<uint64_t> parameterEvents{0};
    const bool opaqueMode = opaqueFixtureMode.load();
    std::atomic<double> opaqueGain{opaqueMode ? 2.0 : 1.0};
    uint32_t channels, maxFrames = 0;
    bool active = false, processing = false;
    int parameterInfoMutation = 0; // Main-thread-only fixture metadata.
    std::atomic<int> pendingParameterInfo{-1};
    std::atomic<uint32_t> pendingParameterFlags{0};
    const int auxiliary = auxiliaryMode.load();
    int restoredPortMutation = 0;
    bool auxiliaryActive = true;
    uint32_t auxiliaryChannelCount() const
    {
        if (auxiliary == 12) return 3;
        const auto count = auxiliary == 2 || auxiliary == 15 ? 1u : 2u;
        return restoredPortMutation == 2 ? (count == 2 ? 1u : 2u) : count;
    }
    static Fixture &self(const clap_plugin_t *p)
    {
        return *static_cast<Fixture *>(p->plugin_data);
    }
    bool main() const
    {
        return threads && threads->is_main_thread(host);
    }
    bool audio() const
    {
        return threads && threads->is_audio_thread(host);
    }
    bool customParameterValue(double value, double& result) const
    {
        if (!std::isfinite(value) || value < parameterRange.minimum || value > parameterRange.maximum)
            return false;
        result = parameterRange.mode == 1 ? std::trunc(value) : value;
        return result >= parameterRange.minimum && result <= parameterRange.maximum;
    }
    static void events(Fixture &f, const clap_input_events_t *input)
    {
        if (!input)
            return;
        for (uint32_t n = 0; n < input->size(input); ++n)
        {
            auto *header = input->get(input, n);
            if (header && header->space_id == CLAP_CORE_EVENT_SPACE_ID &&
                header->type == CLAP_EVENT_PARAM_VALUE && header->size >= sizeof(clap_event_param_value_t))
            {
                auto *e = reinterpret_cast<const clap_event_param_value_t *>(header);
                if (e->param_id == 1 && std::isfinite(e->value))
                {
                    // Records the real flush/process event, before the fixture's
                    // own stepped conversion, never a host parameter cache.
                    f.lastParameterEvent.store(e->value);
                    f.parameterEvents.fetch_add(1);
                    double value = e->value;
                    if (!f.parameterRange.mode || f.customParameterValue(e->value, value))
                        f.gain.store(value);
                }
            }
        }
    }
    explicit Fixture(const clap_host_t *h, int index)
        : host(h), parameterRange(index == 0 ? nextStereoParameterRange : ParameterRange{}),
          channels(index == 0 ? 2u : 1u)
    {
        lastFixture = this;
        plugin = {&descriptors[index],
                  this,
                  [](const clap_plugin_t *p) -> bool
                  {
                      auto &f = self(p);
                      f.threads = static_cast<const clap_host_thread_check_t *>(
                          f.host->get_extension(f.host, CLAP_EXT_THREAD_CHECK));
                      return f.main();
                  },
                  [](const clap_plugin_t *p)
                  { if (lastFixture == &self(p)) lastFixture = nullptr; delete &self(p); },
                  [](const clap_plugin_t *p, double rate, uint32_t min, uint32_t max) -> bool
                  {
                      auto &f = self(p);
                      if (!f.main() || f.active || rate <= 0 || min == 0 || max < min)
                          return false;
                      f.active = true;
                      f.maxFrames = max;
                      return true;
                  },
                  [](const clap_plugin_t *p)
                  {
                      auto &f = self(p);
                      f.active = false;
                  },
                  [](const clap_plugin_t *p) -> bool
                  {
                      auto &f = self(p);
                      if (!f.audio() || !f.active || f.processing)
                          return false;
                      f.processing = true;
                      return true;
                  },
                  [](const clap_plugin_t *p) { self(p).processing = false; },
                  [](const clap_plugin_t *) {},
                  [](const clap_plugin_t *p, const clap_process_t *process) -> clap_process_status
                  {
                      auto &f = self(p);
                      if (!f.audio() || !f.active || !f.processing || process->frames_count > f.maxFrames ||
                          process->audio_inputs_count != (f.auxiliary ? 2u : 1u) || process->audio_outputs_count != 1 ||
                          process->audio_inputs[0].channel_count != f.channels ||
                          process->audio_outputs[0].channel_count != f.channels)
                          return CLAP_PROCESS_ERROR;
                      if (f.auxiliary)
                      {
                          const auto& aux = process->audio_inputs[1];
                          const auto auxChannels = f.auxiliaryChannelCount();
                          const bool external = f.auxiliary == 14 || (f.auxiliary == 15 && aux.constant_mask == 0);
                          if (aux.channel_count != auxChannels || !aux.data32 || aux.data64
                              || aux.constant_mask != (external ? 0 : (uint64_t{1} << auxChannels) - 1))
                              return CLAP_PROCESS_ERROR;
                          for (uint32_t c = 0; c < auxChannels; ++c)
                          {
                              if (!aux.data32[c]) return CLAP_PROCESS_ERROR;
                              for (uint32_t n = 0; n < process->frames_count; ++n)
                              {
                                  const auto left = .125f + float(n % 4) * .0625f;
                                  const auto right = -.25f - float(n % 3) * .03125f;
                                  const auto expected = f.auxiliary == 15 ? float((double(left) + double(right)) * .5)
                                      : c == 0 ? left : right;
                                  if (aux.data32[c][n] != (external ? expected : 0.0f)) return CLAP_PROCESS_ERROR;
                              }
                          }
                          if (external) auxiliarySignalProcesses.fetch_add(1);
                          else auxiliaryZeroProcesses.fetch_add(1);
                      }
                      events(f, process->in_events);
                      const int edit = nativeEditMode.exchange(0);
                      if (edit)
                      {
                          double value = nativeEditValue.load();
                          if (edit == 1)
                          {
                              if (f.parameterRange.mode && !f.customParameterValue(value, value))
                                  return CLAP_PROCESS_ERROR;
                              f.gain.store(value);
                          }
                          clap_event_param_value_t event{};
                          event.header = {sizeof(event), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, CLAP_EVENT_IS_LIVE};
                          event.param_id = edit == 3 ? 999u : 1u;
                          event.note_id = -1; event.port_index = event.channel = event.key = -1;
                          event.value = value;
                          if (!process->out_events->try_push(process->out_events, &event.header) && edit == 1)
                              return CLAP_PROCESS_ERROR;
                      }
                      auto gain = (float)f.gain.load();
                      // Reserved fixture-only fault injection for deterministic host failure tests.
                      if (!f.parameterRange.mode && gain > 1.9f)
                          return CLAP_PROCESS_ERROR;
                      for (uint32_t c = 0; c < f.channels; ++c)
                          for (uint32_t n = 0; n < process->frames_count; ++n)
                          {
                              auto value = process->audio_inputs[0].data32[c][n] * gain;
                              if (f.auxiliary == 15) value *= 1.0f + process->audio_inputs[1].data32[0][n];
                              process->audio_outputs[0].data32[c][n] = f.opaqueMode
                                  ? value * float(f.opaqueGain.load()) : value;
                          }
                      return CLAP_PROCESS_CONTINUE;
                  },
                  extension,
                  [](const clap_plugin_t *p)
                  {
                      auto& f = self(p);
                      if (!f.main()) return;
                      const int mode = f.pendingParameterInfo.exchange(-1);
                      if (mode >= 0) f.rescanParameterInfo(mode, f.pendingParameterFlags.exchange(0));
                  }};
    }
    void rescanParameterInfo(int mode, uint32_t flags)
    {
        if (!main()) return;
        parameterInfoMutation = mode;
        const auto* params = static_cast<const clap_host_params_t*>(host->get_extension(host, CLAP_EXT_PARAMS));
        if (params) params->rescan(host, flags);
    }
    static const void *CLAP_ABI extension(const clap_plugin_t *plugin, const char *id)
    {
        static const clap_plugin_audio_ports_t ports{
            [](const clap_plugin_t *p, bool input) -> uint32_t
            {
                const auto& f = self(p);
                if (input && (f.auxiliary == 6 || f.restoredPortMutation == 3)) return 3;
                if (!input && f.auxiliary == 7) return 2;
                return input && (f.auxiliary || portMode == 5) ? 2u : 1u;
            },
            [](const clap_plugin_t *p, uint32_t index, bool input, clap_audio_port_info_t *info) -> bool
            {
                const auto& f = self(p);
                if (input && index == 1 && f.auxiliary)
                {
                    *info = {};
                    info->id = f.auxiliary == 10 ? CLAP_INVALID_ID : f.auxiliary == 11 ? 0u : 1u;
                    if (f.restoredPortMutation == 1) info->id = 2;
                    std::strcpy(info->name, "Auxiliary");
                    info->flags = f.auxiliary == 8 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
                    if (f.restoredPortMutation == 4) info->flags |= CLAP_AUDIO_PORT_PREFERS_64BITS;
                    info->channel_count = f.auxiliaryChannelCount();
                    info->port_type = info->channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
                    if (f.auxiliary == 9 || f.restoredPortMutation == 5) info->port_type = "surround";
                    info->in_place_pair = CLAP_INVALID_ID;
                    return true;
                }
                if (index != 0)
                    return false;
                *info = {};
                info->id = 0;
                std::strcpy(info->name, "Main");
                info->flags = CLAP_AUDIO_PORT_IS_MAIN;
                info->channel_count = self(p).channels;
                info->port_type = info->channel_count == 1 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
                const int mode = portMode.load();
                if (mode == 1 || (mode == 8 && input)) info->port_type = nullptr;
                if (mode == 2) info->port_type = "";
                if (mode == 3) info->port_type = "surround";
                if (mode == 4) info->flags &= ~CLAP_AUDIO_PORT_IS_MAIN;
                if (mode == 6 && !input) info->channel_count = info->channel_count == 2 ? 1u : 2u;
                if (mode == 7) info->port_type = info->channel_count == 2 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
                info->in_place_pair = CLAP_INVALID_ID;
                return true;
            }};
        static const clap_plugin_params_t params{
            [](const clap_plugin_t *p) -> uint32_t { return self(p).parameterInfoMutation == 5 ? 2u : 1u; },
            [](const clap_plugin_t *p, uint32_t index, clap_param_info_t *info) -> bool
            {
                const auto& fixture = self(p);
                const int mode = fixture.parameterInfoMutation;
                if (mode == 8 || (index && !(mode == 5 && index == 1)))
                    return false;
                *info = {};
                info->id = mode == 4 ? 999u : index + 1;
                info->flags = readOnlyParameterMode.load() ? CLAP_PARAM_IS_READONLY : CLAP_PARAM_IS_AUTOMATABLE;
                if (mode == 1) info->flags |= CLAP_PARAM_IS_PERIODIC | CLAP_PARAM_IS_HIDDEN;
                if (mode == 3 || fixture.parameterRange.mode == 1) info->flags |= CLAP_PARAM_IS_STEPPED;
                std::strcpy(info->name, mode == 1 ? "Renamed Gain" : "Gain");
                if (mode == 1) std::strcpy(info->module, "Metadata");
                if (mode == 6) info->cookie = reinterpret_cast<void*>(uintptr_t{1});
                const auto& range = fixture.parameterRange;
                info->min_value = range.minimum;
                info->max_value = mode == 2 ? (range.mode ? range.maximum + 1 : 4) : range.maximum;
                info->default_value = mode == 7
                    ? (range.mode ? (range.defaultValue == range.minimum ? range.maximum : range.minimum) : 1)
                    : range.defaultValue;
                return true;
            },
            [](const clap_plugin_t *p, clap_id id, double *value) -> bool
            {
                if (id != 1)
                    return false;
                *value = self(p).gain.load();
                return true;
            },
            [](const clap_plugin_t *p, clap_id id, double v, char *buffer, uint32_t size) -> bool
            {
                if (id != 1)
                    return false;
                const auto& fixture = self(p);
                if (fixture.parameterRange.mode && !fixture.customParameterValue(v, v)) return false;
                if (fixture.parameterRange.longLabels)
                    std::snprintf(buffer, size, "%s%.0f", longParameterPrefix, v);
                else
                    std::snprintf(buffer, size, fixture.parameterRange.mode == 1 ? "%.0f" : "%.3f", v);
                return true;
            },
            [](const clap_plugin_t *p, clap_id id, const char *text, double *value) -> bool
            {
                if (id != 1)
                    return false;
                const auto& fixture = self(p);
                if (fixture.parameterRange.longLabels)
                {
                    const auto length = std::strlen(longParameterPrefix);
                    if (std::strncmp(text, longParameterPrefix, length) != 0) return false;
                    text += length;
                }
                char *end;
                *value = std::strtod(text, &end);
                if (end == text || !std::isfinite(*value)) return false;
                if (!fixture.parameterRange.mode) return true;
                while (std::isspace(static_cast<unsigned char>(*end))) ++end;
                return !*end && fixture.customParameterValue(*value, *value);
            },
            [](const clap_plugin_t *p, const clap_input_events_t *input, const clap_output_events_t *)
            { events(self(p), input); }};
        static const clap_plugin_state_t state{
            [](const clap_plugin_t *p, const clap_ostream_t *stream) -> bool
            {
                auto& fixture = self(p);
                if (!fixture.main() || stateFailure.load()) return false;
                if (restartOnSave.load()) fixture.host->request_restart(fixture.host);
                if (emptyStateMode.load()) return fixture.gain.load() == 0.25;
                auto v = self(p).gain.load();
                const int writeMode = stateWriteMode.load();
                if (writeMode == 1 || writeMode == 2 || writeMode == 5)
                {
                    if (writeMode == 1 || writeMode == 5)
                    {
                        if (stream->write(stream, &v, sizeof(v)) != sizeof(v)) return false;
                        stateWriteFailureResult.store(writeMode == 1
                            ? stream->write(stream, &v, sizeof(stateLimitBytes) + uint64_t{1})
                            : stream->write(stream, nullptr, 1));
                    }
                    else
                    {
                        if (stream->write(stream, stateLimitBytes, sizeof(stateLimitBytes)) != sizeof(stateLimitBytes)) return false;
                        stateWriteFailureResult.store(stream->write(stream, &v, 1));
                    }
                    stateWriteRetryResult.store(stream->write(stream, &v, sizeof(v)));
                    return true; // Intentionally violates correct save success reporting.
                }
                if (writeMode == 3)
                    return stream->write(stream, stateLimitBytes, sizeof(stateLimitBytes)) == sizeof(stateLimitBytes);
                if (writeMode == 4 && stream->write(stream, nullptr, 0) != 0) return false;
                const double opaqueState[]{v, fixture.opaqueGain.load()};
                const auto *data = fixture.opaqueMode ? reinterpret_cast<const char *>(opaqueState)
                                                     : reinterpret_cast<const char *>(&v);
                uint64_t left = fixture.opaqueMode ? sizeof(opaqueState) : sizeof(v);
                while (left)
                {
                    auto n = stream->write(stream, data, left);
                    if (n <= 0 || (uint64_t)n > left)
                        return false;
                    data += n;
                    left -= (uint64_t)n;
                }
                return true;
            },
            [](const clap_plugin_t *p, const clap_istream_t *stream) -> bool
            {
                if (emptyStateMode.load())
                {
                    char byte = 0;
                    if (emptyStateMode.load() == 2 || stream->read(stream, &byte, 1) != 0) return false;
                    double value = 0.25;
                    if (self(p).parameterRange.mode && !self(p).customParameterValue(value, value)) return false;
                    self(p).gain.store(value);
                    return true;
                }
                double v;
                auto *data = reinterpret_cast<char *>(&v);
                uint64_t left = sizeof(v);
                while (left)
                {
                    auto n = stream->read(stream, data, left);
                    if (n <= 0 || (uint64_t)n > left)
                        return false;
                    data += n;
                    left -= (uint64_t)n;
                }
                if (self(p).parameterRange.mode)
                {
                    if (!self(p).customParameterValue(v, v)) return false;
                }
                else if (!std::isfinite(v) || v < 0 || v > 2) return false;
                double opaque = 1;
                if (self(p).opaqueMode)
                {
                    auto* next = reinterpret_cast<char*>(&opaque); uint64_t remaining = sizeof(opaque);
                    while (remaining)
                    {
                        const auto n = stream->read(stream, next, remaining);
                        if (n <= 0 || uint64_t(n) > remaining) return false;
                        next += n; remaining -= uint64_t(n);
                    }
                    if (!std::isfinite(opaque) || opaque < 0 || opaque > 2) return false;
                }
                self(p).gain.store(v);
                self(p).opaqueGain.store(opaque);
                if (self(p).auxiliary)
                {
                    // Port activation is host-owned and not persisted by state.
                    // AURA must still supply complete silence when the port is active.
                    self(p).auxiliaryActive = true;
                    self(p).restoredPortMutation = auxiliaryRestoreMutation.load();
                    if (self(p).restoredPortMutation == 7) return false;
                }
                return true;
            }};
        static const clap_plugin_audio_ports_activation_t activation{
            [](const clap_plugin_t *) -> bool { return false; },
            [](const clap_plugin_t *p, bool input, uint32_t index, bool enabled, uint32_t sampleSize) -> bool
            {
                auto& f = self(p);
                auxiliaryCalls.fetch_add(1);
                if (!f.main() || f.active || !input || index != 1 || enabled || sampleSize != 32)
                {
                    auxiliaryInvalidCalls.fetch_add(1);
                    return false;
                }
                if (f.auxiliary == 5 || f.restoredPortMutation == 6) return false;
                f.auxiliaryActive = false;
                return true;
            }};
        static const clap_plugin_audio_ports_activation_t malformedActivation{nullptr, nullptr};
        static const clap_plugin_latency_t latency{[](const clap_plugin_t *) -> uint32_t { return 0; }};
        if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
            return &ports;
        const auto auxMode = self(plugin).auxiliary;
        if (auxMode && auxMode != 4
            && ((auxMode != 3 && std::strcmp(id, CLAP_EXT_AUDIO_PORTS_ACTIVATION) == 0)
                || std::strcmp(id, CLAP_EXT_AUDIO_PORTS_ACTIVATION_COMPAT) == 0))
            return auxMode == 13 ? &malformedActivation : &activation;
        if (std::strcmp(id, CLAP_EXT_PARAMS) == 0)
            return &params;
        if (std::strcmp(id, CLAP_EXT_STATE) == 0)
            return &state;
        if (std::strcmp(id, CLAP_EXT_LATENCY) == 0)
            return &latency;
        return nullptr;
    }
};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return identityMode == 1 ? 3 : identityMode == 2 ? 4 : 2; },
    [](const clap_plugin_factory_t *, uint32_t i) -> const clap_plugin_descriptor_t *
    { if (identityMode == 1 && i == 2) return &descriptors[0]; return i < (identityMode == 2 ? 4u : 2u) ? &descriptors[i] : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
        for (int i = 0; i < (identityMode == 2 ? 4 : 2); ++i)
            if (std::strcmp(id, descriptors[i].id) == 0)
                return &(new Fixture(host, i))->plugin;
        return nullptr;
    }};
} // namespace
extern "C" CLAP_EXPORT void AuraClapStateMode(int failure, int restart)
{ stateFailure.store(failure != 0); restartOnSave.store(restart != 0); }
extern "C" CLAP_EXPORT void AuraClapIdentityMode(int mode) { identityMode.store(mode); }
extern "C" CLAP_EXPORT void AuraClapEmptyStateMode(int mode) { emptyStateMode.store(mode); }
extern "C" CLAP_EXPORT void AuraClapStateWriteMode(int mode)
{ stateWriteMode.store(mode); stateWriteFailureResult.store(0); stateWriteRetryResult.store(0); }
extern "C" CLAP_EXPORT int64_t AuraClapStateWriteResult(int retry)
{ return retry ? stateWriteRetryResult.load() : stateWriteFailureResult.load(); }
extern "C" CLAP_EXPORT void AuraClapPortMode(int mode) { portMode.store(mode); }
extern "C" CLAP_EXPORT void AuraClapAuxiliaryMode(int mode, int restoreMutation)
{
    auxiliaryMode.store(mode);
    auxiliaryRestoreMutation.store(restoreMutation);
    auxiliaryCalls.store(0);
    auxiliaryZeroProcesses.store(0);
    auxiliaryInvalidCalls.store(0);
    auxiliarySignalProcesses.store(0);
}
extern "C" CLAP_EXPORT int AuraClapAuxiliaryStat(int stat)
{ return stat == 0 ? auxiliaryCalls.load() : stat == 1 ? auxiliaryZeroProcesses.load()
    : stat == 3 ? auxiliarySignalProcesses.load() : auxiliaryInvalidCalls.load(); }
extern "C" CLAP_EXPORT void AuraClapReadOnlyParameter(int enabled) { readOnlyParameterMode.store(enabled != 0); }
// Main-thread-only configuration for FUTURE stereo instances. Mode 0 restores
// the exact legacy 0..2/default .5 fixture; arguments are ignored in that mode.
// Mode 1 requires a nonempty integer domain/default and uses CLAP truncation; mode 2 provides a
// continuous control with the requested range (e.g. 0..1 for the off control).
// Invalid requests leave the previous configuration unchanged.
extern "C" CLAP_EXPORT bool AuraClapParameterRangeMode(int mode, double minimum, double maximum, double defaultValue)
{
    if (mode == 0) { nextStereoParameterRange = {}; return true; }
    if ((mode != 1 && mode != 2) || !std::isfinite(minimum) || !std::isfinite(maximum)
        || !std::isfinite(defaultValue) || minimum >= maximum || (mode == 2 && !std::isfinite(maximum - minimum))
        || defaultValue < minimum || defaultValue > maximum
        || (mode == 1 && (std::ceil(minimum) > std::floor(maximum)
                         || std::trunc(defaultValue) != defaultValue))) return false;
    nextStereoParameterRange = {mode, minimum, maximum, defaultValue};
    return true;
}
extern "C" CLAP_EXPORT void AuraClapLongParameterTextMode(int enabled)
{ nextStereoParameterRange.longLabels = enabled != 0; }
extern "C" CLAP_EXPORT double AuraClapLastParameterEventValue()
{ return lastFixture ? lastFixture->lastParameterEvent.load() : std::numeric_limits<double>::quiet_NaN(); }
extern "C" CLAP_EXPORT uint64_t AuraClapParameterEventCount()
{ return lastFixture ? lastFixture->parameterEvents.load() : 0; }
// Opt-in only: all existing instances retain their original eight-byte state.
extern "C" CLAP_EXPORT void AuraClapOpaqueStateMode(int enabled) { opaqueFixtureMode.store(enabled != 0); }
extern "C" CLAP_EXPORT int AuraClapOpaqueStateEdit(double value, int notify)
{
    if (!lastFixture || !lastFixture->main() || !lastFixture->opaqueMode
        || !std::isfinite(value) || value < 0 || value > 2) return -1;
    lastFixture->opaqueGain.store(value);
    const auto* state = static_cast<const clap_host_state_t*>(lastFixture->host->get_extension(lastFixture->host, CLAP_EXT_STATE));
    if (notify && state && state->mark_dirty) state->mark_dirty(lastFixture->host);
    return state && state->mark_dirty ? 1 : 0;
}
// mode: 1 valid INFO metadata; 2 range; 3 critical flag; 4 ID; 5 count;
// 6 cookie; 7 default; 8 get_info rejection. Deferred requests use on_main_thread.
extern "C" CLAP_EXPORT void AuraClapParameterRescan(int mode, uint32_t flags, int deferred)
{
    if (!lastFixture || !lastFixture->main()) return;
    if (deferred)
    {
        lastFixture->pendingParameterFlags.store(flags);
        lastFixture->pendingParameterInfo.store(mode);
        lastFixture->host->request_callback(lastFixture->host);
    }
    else lastFixture->rescanParameterInfo(mode, flags);
}
extern "C" CLAP_EXPORT void AuraClapNativeEdit(int mode, double value)
{
    nativeEditValue.store(value);
    if (mode == 2 && lastFixture && lastFixture->main())
    {
        if (lastFixture->parameterRange.mode && !lastFixture->customParameterValue(value, value)) return;
        lastFixture->gain.store(value);
        const auto* params = static_cast<const clap_host_params_t*>(
            lastFixture->host->get_extension(lastFixture->host, CLAP_EXT_PARAMS));
        params->rescan(lastFixture->host, CLAP_PARAM_RESCAN_VALUES);
    }
    else nativeEditMode.store(mode);
}
extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) -> bool { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
