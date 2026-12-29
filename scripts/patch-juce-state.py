"""Checked JUCE 91ad83ae host, accessibility and Direct2D patches.

Dependency sources retain their upstream licensing. Unknown edits are rejected;
all preimages are checked before any file is changed. Hashes normalize CRLF only.
"""
import argparse
import hashlib
from pathlib import Path
import sys

REVERT = False

def replace_once(source, old, new):
    if REVERT:
        old, new = new, old
    if source.count(old) != 1:
        raise ValueError("Expected exactly one pinned source fragment")
    return source.replace(old, new, 1)


def lv2_state(source):
    source = replace_once(source, "#include <thread>\n", "#include <thread>\n#include <stdexcept>\n")
    source = replace_once(source, """        MemoryBlock mb;
        getStateInformation (mb);

        instance = std::make_unique<InstanceWithSupports> (*world,
""", """        MemoryBlock mb;
        getStateInformation (mb);
        if (mb.getSize() == 0)
            throw std::runtime_error ("LV2 state capture failed during preparation.");

        instance = std::make_unique<InstanceWithSupports> (*world,
""")
    source = replace_once(source, "    float currentValue = info.defaultValue;\n", """    float currentValue = info.defaultValue;
    // AURA: plugin-connected raw storage stays audio-owned. State readers
    // only see this lock-free published value, never the live port pointer.
    Atomic<float> stateValue { info.defaultValue };
""")
    source = replace_once(source, """        if (auto* port = getControlPortForSymbol (symbol))
            return { &port->currentValue, sizeof (float), urids.Float };
""", """        if (auto* port = getControlPortForSymbol (symbol))
        {
            auto& value = savedValues[symbol];
            value = port->stateValue.get();
            return { &value, sizeof (float), urids.Float };
        }
""")
    source = replace_once(source, """            }();
        }
        else
            jassertfalse; // Restoring state for non-control ports is not currently supported.
""", """            }();
            port->stateValue.set (port->currentValue);
        }
        else
            jassertfalse; // Restoring state for non-control ports is not currently supported.
""")
    source = replace_once(source, "    std::map<String, ControlPort*> symbolToControlPortMap;\n", "    std::map<String, ControlPort*> symbolToControlPortMap;\n    std::map<String, float> savedValues; // Stable main-thread storage for Lilv callbacks.\n")
    source = replace_once(source, """        std::unique_ptr<char, FreeString> result { lilv_state_to_string (world,
""", """        if (state == nullptr)
            return {};

        std::unique_ptr<char, FreeString> result { lilv_state_to_string (world,
""")
    source = replace_once(source, "        return std::string { result.get() };\n", "        return result != nullptr ? std::string { result.get() } : std::string{};\n")
    source = replace_once(source, """    void processPortsAfterRun (MidiBuffer& midi)
    {
        midi.clear();
""", """    void processPortsAfterRun (MidiBuffer& midi)
    {
        // AURA: publish only input control ports on their audio owner thread.
        // Output ports are plugin-written and are not part of Lilv state.
        for (auto& port : instance->ports.getControlPorts())
            if (port.header.direction == Port::Direction::input)
                port.stateValue.set (port.currentValue);

        midi.clear();
""")
    source = replace_once(source, "    return File { std::unique_ptr<char, FreeString> { lilv_file_uri_parse (uri, nullptr) }.get() };\n", """    // AURA: decoded file URIs contain UTF-8, while String(const char*) is ASCII.
    const std::unique_ptr<char, FreeString> path { lilv_file_uri_parse (uri, nullptr) };
    return File { String::fromUTF8 (path.get()) };
""")
    source = replace_once(source, "        const auto bundleFile   = File { StringPtr { lilv_file_uri_parse (bundle, nullptr) }.get() };\n", "        const auto bundleFile   = lv2_host::bundlePathFromUri (bundle);\n")
    source = replace_once(source, "lv2_host::UiDescriptorArgs{}.withLibraryPath (libraryFile.get())", "lv2_host::UiDescriptorArgs{}.withLibraryPath (String::fromUTF8 (libraryFile.get()))")
    return source


