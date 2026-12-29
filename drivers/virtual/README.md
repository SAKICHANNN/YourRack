# AURA virtual render sink — unsigned development source

This directory is a **separate MS-PL driver work**, derived from Microsoft
Windows-driver-samples commit
`2dc3fd3a0cc84a2933f2194e7ec0871584979071`. Its source, modifications, scripts and
descriptors are licensed under the accompanying [LICENSE](LICENSE). Microsoft
copyright notices are retained. It has no source or binary linkage to the AURA
AGPL application, JUCE, plugins, or APO. Communicating through Windows audio APIs
does not put application DSP inside this kernel driver.

The current deliverable is pinned source plus a fixed patch, a build project and
an **unsigned INF draft**. Preparing or compiling it does not install anything.
There is no installer, signing helper, device creation, default-device change,
test-signing configuration, registry mutation or service-start script here.

## Intended data path and its limits

`shared applications → Windows audio-engine mix → virtual render endpoint`

`Windows software loopback → AURA user-mode capture/DSP → separate physical DAC`

The kernel sink advances a QPC-backed virtual WaveRT DMA clock and issues packet
notifications. It consumes render buffer time without saving or forwarding the
samples. **The real data-copy path is Windows software loopback**, above the
driver. It is not a driver-internal render-to-capture ring and it must not be
tested by looking for a synthetic capture tone.

Microsoft documents that when a render endpoint has no hardware loopback pin,
WASAPI copies the engine output into a shared loopback client's capture buffer:
[Loopback Recording](https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording).
This architectural contract is not proof that this derivative's descriptors will
be accepted on a target machine. Dynamic qualification remains required.

Only the virtual endpoint's **shared mix** is covered. A direct exclusive stream
into this sink can occupy its one host pin, but is not promised to enter Windows
software loopback. It would therefore be silently consumed by the sink. The
eventual product must prevent, reject or clearly expose that unsupported routing
choice; claiming exclusive virtual-input capture would be incorrect. Independent
exclusive output to a DAC is a user-mode backend concern. Protected audio is not
promised capturable.

YourRack's input picker checks the connected filter's PnP instance, hardware ID
`ROOT\AURA_VIRTUAL_AUDIO` and `AURAVirtualAudio` service before offering this
render endpoint as a shared loopback source. The picker reads installed device
properties and does not install the driver. Actual detection on an installed
target still requires qualification.

## Exact endpoint contract

| Object | Exposed contract |
|---|---|
| Wave pin 0 | Host render, dataflow IN, SINK, maximum one instance |
| Wave pin 1 | Logical bridge, dataflow OUT, NONE, no stream instances |
| Wave connection | Filter pin 0 directly to filter pin 1; zero nodes |
| Topology pin 0 | Logical input bridge, no instances |
| Topology pin 1 | Logical speaker terminal, no instances |
| Topology connection | Filter pin 0 directly to filter pin 1; zero nodes |
| Physical connection | Wave bridge 1 to topology bridge 0 |
| Endpoint count | One render endpoint; no capture endpoint |
| KS formats | Stereo 44.1, 48, 88.2, 96, 176.4 and 192 kHz, each 32-bit IEEE float and 32-bit PCM |
| Initial endpoint default | Stereo 48 kHz float32 in the INF OEMFormat setting |
| Processing modes | DEFAULT and RAW, without a mode-specific preferred format; no driver DSP |

`overlay/minipairs.h` defines these tables in full. It uses the sample's existing
`KSPIN_WAVE_RENDER3` no-mix constructor branch. Pin modes have exactly two entries
in descriptor order; there is no appended offload-engine format entry. All
endpoint flags are zero. The descriptor has no hardware loopback, offload,
sum, gain, mute, peak meter, audio-engine node or fake jack detection. Categories
are explicit; no default capture category is requested. No audio module or APO
is registered. Windows software volume/mixing is outside the driver.

The format table contains twelve explicit formats. Its twelve data ranges each
use equal minimum/maximum rates and 32-bit sample sizes; they do not advertise a
continuous 44.1–192 kHz interval. Every range is followed by the sample's mode
attribute-list pointer, giving 24 pointers in total. The first format remains
48 kHz float. Microsoft describes the pin
range/intersection contract in [Specifying Pin Data Ranges](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/specifying-pin-data-ranges).

