# MIT KEMAR compact HRIR subset

Bill Gardner and Keith Martin, *HRTF Measurements of a KEMAR Dummy-Head
Microphone*, MIT Media Lab Perceptual Computing Technical Report #280, May 1994.
Copyright 1994 MIT Media Laboratory. Full original permission: `LICENSE.txt`.
The dataset permits unrestricted use, including commercial applications, with
author citation. This is a dataset permission, not the MIT software license.

- Official archive: https://sound.media.mit.edu/resources/KEMAR/compact.zip
- Documentation: https://sound.media.mit.edu/resources/KEMAR/hrtfdoc.txt
- FAQ: https://sound.media.mit.edu/resources/KEMAR/KEMAR-FAQ.txt
- Member retained unchanged: `elev0/H0e030a.wav`
- WAV SHA-256: `c70f9f2ac84851bdbd1443ee6256e03513d23e8dc9f0e05cc38a0fddd5737f11`
- Downloaded ZIP SHA-256: `0bcd69f8e8760cf8eacff4a89594ceca7d44fb94f28ecf0bf19970003bbfb3e0`

The same official archive was verified again for three further unchanged
zero-elevation members. Four discrete speaker positions are supported; +/-theta
means each speaker's azimuth, with a total included angle of 2*theta.

| Member | WAV SHA-256 |
| --- | --- |
| `elev0/H0e015a.wav` | `bfb6dcb2b295efbb815e90d1ba4ce659ebf19f2ce2c970dfe5884caf1305d334` |
| `elev0/H0e045a.wav` | `4f4b9dfbc10dbdd18caa1f7c93ede32f37513983ee462f0a0bf66ff4ac6b1871` |
| `elev0/H0e060a.wav` | `7e74dce6af51573be98e198906c9f6a0c44eac7b89af2cc6c6b7ffca7e61fc49` |

`KemarAnglesData.h` adds their exact interleaved integers. The original 30-degree
header/WAV and default asset remain unchanged. No angle interpolation, loudness
fitting, onset trimming or independent channel normalization is applied.
Direction-dependent gain and worst-case row sums differ; the -6 dB preset level
is not a universal clipping guarantee for any of these assets.

The current official ZIP contains WAV containers, unlike the historical raw
big-endian `.dat` files described in the report. This member is stereo PCM16
little endian, 44100 Hz, 128 samples per ear. Channel 0 is the left ear and
channel 1 the right ear for a source 30 degrees **right**, at zero elevation.
Compact pairs are symmetric small-left-pinna derived data, speaker inverse
filtered and cropped by the original authors. They retain interaural delay.

`Kemar30Data.h` embeds the exact signed integers, generated and checked against
this WAV by `python scripts/verify-kemar.py` (`--write` regenerates the header).
AURA decodes `/32768` and mirrors the pair for a left source. Its output-first
matrix LL/LR/RL/RR is ipsilateral/contralateral/contralateral/ipsilateral.
No independent trimming or normalization is applied. The original asset is
embedded in ordinary AIR1 session state; rate conversion uses existing IR SRC.
The preset's editable -6 dB branch level and master limiter are separate from
these coefficients. -6 dB is a listening starting point, not a peak bound.

Generic artificial-head responses are not personal HRTFs, headphone correction,
room recordings, acoustic calibration, or an externalization guarantee.