def lv2_pending(source):
    source = replace_once(source, "#include <stdexcept>\n", '#include <stdexcept>\n#include "audio/PendingParameterValue.h"\n')
    source = replace_once(source, "        std::fill (values.begin(), values.end(), 0.0f);\n", "        // AURA: zero-initialised atomic value/dirty publications.\n")
    source = replace_once(source, "        values[index].store (value, std::memory_order_relaxed);\n", "        values[index].set (value, update == Update::yes);\n")
    source = replace_once(source, "        return values[index].load (std::memory_order_relaxed);\n", "        return values[index].get();\n")
    source = replace_once(source, """        ifChanged (needsProcessorUpdate, std::forward<Callback> (callback));
""", """        needsProcessorUpdate.ifSet ([this, &callback] (size_t index, uint32_t)
        {
            float value = 0;
            if (values[index].take (value)) callback (index, value);
            else if (values[index].pending()) needsProcessorUpdate.set (index, 1);
        });
""")
    source = replace_once(source, """    void clearUiFlags() { needsUiUpdate.clear(); }
""", """    // AURA: a processor report cannot consume an unsent host edit.
    bool setFromProcessor (size_t index, float value)
    {
        jassert (index < size());
        return values[index].fromProcessor (value);
    }

    void clearUiFlags() { needsUiUpdate.clear(); }
""")
    source = replace_once(source, "            callback (groupIndex, values[groupIndex].load (std::memory_order_relaxed));\n", "            callback (groupIndex, values[groupIndex].get());\n")
    source = replace_once(source, "    std::vector<std::atomic<float>> values;\n", "    std::vector<aura::PendingParameterValue> values;\n")
    source = replace_once(source, """    float getDenormalisedValue() const noexcept
""", """    void setDenormalisedValueFromProcessor (float denormalised)
    {
        if (cache.setFromProcessor ((size_t) getParameterIndex(), denormalised))
            sendValueChangedMessageToListeners (range.convertTo0to1 (denormalised));
    }

    float getDenormalisedValue() const noexcept
""")
    source = replace_once(source, """        if (auto* param = cache.getParamByUrid (property))
            param->setDenormalisedValueWithoutTriggeringUpdate (value);
""", """        if (auto* param = cache.getParamByUrid (property))
            param->setDenormalisedValueFromProcessor (value);
""")
    return source


def lv2(source):
    return lv2_state(lv2_pending(source)) if REVERT else lv2_pending(lv2_state(source))


def vst3_state(source):
    source = replace_once(source, """        appendStateFrom (state, holder->component, "IComponent");
        appendStateFrom (state, editController, "IEditController");
""", """        if (! appendStateFrom (state, holder->component, "IComponent", false)
            || ! appendStateFrom (state, editController, "IEditController", true))
        {
            destData.reset(); // AURA: never turn an error into partial/old state.
            return;
        }
""")
    source = replace_once(source, """    static void appendStateFrom (XmlElement& head, VSTComSmartPtr<Type>& object, const String& identifier)
""", """    static bool appendStateFrom (XmlElement& head, VSTComSmartPtr<Type>& object, const String& identifier, bool optional)
""")
    source = replace_once(source, """                head.createNewChildElement (identifier)->addTextElement (info.toBase64Encoding());
            }
        }
    }
""", """                head.createNewChildElement (identifier)->addTextElement (info.toBase64Encoding());
                return true;
            }

            return optional && result == kNotImplemented;
        }

        return optional;
    }
""")
    return source


