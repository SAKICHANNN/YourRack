#pragma once
#include <array>
#include <algorithm>
#include <cstdint>

namespace aura::transport
{
// Explicitly enabled diagnostic. One capture writer, read only after join.
// Stage raw PCM before smoothing, commit only after successful publication.
// No allocation, I/O, locks, clock decisions or signal modification here.
struct CaptureRecoveryPcm
{
    static constexpr uint32_t beforeCapacity = 2048, afterCapacity = 8192,
        maximumPacket = 8192, packetCapacity = 64;
    using Before = std::array<std::array<float, beforeCapacity>, 2>;
    using Samples = std::array<std::array<float, afterCapacity>, 2>;
    struct Packet
    {
        uint64_t position = 0, deviceQpc100ns = 0;
        uint32_t frames = 0, flags = 0, missingFrames = 0, offset = 0, storedFrames = 0;
        bool timestampValid = false;
    };
    Before before{};
    Samples raw{}, concealed{}, firstGap{};
    std::array<Packet, packetCapacity> packets{};
    uint64_t expectedPosition = 0, devicePosition = 0;
    uint32_t beforeFrames = 0, afterFrames = 0, firstGapFrames = 0, packetCount = 0;
    bool present = false, anchored = false, metadataTruncated = false, sourceIncomplete = false;

    bool complete() const noexcept { return afterFrames == afterCapacity; }
    bool stage(const float* const channels[2], uint32_t count) noexcept
    {
        stagedFrames = 0;
        if (complete() || !count) return false;
        if (count > maximumPacket || !channels || !channels[0] || !channels[1])
        { sourceIncomplete = true; return false; }
        for (int c = 0; c < 2; ++c) std::copy_n(channels[c], count, staged[c].data());
        stagedFrames = count; return true;
    }
    void discard() noexcept { stagedFrames = 0; }
    bool commit(const float* const processed[2], uint32_t count, bool recovery,
                uint64_t expected, bool hasAnchor, Packet packet,
                const float* const gap[2]) noexcept
    {
        if (!count || stagedFrames != count || !processed || !processed[0] || !processed[1]
            || packet.frames != count || packet.missingFrames > maximumPacket
            || (packet.missingFrames && (!gap || !gap[0] || !gap[1])))
        { if (count && !complete()) sourceIncomplete = true; discard(); return false; }
        if (recovery && !present)
        {
            beforeFrames = uint32_t(std::min<uint64_t>(previousFrames, beforeCapacity));
            for (int c = 0; c < 2; ++c)
                for (uint32_t i = 0; i < beforeFrames; ++i)
                    before[c][i] = previous[c][(previousFrames - beforeFrames + i) % beforeCapacity];
            expectedPosition = expected; devicePosition = packet.position; anchored = hasAnchor;
            firstGapFrames = packet.missingFrames;
            if (firstGapFrames)
                for (int c = 0; c < 2; ++c) std::copy_n(gap[c], firstGapFrames, firstGap[c].data());
            present = true;
        }
        if (present)
        {
            const auto stored = std::min(count, afterCapacity - afterFrames);
            if (stored)
            {
                packet.offset = afterFrames; packet.storedFrames = stored;
                if (packetCount < packetCapacity) packets[packetCount++] = packet;
                else metadataTruncated = true;
                for (int c = 0; c < 2; ++c)
                {
                    std::copy_n(staged[c].data(), stored, raw[c].data() + afterFrames);
                    std::copy_n(processed[c], stored, concealed[c].data() + afterFrames);
                }
                afterFrames += stored;
            }
        }
        else
        {
            for (uint32_t i = 0; i < count; ++i)
                for (int c = 0; c < 2; ++c) previous[c][(previousFrames + i) % beforeCapacity] = staged[c][i];
            previousFrames += count;
        }
        discard(); return true;
    }
private:
    Before previous{};
    Samples staged{};
    uint64_t previousFrames = 0;
    uint32_t stagedFrames = 0;
};
}
