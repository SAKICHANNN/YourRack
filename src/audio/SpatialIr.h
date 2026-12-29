#pragma once
#include "IrAssetCodec.h"
#include <array>

namespace aura
{
enum class SpatialScene { crossfeed, earlyRoom };
// Offline original synthetic responses. No HRTF, measured room, named-speaker
// model, device or OS dependency. The original 48 kHz matrix is embedded in AIR1.
IrAsset makeSpatialIr(SpatialScene);

// MIT KEMAR compact small-pinna HRIR: virtual stereo speakers at +/-30 degrees,
// horizontal plane. Original 44.1 kHz PCM16 coefficients decoded /32768, with
// no gain normalization or independent onset trimming. The measured right pair
// is mirrored for the left source. Generic head model, not room/headphone EQ.
// Offline construction; use the existing Matrix IR owner for prepare/SRC/state.
IrAsset makeKemarStereoIr();

inline constexpr std::array<int, 4> kemarSpeakerAngles{15, 30, 45, 60};
// Exact retained MIT compact horizontal-plane measurements; no interpolation,
// normalization or onset trimming. Left/right speakers are at -angle/+angle,
// so their total included angle is twice this value. Offline, stopped owner.
// Failure preserves output; error is fresh and must not alias output metadata.
// The 30-degree overload retains the original no-argument asset byte-for-byte.
bool makeKemarStereoIr(int angle, IrAsset& output, std::string& error);
// Recognize only the exact 44.1 kHz, four-path measured coefficients. Ignores
// title/provenance/file names; returns 0 for any modified or unknown response.
int recallKemarSpeakerAngle(const IrAsset&) noexcept;

// Offline first-order rectangular floorplan model, with dimensions in metres.
// Sources are centered at y=1 m; the listener is centered distance metres behind
// them, with point receivers at x +/- 0.09 m. All points need 0.2 m wall margins.
// Individual ranges do not guarantee a valid combination (e.g. a wide speaker
// spacing in a narrow room). Absorption is an ENERGY loss on each reflection;
// reflectionAmount is a separate artistic pressure-amplitude multiplier.
struct RoomSceneConfig
{
    double widthMetres = 4.5;             // 3..10
    double depthMetres = 6.0;             // 3..12
    double listenerDistanceMetres = 2.0;  // 1..4
    double speakerSpacingMetres = 1.8;    // 0.8..3
    double wallAbsorption = 0.6;          // 0..1
    double reflectionAmount = 0.12;       // 0..0.3
};

// Original 48 kHz coefficients, never a measured room or HRTF. Removes the
// common nearest-direct propagation delay; relative path delays remain. Direct
// opposite-ear sound is deliberately attenuated/lowpassed as a crossfeed design
// choice, not a head-shadow prediction. A two-tap linear fractional-delay filter
// preserves DC and delay centroid, with frequency-dependent HF attenuation.
// Common matrix gain bounds source-rate row L1 <= 1; SRC can change that bound.
// Publishes only a complete candidate; failure leaves output unchanged. error
// is fresh per call and must not alias output metadata. No files/devices/GUI.
bool makeRoomIr(const RoomSceneConfig&, IrAsset& output, std::string& error);
// Offline edit recall: parse original model metadata and regenerate the complete
// matrix. Only exact matching coefficients/metadata authorize these knob values.
// Imported, modified or unknown model assets return false and preserve output.
bool recallRoomScene(const IrAsset&, RoomSceneConfig& output);
}