def vst3_lifecycle(source):
    source = replace_once(source, """    Steinberg::Vst::IComponent* getIComponentPtr() const noexcept override
""", """    // AURA opt-in is permanent for this instance, including queued callbacks
    // during stopped release. A fresh instance is required to clear pending.
    void deferComponentRestarts() noexcept override
    {
        componentRestartsDeferred.store (true, std::memory_order_release);
    }

    bool componentRestartPending() const noexcept override
    {
        return pendingComponentRestarts.load (std::memory_order_acquire) != 0;
    }

    int32 deferComponentRestartFlags (int32 flags) noexcept
    {
        constexpr int32 lifecycle = Vst::kReloadComponent | Vst::kIoChanged;
        if (componentRestartsDeferred.load (std::memory_order_acquire))
        {
            pendingComponentRestarts.fetch_or (flags & lifecycle, std::memory_order_acq_rel);
            return flags & ~lifecycle;
        }
        return flags;
    }

    Steinberg::Vst::IComponent* getIComponentPtr() const noexcept override
""")
    source = replace_once(source, "    SpinLock processMutex;\n", """    SpinLock processMutex;
    static_assert (std::atomic<bool>::is_always_lock_free && std::atomic<int32>::is_always_lock_free);
    std::atomic<bool> componentRestartsDeferred { false };
    std::atomic<int32> pendingComponentRestarts { 0 };
""")
    source = replace_once(source, "    componentRestarter.restart (flags);\n", """    // Latch at receipt, before an off-thread request is queued. Preserve all
    // other flags so combined parameter/title notifications are still handled.
    if (plugin != nullptr)
        flags = plugin->deferComponentRestartFlags (flags);
    componentRestarter.restart (flags);
""")
    source = replace_once(source, """    if (hasFlag (flags, Vst::kReloadComponent))
        plugin->reset();
""", """    // Also catch a callback queued before opt-in. Never reactivate the old
    // provider during prepare/release merely because the DSP thread stopped.
    flags = plugin->deferComponentRestartFlags (flags);

    if (hasFlag (flags, Vst::kReloadComponent))
        plugin->reset();
""")
    return source


def vst3_initialisation(source):
    source = replace_once(source, "    inline void restartComponentOnMessageThread (int32 flags) override;\n", """    inline void restartComponentOnMessageThread (int32 flags) override;
    inline void applyComponentRestartOnMessageThread (int32 flags);
    friend class VST3PluginInstanceHeadless;
""")
    source = replace_once(source, """    Steinberg::Vst::IComponent* getIComponentPtr() const noexcept override
""", """    bool queueComponentRestartFlags (int32 flags) noexcept
    {
        if (flags != 0 && (componentLifecycleActive.load (std::memory_order_acquire)
                          || componentRestartDrainActive.load (std::memory_order_acquire)))
        {
            lifecycleQueuedRestarts.fetch_or (flags, std::memory_order_acq_rel);
            return true;
        }
        return false;
    }

    void drainComponentRestarts (bool allowIoPreparation)
    {
        JUCE_ASSERT_MESSAGE_THREAD
        if (componentRestartDrainActive.load (std::memory_order_acquire))
            return;

        auto flags = lifecycleQueuedRestarts.exchange (0, std::memory_order_acq_rel);
        if (flags == 0)
            return;

        const ComponentLifecycleScope draining (componentRestartDrainActive);
        constexpr int32 lifecycle = Vst::kReloadComponent | Vst::kIoChanged;
        // Initial reload needs a fresh instance, never reset(). Release/reset
        // must not reactivate a provider merely to drain a queued notification.
        if (! allowIoPreparation || (flags & Vst::kReloadComponent) != 0)
        {
            pendingComponentRestarts.fetch_or (flags & lifecycle, std::memory_order_acq_rel);
            flags &= ~lifecycle;
        }
        if (flags != 0)
            holder->host->applyComponentRestartOnMessageThread (flags);

        // Exactly one standard I/O restart is allowed. Nested lifecycle
        // requests are explicit failure; keep their combined bookkeeping.
        flags = lifecycleQueuedRestarts.exchange (0, std::memory_order_acq_rel);
        pendingComponentRestarts.fetch_or (flags & lifecycle, std::memory_order_acq_rel);
        flags &= ~lifecycle;
        if (flags != 0)
            holder->host->applyComponentRestartOnMessageThread (flags);

        // A provider that also repeats notifications during bookkeeping has
        // not settled. Preserve the sticky request instead of looping forever.
        pendingComponentRestarts.fetch_or (lifecycleQueuedRestarts.exchange (0, std::memory_order_acq_rel),
                                          std::memory_order_acq_rel);
    }

    Steinberg::Vst::IComponent* getIComponentPtr() const noexcept override
""")
    source = replace_once(source, """    void prepareToPlay (double newSampleRate, int estimatedSamplesPerBlock) override
    {
        // The VST3 spec requires that IComponent::setupProcessing() is called on the message
""", """    void prepareToPlay (double newSampleRate, int estimatedSamplesPerBlock) override
    {
        {
            const ComponentLifecycleScope lifecycle (componentLifecycleActive);
            prepareToPlayWithLock (newSampleRate, estimatedSamplesPerBlock);
        } // Including early return/exception: scope and processMutex unwind first.
        drainComponentRestarts (true);
    }

    void prepareToPlayWithLock (double newSampleRate, int estimatedSamplesPerBlock)
    {
        // The VST3 spec requires that IComponent::setupProcessing() is called on the message
""")
    source = replace_once(source, """    void releaseResources() override
    {
        const SpinLock::ScopedLockType lock (processMutex);
        deactivate();
    }
""", """    void releaseResources() override
    {
        {
            const ComponentLifecycleScope lifecycle (componentLifecycleActive);
            const SpinLock::ScopedLockType lock (processMutex);
            deactivate();
        }
        drainComponentRestarts (false);
    }
""")
    source = replace_once(source, """    void reset() override
    {
        const SpinLock::ScopedLockType lock (processMutex);
""", """    void reset() override
    {
        {
            const ComponentLifecycleScope lifecycle (componentLifecycleActive);
            resetWithLock();
        }
        drainComponentRestarts (false);
    }

    void resetWithLock()
    {
        const SpinLock::ScopedLockType lock (processMutex);
""")
    source = replace_once(source, "    std::atomic<int32> pendingComponentRestarts { 0 };\n", """    std::atomic<int32> pendingComponentRestarts { 0 };
    std::atomic<int32> lifecycleQueuedRestarts { 0 };
    std::atomic<bool> componentLifecycleActive { false }, componentRestartDrainActive { false };
    struct ComponentLifecycleScope
    {
        explicit ComponentLifecycleScope (std::atomic<bool>& value)
            : flag (value), previous (flag.exchange (true, std::memory_order_acq_rel)) {}
        ~ComponentLifecycleScope() { flag.store (previous, std::memory_order_release); }
        std::atomic<bool>& flag;
        const bool previous;
    };
""")
    source = replace_once(source, """    if (plugin != nullptr)
        flags = plugin->deferComponentRestartFlags (flags);
    componentRestarter.restart (flags);
""", """    if (plugin != nullptr)
    {
        flags = plugin->deferComponentRestartFlags (flags);
        if (plugin->queueComponentRestartFlags (flags))
            return kResultTrue;
    }
    componentRestarter.restart (flags);
""")
    source = replace_once(source, """void VST3HostContextHeadless::restartComponentOnMessageThread (int32 flags)
{
    if (plugin == nullptr)
""", """void VST3HostContextHeadless::restartComponentOnMessageThread (int32 flags)
{
    if (plugin != nullptr)
    {
        flags = plugin->deferComponentRestartFlags (flags);
        if (plugin->queueComponentRestartFlags (flags))
            return;
    }
    applyComponentRestartOnMessageThread (flags);
}

void VST3HostContextHeadless::applyComponentRestartOnMessageThread (int32 flags)
{
    if (plugin == nullptr)
""")
    return source


