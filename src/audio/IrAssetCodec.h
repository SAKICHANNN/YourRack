#pragma once

#include "MatrixConvolver.h"
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace aura
{
struct IrAsset
{
    struct Metadata
    {
        std::string title, provenance, license;
    };
    std::uint32_t sourceRate = 0;
    MatrixConvolver::Matrix matrix; // Original decoded float: LL/LR/RL/RR.
    Metadata metadata;
};

// Offline, bounded byte interfaces only: no files, devices, GUI, or SRC.
// AIR1 embeds the original decoded floats, not the original WAV container.
// PCM32 rounds to binary32; finite float32 bits (including -0) are retained.
// SHA-256 identifies content and detects record damage; it does not authenticate
// provenance or license metadata. A caller must retain unsupported state bytes.
class IrAssetCodec
{
public:
    using Digest = std::array<std::uint8_t, 32>;
    static constexpr std::size_t maxBytes = 8 * 1024 * 1024;
    static constexpr std::size_t maxMetadataBytes = 4096;

    // Explicit declarations, never inferred from a speaker mask or filename.
    // importIndependentWav: mono duplicates channel 0 to LL/RR; stereo maps
    // channel 0 to LL and channel 1 to RR. LR/RL are positive zero. Original
    // decoded samples are retained without normalization, trimming, or crossfeed.
    // importIndependentPair: two mono WAVs map left to LL and right to RR;
    // LR/RL are positive zero. Both require the same original rate and length.
    // importMatrixWav: four file channels are LL/LR/RL/RR.
    // importStereoPair: left-source channels are LL/RL; right-source are LR/RR.
    // Each WAV is independently bounded by maxBytes; pairs require equal rate/N.
    // Import/decode publish only complete candidates. Failure preserves output;
    // metadata may refer to output.metadata, and decode bytes may alias output.
    static bool importIndependentWav(std::span<const std::uint8_t> wav,
                                     const IrAsset::Metadata& metadata,
                                     IrAsset& output, std::string& error);
    static bool importIndependentPair(std::span<const std::uint8_t> leftMono,
                                      std::span<const std::uint8_t> rightMono,
                                      const IrAsset::Metadata& metadata,
                                      IrAsset& output, std::string& error);
    static bool importMatrixWav(std::span<const std::uint8_t> wav,
                                const IrAsset::Metadata& metadata,
                                IrAsset& output, std::string& error);
    static bool importStereoPair(std::span<const std::uint8_t> left,
                                 std::span<const std::uint8_t> right,
                                 const IrAsset::Metadata& metadata,
                                 IrAsset& output, std::string& error);

    // AIR1 canonical prefix: magic/rate/N, then LE binary32 path-major samples.
    // Content hash excludes all metadata; record hash binds the complete wire.
    // Unknown versions, suffixes, malformed text, and either bad hash reject.
    // encode fresh-clears bytes, including on failure; it never reuses old state.
    static bool encode(const IrAsset&, std::vector<std::uint8_t>& bytes, std::string& error);
    static bool decode(std::span<const std::uint8_t> bytes, IrAsset& output, std::string& error);

    // Only rate/matrix are validated: metadata is outside content identity.
    // No allocation is needed to hash the bounded canonical content. Failure
    // clears digest; error is fresh for every operation. Single-owner use only.
    static bool identity(const IrAsset&, Digest&, std::string& error);
};
} // namespace aura
