# Pinned AutoEq headphone correction subset

These twelve profiles are an offline subset of the official
[AutoEq recommended results](https://github.com/jaakkopasanen/AutoEq/blob/7ae0f56d53074872b028649617a22bbb4232feb7/results/README.md),
pinned to commit `7ae0f56d53074872b028649617a22bbb4232feb7` after a read-only
GitHub HEAD API lookup. Model spelling, impedance and earpad variants follow
that index exactly. Measurement credit is oratory1990, except the explicitly
named Beyerdynamic DT 770 Pro (80 Ohm), measured by crinacle.

AutoEq is copyright (c) 2018-2022 Jaakko Pasanen and distributed under the
MIT License. The complete original license is retained in
[`../../licenses/AUTOEQ-LICENSE`](../../licenses/AUTOEQ-LICENSE).

`profiles/*.txt` retain the original upstream GraphicEQ bytes.
`profiles/*.README.md` retain each small upstream model README for attribution
and inspection. `manifest.json` records the pinned raw URLs, SHA-256 hashes,
measurement source/context, exact recommended-index entry and target status.
The per-model READMEs do not identify the precise target. The catalog therefore
labels it **AutoEq仓库预计算目标（见来源）**; it does not infer a Harman target,
certification or individualized calibration from repository-wide examples.

The C++ catalog in `src/audio/HeadphoneProfiles.cpp` embeds the original
GraphicEQ text with attribution comments. Loading a profile parses those
points into the existing Curve EQ. Source gains already present in the
upstream file are retained; the adapter adds no response normalization, hidden
trim or inferred preamp. The README's parametric and ten-band examples are
different exports and are not substituted for the GraphicEQ curve.

Minimum and linear phase choices use the same magnitude points and the host's
existing respective FIR design. These are not downloaded AutoEq impulse
responses, a new audio engine, a measurement of the user's physical headphone,
or a promise of perceptual preference. Existing preparation/quality refusal
applies to each selected curve; catalog membership is not a preparation result.

To reproduce the embedded table offline with Python 3.10 or newer, run:

```text
python scripts/fetch-headphone-profiles.py
```

The script verifies retained raw-file hashes before generation. Its explicit
`--fetch` option retrieves only this same pinned source, per-model READMEs,
project/recommended documentation and license; it never tracks a moving branch.
It downloads no measurements, images, CSVs, impulses or full repository. The
application itself performs no network access or external-file loading for
these profiles.

The retained per-model READMEs are unmodified source records. Their graph-image
references refer to upstream PNG files that are not included in this text-only
subset. Use each manifest `readme_url` for the complete original online page;
these graphs are not needed by the application or the offline correction data.