def vst3_without_initialisation(source):
    transforms = (vst3_state, vst3_lifecycle)
    for transform in reversed(transforms) if REVERT else transforms:
        source = transform(source)
    return source


def vst3_latency_request(source):
    # Initial preparation has not opted in yet. Once prepared, latency changes
    # require stopped reactivation even if getLatencySamples still returns the
    # old active value (VST3 kLatencyChanged contract).
    return replace_once(source, """    int32 deferComponentRestartFlags (int32 flags) noexcept
    {
        constexpr int32 lifecycle = Vst::kReloadComponent | Vst::kIoChanged;
""", """    int32 deferComponentRestartFlags (int32 flags) noexcept
    {
        constexpr int32 lifecycle = Vst::kReloadComponent | Vst::kIoChanged | Vst::kLatencyChanged;
""")


def vst3_activation_latency(source):
    source = replace_once(source, """        for (int i = 0; i < numOutputBuses; ++i)
            warnOnFailure (holder->component->activateBus (Vst::kAudio, Vst::kOutput, i, getBus (false, i)->isEnabled() ? 1 : 0));

        setLatencySamples (jmax (0, (int) processor->getLatencySamples()));

        inputBusMap .prepare (createChannelMappings (true));
""", """        for (int i = 0; i < numOutputBuses; ++i)
            warnOnFailure (holder->component->activateBus (Vst::kAudio, Vst::kOutput, i, getBus (false, i)->isEnabled() ? 1 : 0));

        inputBusMap .prepare (createChannelMappings (true));
""")
    return replace_once(source, """        warnOnFailure (holder->component->setActive (true));
        warnOnFailureIfImplemented (processor->setProcessing (true));
""", """        warnOnFailure (holder->component->setActive (true));
        // VST3 commits requested latency during activation. Cache it only
        // afterwards, before processing/PDC can use the new instance.
        setLatencySamples (jmax (0, (int) processor->getLatencySamples()));
        warnOnFailureIfImplemented (processor->setProcessing (true));
""")