The retained `IsFormatSupported` path compares an incoming format with these
exact table entries, including rate, channels, block alignment, sample bits and
subtype; extensible formats also require the declared valid bits and stereo mask.
The existing caller-size and byte-rate guards remain. `NewStream` rejects
capture/bridge requests and checks format support before allocating a stream.
No timing, lifecycle, topology or stream-count change accompanies the added rates.

Both mode entries have `DefaultFormat=NULL`, and the filter exposes only
`KSPROPERTY_PIN_PROPOSEDATAFORMAT` SET/BASICSUPPORT. The pinned SysVAD HDMI table
uses this same no-preference convention. `GetModes` enumerates the two GUIDs;
`NewStream` parses/passes the requested mode without dereferencing a default
format. The retained proposal1 SET path checks exact format admission. Its GET
branches that use defaults are for unexposed sideband/keyword pins. The generic
proposal2 handler remains compiled with its NULL guards, but is unregistered.
Microsoft states that when [KSPROPERTY_PIN_PROPOSEDATAFORMAT2](https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-pin-proposedataformat2)
is supported, the OS uses its returned format for that mode. Omitting this
hardwired preference removes the source-level choice that fixed both modes to
48 kHz.

The endpoint's initial default belongs to the separate INF
[PKEY_AudioEngine_OEMFormat](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/pkey-audioengine-oemformat)
setting. Microsoft documents a user-selected shared device format in
[Device Formats](https://learn.microsoft.com/en-us/windows/win32/coreaudio/device-formats).
The draft supplies float32 stereo 48 kHz as the OEM initial format; it does not
write the user's `PKEY_AudioEngine_DeviceFormat` setting. This separates the
initial default from the mode table's former fixed preference.
The twelve declarations and preference omission still do **not** establish
selectable shared mix rates or high-rate software-loopback capture on an
installed AURA endpoint. The sample's intersection handler checks the channel
count then returns `STATUS_NOT_IMPLEMENTED` so PortCls can handle the intersection;
that path remains dynamically unverified. Qualification must inspect the actual
`GetMixFormat`, engine-to-driver stream rate and software-loopback samples after
each permitted device-format selection. An exclusive/KS stream admitted at a
new rate still has the unsupported loopback routing limitation described above.

## Source changes

`render-only.patch` is an ordinary unified diff against eight fixed upstream
files. `author_patch.py` regenerates that diff using exact, unique source anchors;
normal preparation never runs it. `upstream.json` pins the Git revision and every
selected source blob's SHA-256. The preparation script reads those Git objects,
not the possibly modified checkout contents, and applies each hunk with exact
context and line-count checks.

The patch:

- Removes the stream's SaveData/ToneGenerator members, includes, registry
  settings, initialization, staging allocation, writes, waits and tone code.
  Neither `savedata.cpp` nor `ToneGenerator.cpp` is in the source manifest/build.
- Removes the adapter's save/tone registry switches and capture installation
  loop. Capture and bridge stream construction is explicitly rejected before
  indexing pin-mode tables.
- Stops exposing `IMiniportStreamAudioEngineNode[2]`. The original miniport-level
  engine interface was already gated by offload support, now always disabled.
  The unavailable loopback-protection method returns `STATUS_NOT_SUPPORTED`.
- Replaces the unexposed miniport hardware volume/mute/meter helpers with
  `STATUS_NOT_SUPPORTED`. The original helpers reference sideband members even
  when sideband features are disabled; the first kernel compile exposed this
  source error. No dummy device or sideband feature is introduced to hide it.
- Adds caller-format bounds and byte-rate validation used by DMA timing.
- Replaces integer-millisecond timing with an allocation-free integer QPC/frame
  clock in `overlay/VirtualTiming.h`, which the driver and offline tests both
  include. The QPC remainder survives PAUSE, and STOP resets the complete clock,
  notification and EOS epoch. Counts follow actual completed audio frames,
  including several packets elapsed before a late DPC. One-shot timer delays
  round up to the next packet or EOS frame boundary. A fresh QPC reading at
  timer arm accounts for time already spent in the callback. A boundary crossed
  during that work requests a prompt callback, with packet accounting deferred
  until it runs. Wakeups can still be late.
- Requires one or two equal, frame-aligned notification packets. EOS uses an
  absolute frame target, including full ring-tail, wrapped and zero-length
  packets. Linear transfer stops at EOS while presentation time can continue;
  partial EOS does not count as an unrendered complete packet. Checked arithmetic
  fails closed instead of wrapping positions or timer due times.
- Distinguishes EOS reached from terminal notification delivered. PAUSE and
  position queries retain pending events; RUN schedules a pending terminal
  callback, and only actual event emission commits the notification cursor.
  Delivered EOS does not notify again after resume. A terminal callback with no
  registered events retains pending state and stops; a later RUN can retry once,
  without polling at 100ns intervals. STOP clears this notification epoch too.
- Removes the adapter's install-thread stream-resource add/remove self-test.
  This sink has no driver-owned audio thread or IRQ to register there.
- Serializes WaveRT notification registration and unregistration with timer
  dispatch on the stream's position spin lock. Both methods remain resident
  while that lock raises IRQL. A removed list entry is freed after unlocking,
  when the timer can no longer see it. See Microsoft's guidance on
  [WaveRT notification registration](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/portcls/nf-portcls-iminiportwavertstreamnotification-registernotificationevent)
  and [spin lock residency](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/preventing-errors-and-deadlocks-while-using-spin-locks).
- Allocates and frees the WaveRT MDL through PortCls. The virtual sink allows
  physical pages above 4 GiB and does not map sample memory into its own
  kernel address space. PortCls still receives the MDL, buffer size, offset
  and cache type for each allocation. See
  [IPortWaveRTStream::AllocatePagesForMdl](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/portcls/nf-portcls-iportwavertstream-allocatepagesformdl).
- Retains the power/PnP, refcounting and teardown scaffolding. These remain sample-derived,
  not newly hardware-qualified implementations.

The project builds 12 translation units from the generic sample core. Some
generic helper/interface implementations remain compiled to satisfy the inherited
class definitions; absent pin categories, property tables, flags and interface
queries make them unexposed. This is a minimal endpoint/build derivative, not a
claim that all historical sample scaffolding has been rewritten or formally
proven unreachable. No sideband/Bluetooth/USB definitions or endpoint sources are
enabled.

## Preparation and build entry

Use Python 3.10 or later and Git. The source must be available at
`.deps/windows-driver-samples` or supplied via `--source`. The upstream repository
is [Microsoft Windows-driver-samples](https://github.com/microsoft/Windows-driver-samples)
at the revision recorded in [upstream.json](upstream.json). The desktop app
does not need these files.

From the repository root run the following commands.

```powershell
python drivers/virtual/prepare.py --check
python drivers/virtual/prepare.py
```

The first command materializes and checks everything in memory. The second
creates `artifacts/driver-source/AURAVirtualAudio.vcxproj` and
`source-manifest.json`. It refuses nonempty destinations and output outside this
workspace's `artifacts` directory; for another preparation use a fresh
`--output artifacts/driver-source-review2`. It never edits `.deps`.

The x64 KMDF/WaveRT project targets the Windows 11 22H2-or-newer source/API baseline
and the 26100 SDK/WDK family. Repository-local toolchain integration is owned by
the parent build workflow. Once that environment is available, the build target
is `AURAVirtualAudio.vcxproj`, configuration `Release|x64`, with kernel libraries
`portcls.lib`, `stdunk.lib`, `libcntpr.lib` and the normal KMDF WDK dependencies.
The project disables signing and catalog generation. Its `.inx` contains the
KMDF version placeholder for the WDK stamping step; it is not an install-ready
package. `RunInfVerif=false` prevents an implicit verifier run, not an assertion
that the draft is valid: explicit InfVerif must be a separate recorded check.

Service/binary identity is `AURAVirtualAudio`; hardware ID is
`Root\AURA_VIRTUAL_AUDIO`; interface reference names are `WaveAura` and
`TopologyAura`. No SysVAD or third-party hardware ID is reused.
The current draft package version is `DriverVer=10/02/2026,0.1.1.0`.


## Scope

The separate MS-PL source in this directory builds a development candidate.
No signed driver, catalog, automatic installation or production hardware support
is provided. Do not change signature enforcement or apply the device package
to a daily-use machine. For ordinary listening use the desktop path described
in the [setup guide](../../docs/LISTENING.md).
