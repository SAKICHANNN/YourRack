#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <audiomediatype.h>
#include <audioenginebaseapo.h>
#include <audioengineextensionapo.h>
#include <cstdint>
#include <propsys.h>

namespace aura::apo
{
// Prototype identity; not registered by the DLL or its test harness.
inline constexpr GUID classId{0x633efb20, 0x501b, 0x4b55, {0xa1, 0xa5, 0x54, 0xf5, 0x13, 0x9c, 0xc1, 0xa7}};
inline constexpr GUID floatFormat{0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
inline constexpr std::uint32_t maxFrames = 16384;
// Read from pAPOSystemEffectsProperties during standard v1/v2 initialization.
// V3 uses this context's CAPX stores, with Volatile > User > Default per key.
// VT_R4 linear attenuation [0,1]; VT_EMPTY or a null store means neutral.
// V3 also accepts a CAPX REG_DWORD (VT_UI4) containing the binary32 bits
// of an INPUT trim from -60 dB to just below unity.
// A new instance is required to adopt changed properties; no store retained in RT.
inline constexpr PROPERTYKEY attenuationProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 1};
inline constexpr GUID propertyStoreContext = attenuationProperty.fmtid;
// Optional 60-byte EQP1 (same parameter state as desktop Parametric EQ).
// VT_BLOB only; absent/VT_EMPTY means flat. No property access from APOProcess.
inline constexpr PROPERTYKEY eqProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 2};
inline constexpr GUID eqEffect{0x2e18a090, 0xcfdb, 0x49eb, {0xb5, 0xa2, 0x45, 0x67, 0x4d, 0x8a, 0x9c, 0x11}};
// Optional 20-byte XFD1 (same parameter state as desktop Crossfeed).
// VT_BLOB only; absent/VT_EMPTY means no feed and unity trim. Active feed requires stereo.
// At feed zero, trim applies uniformly to every admitted channel.
inline constexpr PROPERTYKEY crossfeedProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 3};
inline constexpr GUID crossfeedEffect{0xd95c234e, 0x94c5, 0x4de0, {0x9c, 0x16, 0xb7, 0x43, 0xf3, 0x5b, 0xa9, 0xba}};
// Optional 12-byte STF1/STF2. STF2 reverses channel order.
// VT_EMPTY is neutral. Width changes and swapping require stereo; trim alone
// applies uniformly to all admitted channels. Configuration is immutable.
// Active processing uses the portable kernel's supported internal sample rates.
inline constexpr PROPERTYKEY stereoFieldProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 4};
inline constexpr GUID stereoFieldEffect{0x743b715e, 0xd740, 0x4bb1, {0xba, 0xad, 0xcb, 0x83, 0xe5, 0xaa, 0x2c, 0xfa}};
// Optional exact 12-byte LMP1.
// VT_BLOB enables the shared linked sample-peak limiter; VT_EMPTY disables it.
// Mono is duplicated into its linked pair, then only the first output is used.
// Controls are immutable. Lock prepares ceil(3ms*rate) frames at a supported
// internal rate. GetLatency rounds up to 100ns units: before the first Lock it
// reports the maximum across supported rates (30159 units); a successful Lock
// publishes its actual delay, retained after Unlock until another Lock succeeds.
// With no alignment, absent/RAW is zero. This is algorithm delay, not stream/true-peak qualification.
inline constexpr PROPERTYKEY limiterProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 5};
inline constexpr GUID limiterEffect{0x47f6e205, 0x9886, 0x4d65, {0x85, 0xf2, 0x62, 0x01, 0x8d, 0x78, 0x79, 0x37}};
// Optional exact 32-byte CHN1.
// Nonneutral settings require stereo or an explicit front speaker pair,
// and one of the shared kernel's supported rates.
// RAW/absent is neutral. Settings are captured once; no live property reads.
// GetLatency reports the slowest channel's integer tap plus limiter lookahead,
// rounded upward once to 100ns. Before first Lock it is the supported-rate
// maximum; after Lock/Unlock it retains the last successfully negotiated value.
// Unlike desktop graph PDC, this reports APO traversal, not acoustic alignment.
inline constexpr PROPERTYKEY channelAlignmentProperty{{0x78337292, 0x0eb1, 0x45ba, {0x9d, 0xf9, 0x9a, 0x30, 0xaf, 0xf6, 0x8a, 0x37}}, 6};
inline constexpr GUID channelAlignmentEffect{0x74d389f1, 0x21c4, 0x4d66, {0xaa, 0x2f, 0x68, 0xc5, 0x1e, 0xb4, 0x3e, 0x91}};
// Optional CAPX VT_UI4 stage permutation for exported stereo presets.
// Absent uses the historical ordering. RAW never reads this property.
inline constexpr PROPERTYKEY stageOrderProperty{propertyStoreContext, 7};
// Optional fixed post-processing attenuation, stored as binary32 bits in a CAPX DWORD.
inline constexpr PROPERTYKEY outputAttenuationProperty{propertyStoreContext, 8};
// Scalar attenuation is not AGC, DRC, EQ or loudness correction.
inline constexpr GUID attenuationEffect{0x87772f55, 0xc7c6, 0x4c4b, {0xa0, 0x86, 0x3e, 0xe0, 0xb2, 0xc0, 0xa8, 0x12}};
// Private, versioned initialization for the unregistered prototype tests.
// Empty/base initialization is neutral; system-effects v1/v2 reads the property above.
// V3 reads initial CAPX settings; changes require a new instance. Installation
// and live configuration are outside this unregistered prototype's contract.
struct GainInitialization
{
    APOInitBaseStruct base{sizeof(GainInitialization), classId};
    std::uint32_t version = 1;
    float gain = 1.0f; // Attenuation only: [0, 1], fixed until object destruction.
};
} // namespace aura::apo