def vst3_latency(source):
    return vst3_latency_request(vst3_activation_latency(source)) if REVERT else vst3_activation_latency(vst3_latency_request(source))


def vst3_before_activation(source):
    return vst3_before_latency(vst3_latency_request(source)) if REVERT else vst3_latency_request(vst3_before_latency(source))


def vst3_from_state(source):
    return vst3_latency(vst3_initialisation(vst3_lifecycle(source)))


def vst3_from_lifecycle(source):
    return vst3_latency(vst3_initialisation(source))


def vst3_before_latency(source):
    if REVERT:
        return vst3_without_initialisation(vst3_initialisation(source))
    return vst3_initialisation(vst3_without_initialisation(source))


def vst3_before_latency_range(source):
    return vst3_before_latency(vst3_latency(source)) if REVERT else vst3_latency(vst3_before_latency(source))


def vst3_latency_range(source):
    source = replace_once(source,
        "setLatencySamples (jmax (0, (int) processor->getLatencySamples()));",
        "setLatencySamples ((int) jmin (uint32 (std::numeric_limits<int>::max()), processor->getLatencySamples()));")
    return replace_once(source,
        "plugin->setLatencySamples (jmax (0, (int) plugin->processor->getLatencySamples()));",
        "plugin->setLatencySamples ((int) jmin (uint32 (std::numeric_limits<int>::max()), plugin->processor->getLatencySamples()));")


def vst3_before_restart_filter(source):
    return vst3_before_latency_range(vst3_latency_range(source)) if REVERT else vst3_latency_range(vst3_before_latency_range(source))


def vst3_restart_filter(source):
    return replace_once(source, """    bool componentRestartPending() const noexcept override
    {
        return pendingComponentRestarts.load (std::memory_order_acquire) != 0;
    }
""", """    bool componentRestartPending (bool includeLatency) const noexcept override
    {
        const auto flags = pendingComponentRestarts.load (std::memory_order_acquire);
        return (includeLatency ? flags : (flags & ~Vst::kLatencyChanged)) != 0;
    }
""")


def vst3(source):
    return vst3_before_restart_filter(vst3_restart_filter(source)) if REVERT else vst3_restart_filter(vst3_before_restart_filter(source))


def vst3_upgrade_state_range(source):
    return vst3_latency_range(vst3_from_state(source))


def vst3_upgrade_lifecycle_range(source):
    return vst3_latency_range(vst3_from_lifecycle(source))


def vst3_upgrade_latency_range(source):
    return vst3_latency_range(vst3_latency(source))


def vst3_upgrade_activation_range(source):
    return vst3_latency_range(vst3_activation_latency(source))


def vst3_extensions_before_latency(source):
    return replace_once(source, "        virtual bool setPreset (const MemoryBlock&) = 0;\n", """        virtual bool setPreset (const MemoryBlock&) = 0;

        /** AURA: defer I/O/reload lifecycle for the lifetime of this instance.
            The host must stop processing and rebuild with a fresh instance.
            Other restart notifications retain their normal JUCE behaviour.
        */
        virtual void deferComponentRestarts() noexcept {}
        /** Sticky, lock-free query; only a fresh instance clears pending. */
        virtual bool componentRestartPending() const noexcept { return false; }
""")


def vst3_extensions_latency(source):
    return replace_once(source,
        "defer I/O/reload lifecycle for the lifetime of this instance.",
        "defer I/O/reload/latency lifecycle for the lifetime of this instance.")


def vst3_extensions_before_restart_filter(source):
    return vst3_extensions_before_latency(vst3_extensions_latency(source)) if REVERT else vst3_extensions_latency(vst3_extensions_before_latency(source))


