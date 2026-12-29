# Third-party notices

YourRack application source (internal target AuraRack) uses AGPL-3.0-or-later. See [LICENSE](LICENSE). The independently built virtual-driver derivative under drivers/virtual is MS-PL, with its full licence there; it does not link application/JUCE code.

- Steinberg ASIO SDK 2.3.4 interfaces (2025-10-15), Steinberg Media Technologies GmbH: the GPL version 3 alternative is selected. Three unmodified interface headers and source provenance are under `third_party/asio/`; full notices are `licenses/ASIO-LICENSE.txt` and `licenses/ASIO-GPL-3.0.txt`. AURA's AGPLv3 section 13 and GPLv3 section 13 permit this combined work; ASIO interface portions retain GPLv3. No proprietary agreement, ASIO driver, installer or logo is bundled. ASIO is a trademark of Steinberg Media Technologies GmbH; no endorsement or certification is claimed. [Official SDK](https://www.steinberg.net/developers/asiosdk-open/).

Pinned dependencies:

- Low-volume listening reference curves use ISO226:2003 coefficient data from Sergio Callegari's PyDSM, copyright 2013, GPL-3.0-or-later, pinned commit `a835c1b2944acdfa0c286772295c072977f1d5c2`. Original attribution and full GPL text are in `assets/listening-curves/NOTICE` and `assets/listening-curves/COPYING`. The two text assets are embedded unchanged into ordinary editable Curve EQ machines; fixed preamp and 1 kHz anchoring are YourRack's explicit reference-preset choices. They are not an ISO 2023 implementation, measured listening SPL, personal calibration or automatic gain control. [Pinned source](https://github.com/sergiocallegari/PyDSM/blob/a835c1b2944acdfa0c286772295c072977f1d5c2/src/pydsm/iso226.py).

- AutoEq headphone GraphicEQ subset, commit `7ae0f56d53074872b028649617a22bbb4232feb7`, copyright 2018–2022 Jaakko Pasanen, MIT. Twelve original text profiles, original model READMEs, URLs and SHA-256 manifest are retained in `third_party/autoeq/`; the full notice is `licenses/AUTOEQ-LICENSE`. Measurements are credited per model to oratory1990 or crinacle as listed upstream. The application embeds these fixed precomputed correction curves with attribution in ordinary Curve EQ state; it adds no automatic normalization or target certification. Individual READMEs do not identify the exact target, so no personal calibration or inferred Harman target is claimed. [Pinned upstream results](https://github.com/jaakkopasanen/AutoEq/tree/7ae0f56d53074872b028649617a22bbb4232feb7/results).

- libebur128 K-weighting filter construction, Jan Kokemüller, copyright 2011, MIT. Rate-derived coefficients in `src/audio/LoudnessMeter.h` follow `ebur128_init_filter`; original notice retained in `licenses/LIBEBUR128-COPYING`. [Original implementation](https://github.com/jiixyj/libebur128/blob/master/ebur128/ebur128.c). AURA's fixed-bin M/S meter is its own implementation and does not include the libebur128 runtime library.

- MIT Media Laboratory KEMAR compact HRIR subset, Copyright 1994 MIT Media Laboratory. Bill Gardner and Keith Martin, *HRTF Measurements of a KEMAR Dummy-Head Microphone*, Technical Report #280 (1994). [Official source](https://sound.media.mit.edu/resources/KEMAR.html). The original permission allows unrestricted research/commercial use with author citation; this is not the SPDX MIT software license. Unchanged `H0e030a.wav`, permission and provenance retained in `third_party/kemar`. AURA decodes and mirrors the documented symmetric pair for the virtual-speaker preset; no independent ear normalization or trimming. Original coefficients remain in AIR1 state.

- r8brain-free-src, commit `cb2abb9977efe2471979b380ed95daa56ab4fdb9`, Aleksey Vaneev, MIT. Unmodified default-backend headers in `third_party/r8brain`; full notice in `licenses/R8BRAIN-LICENSE`. Includes FFT functions Copyright(C) 1996-2001 Takuya OOURA, wrapped and modified by upstream with its original notice retained. Its preinitialized real FFT is also used by the built-in spectral processor. Used by the opt-in production WASAPI fixed capture conversion path; the default route retains ClockBridge.

- JUCE 8.0.15, commit `91ad83ae34a81e0833b1a2b0866f54846370ae53`, Raw Material Software Ltd. Used under AGPLv3, not a commercial subscription. [Source](https://github.com/juce-framework/JUCE/tree/8.0.15). Its full module/dependency notices are reproduced in `licenses/JUCE-LICENSE.md` and individual licence files under `licenses/`.
  Local source repairs to the VST3/LV2 state wrappers, opt-in VST3 restart deferral, bounded stopped-lifecycle notification draining and bundled Lilv are reproduced by `scripts/patch-juce-state.py`, with checked original and modified hashes. Upstream copyright and license headers remain intact; see `docs/PLUGIN_STATE.md` for changes and rollback.
- CLAP 1.2.10, commit `195b42a004144fab0b3cf95e9c067187d15365b7`, Alexandre Bique and contributors, MIT. Full licence in `licenses/CLAP-LICENSE`.
- VST3 SDK bundled by this JUCE commit: Steinberg Media Technologies GmbH, MIT. Full bundled SDK licence in `licenses/VST3-LICENSE.txt`. No VST2 SDK is included.
- LV2/lilv/sratom/sord/serd bundled by JUCE: their ISC notices reproduced under `licenses/`.
- Audio codecs/rendering/compression/font libraries bundled by JUCE: FLAC, Ogg/Vorbis, JPEG, PNG, zlib, HarfBuzz, SheenBidi. Their bundled notices are reproduced under `licenses/`.
- Virtual-driver build source: Microsoft Windows-driver-samples commit `2dc3fd3a0cc84a2933f2194e7ec0871584979071`, Microsoft Public License (MS-PL). Original Microsoft copyright notices and full licence retained by drivers/virtual/prepare.py. Fixed upstream-file hashes and an MS-PL patch/overlays generate the independent driver source; no AGPL application headers or objects are linked into it.

## Distribution scope

The repository ships source, project artwork, notices and the attributed data subsets above. It excludes commercial audio plugins, proprietary driver packages and the ASIO, AU and AAX development kits. The ASIO interface files listed above are included under their own terms.

MSVC and the Microsoft SDK are external prerequisites. WDK and SDK NuGet files for optional driver development are omitted. Names and marks of products used to describe interoperability belong to their owners. No endorsement is claimed.

[Build instructions](docs/BUILDING.md) cover the desktop app and the portable test targets. The [JUCE source changes](docs/PLUGIN_STATE.md) are applied during configuration. Preserve the notices and corresponding source when sharing a build.