def vst3_extensions_restart_filter(source):
    return replace_once(source, """        /** Sticky, lock-free query; only a fresh instance clears pending. */
        virtual bool componentRestartPending() const noexcept { return false; }
""", """        /** Sticky, lock-free query; only a fresh instance clears pending.
            Pass false to exclude latency when this instance has no route to output.
        */
        virtual bool componentRestartPending (bool = true) const noexcept { return false; }
""")


def vst3_extensions(source):
    if REVERT:
        return vst3_extensions_before_restart_filter(vst3_extensions_restart_filter(source))
    return vst3_extensions_restart_filter(vst3_extensions_before_restart_filter(source))


def lilv(source):
    return replace_once(source, """      free(state->props.props);
      state->props.props = NULL;
      state->props.n     = 0;
""", """      // AURA: port-only fallback cannot stand in for failed opaque state.
      free(sfeatures);
      lilv_state_free(state);
      return NULL;
""")


def serd_windows_utf8(source):
    source = replace_once(source, "#  include <malloc.h>\n", "#  include <malloc.h>\n#  include <windows.h>\n")
    source = replace_once(source, "FILE*\nserd_fopen(const char* path, const char* mode)\n", """#ifdef _WIN32
// AURA: LV2 file URI decoding produces UTF-8, not the Windows ANSI code page.
static wchar_t*
serd_windows_utf8_to_wide(const char* text)
{
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
  if (!count) {
    errno = EINVAL;
    return NULL;
  }

  wchar_t* wide = (wchar_t*)malloc((size_t)count * sizeof(wchar_t));
  if (!wide) {
    errno = ENOMEM;
    return NULL;
  }
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, count)) {
    free(wide);
    errno = EINVAL;
    return NULL;
  }
  return wide;
}
#endif

FILE*
serd_fopen(const char* path, const char* mode)
""")
    return replace_once(source, "  FILE* fd = fopen(path, mode);\n", """#ifdef _WIN32
  wchar_t* wide_path = serd_windows_utf8_to_wide(path);
  wchar_t* wide_mode = wide_path ? serd_windows_utf8_to_wide(mode) : NULL;
  FILE* fd = wide_path && wide_mode ? _wfopen(wide_path, wide_mode) : NULL;
  free(wide_mode);
  free(wide_path);
#else
  FILE* fd = fopen(path, mode);
#endif
""")


def lilv_windows_utf8(source):
    return replace_once(source, "#  define dlopen(path, flags) LoadLibrary(path)\n", """#  include <stdlib.h>
// AURA: Lilv library paths are decoded UTF-8; use the explicit wide loader.
static inline HMODULE
lilv_windows_load_library_utf8(const char* path)
{
  const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
  if (!count) {
    return NULL;
  }

  wchar_t* wide = (wchar_t*)malloc((size_t)count * sizeof(wchar_t));
  if (!wide) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count)) {
    const DWORD error = GetLastError();
    free(wide);
    SetLastError(error);
    return NULL;
  }

  HMODULE library = LoadLibraryW(wide);
  const DWORD error = GetLastError();
  free(wide);
  SetLastError(error);
  return library;
}
#  define dlopen(path, flags) lilv_windows_load_library_utf8(path)
""")


def uia_shutdown(source):
    return replace_once(source, """            if (providerCount == 0 && JUCEApplicationBase::isStandaloneApp())
""", """            if (providerCount == 0 && JUCEApplicationBase::isStandaloneApp()
               #if defined (AURA_DEFER_FINAL_UIA_DISCONNECT) && AURA_DEFER_FINAL_UIA_DISCONNECT
                // AURA: let local/member provider references unwind before the
                // existing wrapper destructor performs process-wide cleanup.
                && ! MessageManager::getInstance()->hasStopMessageBeenSent()
               #endif
               )
""")


def d2d_round_stroke_cache(source):
    source = replace_once(source, """        D2D1_STROKE_STYLE_PROPERTIES1 strokeStyleProperties
""", """        // AURA: rack cords repeatedly use the same rounded stroke styles.
        // Width remains part of the key because JUCE also sets the miter limit
        // from the width. Each thread holds styles from its own current factory.
        struct CachedStroke
        {
            float width = 0.0f;
            ComSmartPtr<ID2D1StrokeStyle1> style;
        };
        struct RoundStrokeCache
        {
            ComSmartPtr<ID2D1Factory1> factory;
            std::array<CachedStroke, 8> strokes;
            size_t next = 0;
        };
        RoundStrokeCache* cache = nullptr;
        const auto width = strokeType.getStrokeThickness();
        if (lineJoin == D2D1_LINE_JOIN_ROUND && capStyle == D2D1_CAP_STYLE_ROUND
            && std::isfinite (width) && width > 0.0f)
        {
            thread_local RoundStrokeCache roundedStrokes;
            if (roundedStrokes.factory.get() != factory)
            {
                roundedStrokes.strokes = {};
                roundedStrokes.factory = { factory, IncrementRef::yes };
                roundedStrokes.next = 0;
            }
            for (const auto& entry : roundedStrokes.strokes)
                if (entry.width == width && entry.style != nullptr)
                    return entry.style;
            cache = &roundedStrokes;
        }

        D2D1_STROKE_STYLE_PROPERTIES1 strokeStyleProperties
""")
    return replace_once(source, """        return strokeStyle;
    }
};
""", """        if (cache != nullptr && strokeStyle != nullptr)
        {
            cache->strokes[cache->next] = { width, strokeStyle };
            cache->next = (cache->next + 1) % cache->strokes.size();
        }
        return strokeStyle;
    }
};
""")


def d2d_display_adapters(source):
    insertion = """        // YourRack: keep the first usable adapter as the default, including
        // headless/WARP fallback. Once that succeeds, only a further adapter
        // with outputs can serve another HWND or monitor vblank. Don't spin
        // up its D3D device on a definite "no outputs" result. On errors keep
        // JUCE's usual path. updateAdapters re-enumerates on factory changes.
        if (! adapterArray.isEmpty() && dxgiAdapter != nullptr)
        {
            ComSmartPtr<IDXGIOutput> firstOutput;

            if (dxgiAdapter->EnumOutputs (0, firstOutput.resetAndGetPointerAddress()) == DXGI_ERROR_NOT_FOUND)
                continue;
        }

"""
    create = "        if (const auto adapter = DxgiAdapter::create (d2dFactory, dxgiAdapter))\n"
    return replace_once(source, create, insertion + create)

PATCHES = [
    ("../../juce_graphics/native/juce_DirectX_windows.cpp", "f17a66f6c6948dc29d74a7833c5a6f5181dac62f19f776e35b46a9c910efca71", "7c625978123f035a1578c73e25dac57cf1f7ddbdf92700b066bfc5a22c62eea3", d2d_display_adapters),
    ("../../juce_graphics/native/juce_Direct2DGraphicsContext_windows.cpp", "1c57142cb019f0f06a70e85b48507a3353c5de75e082496990e86c149eb99622", "e604929530abe98522b310c1e2de7a20fc7ab2e6dfe7d134c12a82dd1ab907be", d2d_round_stroke_cache),
    ("../../juce_gui_basics/native/accessibility/juce_Accessibility_windows.cpp", "ee68b4af36ab320617f569f69140e6dec364ff709525175ec0171e0a6e7a44c2", "86beb29c2f6626d3625f4a3e19a5089f313e1756b2514d95b19186e531fe0e30", uia_shutdown),
    ("juce_LV2PluginFormatImpl.h", "e3fca73d686a20cb7ffe38e03b13c4a0cf6c6c1ca47a54b50ce16077bdb510e3", "f12b4487a2fa4a3ac89648a980a0f31442f7a12b8d4a4bb6d50edf7b28a1011d", lv2),
    ("juce_VST3PluginFormatImpl.h", "0f0260040929876fb5f3102a2c95663ca61551858634e6cd2b57d8feba196dc5", "307ac5e55787d4f8b1c121b0521c5eab55b613ed99c1de737e3816e6829e00f5", vst3),
    ("../utilities/juce_AudioPluginExtensions.h", "6d81a9006e48fd4e36b45ac50ef344a0f7911aa8920dce0c5ee6e068218cd128", "ca671f0a6d446273286a614fab909b71574880d3743c716ec37f9e051802beb5", vst3_extensions),
    ("LV2_SDK/lilv/src/state.c", "07c54ecb63c1382f1e6faadc6fc45eb925a9b9d20f7d89e173591177b2440915", "a0292ce692b3fca9175f2ad04fd0cc9c61ea5fa84e5cd41cf6a7b665003d9102", lilv),
    ("LV2_SDK/serd/src/system.c", "e52126d0ce0c78fb25fc9cfe7e6c48b073cced0c0e110214573f7203a9addf3a", "c8c70f2b08056b35f35c83537c67f0be683947bb8cfe08adad58196f6ccc3d95", serd_windows_utf8),
    ("LV2_SDK/lilv/src/lilv_internal.h", "1d6207566c99ed580898c988217a9c020a761462d44621dcbf09ea0aa2476ef6", "5251b8ffe2a38d81558e44c70b12530b0d420d7e4239d55ce976e7559eb7b592", lilv_windows_utf8),
]

# Exact previous checked state-only patch can be upgraded without accepting
# arbitrary partial edits. All files are still verified before any write.
PREVIOUS_PATCHES = {
    "../utilities/juce_AudioPluginExtensions.h": {
        "06e6b6cef5f64147ad893cb0730871acc8049f221c3853bd69e2ae17594f7cbe": (vst3_extensions_latency, vst3_extensions_before_latency),
    },
    "juce_LV2PluginFormatImpl.h": {
        "ee174a8d7488aed3c9bf7531cef8a869cb769adcae5abb9799b0ac1fa74cb677": (lv2_pending, lv2_state),
    },
    "juce_VST3PluginFormatImpl.h": {
        "a9e148b5b7d5e17a549d52fcb0fea05616554f74c759f19be18aa29c6b827538": (vst3_latency_range, vst3_before_latency_range),
        "bd8fac9cc61d31ee6f84b9280bb03b10b789fd41b07aa401711934f24e403c8e": (vst3_upgrade_state_range, vst3_state),
        "ad4ca6031195434fe77cd5aa6ff7532c038840897b2a613dcdeb5b588bf2ba1d": (vst3_upgrade_lifecycle_range, vst3_without_initialisation),
        "53ea9f1a53b07f19cbf2c86bdaad24e94a66a1a5befa953e71cc67a413628acd": (vst3_upgrade_latency_range, vst3_before_latency),
        "b94b7fb39eb6be95b73f168b3f88a8cd817655d3491908baf3e423b5255f4dee": (vst3_upgrade_activation_range, vst3_before_activation),
    },
}

for name, previous_hash, upgrade, original in (
    ("juce_VST3PluginFormatImpl.h", "1acd7831d269e84deb9446600f194c5e245555995c61a3d6c5f605bca2f4748d", vst3_restart_filter, vst3_before_restart_filter),
    ("../utilities/juce_AudioPluginExtensions.h", "10e8ec1efb39149b31b8dd6f4d2408ddb9d9faa6210701067fdf87befe0f0588", vst3_extensions_restart_filter, vst3_extensions_before_restart_filter),
):
    previous = PREVIOUS_PATCHES[name]
    for sha, (advance, restore) in previous.items():
        previous[sha] = (lambda source, advance=advance, upgrade=upgrade: upgrade(advance(source)), restore)
    previous[previous_hash] = (upgrade, original)


def digest(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def main():
    global REVERT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("juce", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="Verify all files already match patched hashes")
    mode.add_argument("--revert", action="store_true", help="Restore only exact known patched sources")
    args = parser.parse_args()
    REVERT = args.revert
    root = args.juce / "modules/juce_audio_processors_headless/format_types"
    pending = []
    for name, before, after, transform in PATCHES:
        if args.revert:
            before, after = after, before
        path = root / name
        raw = path.read_bytes()
        text = raw.decode("utf-8").replace("\r\n", "\n")
        sha = digest(text)
        if sha == after:
            continue
        previous = PREVIOUS_PATCHES.get(name, {}).get(sha)
        if args.check or (sha != before and previous is None):
            raise ValueError(f"Unknown/unpatched JUCE source {name}: {sha}; no files changed")
        patched = previous[1 if args.revert else 0](text) if previous else transform(text)
        if digest(patched) != after:
            raise ValueError(f"Patch postimage mismatch for {name}; no files changed")
        newline = "\r\n" if b"\r\n" in raw else "\n"
        pending.append((path, patched.replace("\n", newline).encode("utf-8")))
    for path, data in pending:
        path.write_bytes(data)
    action = "restored" if args.revert else "patched"
    print(f"JUCE checked host/UIA/Direct2D patches: {len(PATCHES)} verified, {len(pending)} {action}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)
