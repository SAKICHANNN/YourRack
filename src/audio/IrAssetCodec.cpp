#include "IrAssetCodec.h"
#include "SampleRates.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>
#include <utility>

namespace aura
{
namespace
{
using Bytes = std::span<const std::uint8_t>;
using Digest = IrAssetCodec::Digest;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559
              && std::numeric_limits<float>::digits == 24);
constexpr std::array<std::uint8_t, 4> airMagic{{'A', 'I', 'R', '1'}};

bool fail(std::string& error, const char* reason)
{
    // All fixed diagnostics fit the current MSVC/libstdc++ small-string storage.
    error = reason;
    return false;
}

std::uint16_t le16(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint16_t>(std::uint16_t{p[0]} | (std::uint16_t{p[1]} << 8));
}
std::uint32_t le32(const std::uint8_t* p) noexcept
{
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8)
           | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[3]} << 24);
}
void putLe32(std::uint8_t* p, std::uint32_t value) noexcept
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}
bool fourcc(const std::uint8_t* p, const char* id) noexcept
{
    return std::memcmp(p, id, 4) == 0;
}
bool supportedRate(std::uint32_t rate) noexcept
{
    return supportedAudioSampleRate(rate);
}

// Private SHA-256 for bounded AIR1 records, following FIPS 180-4 sections
// 4.2.2/5/6.2. No generic cryptographic API or allocation is exposed.
class Sha256
{
public:
    void update(Bytes input) noexcept
    {
        byteCount += static_cast<std::uint64_t>(input.size());
        while (!input.empty())
        {
            if (used == 0 && input.size() >= block.size())
            {
                compress(input.data());
                input = input.subspan(block.size());
                continue;
            }
            const auto count = std::min(block.size() - used, input.size());
            std::memcpy(block.data() + used, input.data(), count);
            used += count;
            input = input.subspan(count);
            if (used == block.size())
            {
                compress(block.data());
                used = 0;
            }
        }
    }

    Digest finish() noexcept
    {
        const auto bitCount = byteCount * 8;
        block[used++] = 0x80;
        if (used > 56)
        {
            std::fill(block.begin() + static_cast<std::ptrdiff_t>(used), block.end(), std::uint8_t{0});
            compress(block.data());
            used = 0;
        }
        std::fill(block.begin() + static_cast<std::ptrdiff_t>(used), block.begin() + 56, std::uint8_t{0});
        for (unsigned i = 0; i < 8; ++i)
            block[56 + i] = static_cast<std::uint8_t>(bitCount >> (56 - 8 * i));
        compress(block.data());
        Digest result{};
        for (std::size_t word = 0; word < state.size(); ++word)
            for (unsigned byte = 0; byte < 4; ++byte)
                result[word * 4 + byte] = static_cast<std::uint8_t>(state[word] >> (24 - 8 * byte));
        return result;
    }

private:
    void compress(const std::uint8_t* data) noexcept
    {
        static constexpr std::array<std::uint32_t, 64> constants{{
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        }};
        std::array<std::uint32_t, 64> words{};
        for (std::size_t i = 0; i < 16; ++i)
        {
            const auto* p = data + i * 4;
            words[i] = (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16)
                       | (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
        }
        for (std::size_t i = 16; i < words.size(); ++i)
        {
            const auto a = words[i - 15], b = words[i - 2];
            const auto small0 = std::rotr(a, 7) ^ std::rotr(a, 18) ^ (a >> 3);
            const auto small1 = std::rotr(b, 17) ^ std::rotr(b, 19) ^ (b >> 10);
            words[i] = words[i - 16] + small0 + words[i - 7] + small1;
        }
        auto a = state[0], b = state[1], c = state[2], d = state[3];
        auto e = state[4], f = state[5], g = state[6], h = state[7];
        for (std::size_t i = 0; i < words.size(); ++i)
        {
            const auto big1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto choice = (e & f) ^ (~e & g);
            const auto t1 = h + big1 + choice + constants[i] + words[i];
            const auto big0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto majority = (a & b) ^ (a & c) ^ (b & c);
            const auto t2 = big0 + majority;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }

    std::array<std::uint32_t, 8> state{{
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    }};
    std::array<std::uint8_t, 64> block{};
    std::size_t used = 0;
    std::uint64_t byteCount = 0;
};

Digest hash(Bytes bytes) noexcept
{
    Sha256 sha;
    sha.update(bytes);
    return sha.finish();
}

bool utf8(std::string_view text) noexcept
{
    if (text.size() > IrAssetCodec::maxMetadataBytes)
        return false;
    for (std::size_t i = 0; i < text.size();)
    {
        const auto lead = static_cast<std::uint8_t>(text[i]);
        if (lead == 0)
            return false;
        if (lead <= 0x7f)
        {
            ++i;
            continue;
        }
        unsigned count = 0;
        std::uint32_t value = 0, minimum = 0;
        if (lead >= 0xc2 && lead <= 0xdf) { count = 1; value = lead & 0x1fu; minimum = 0x80; }
        else if (lead >= 0xe0 && lead <= 0xef) { count = 2; value = lead & 0x0fu; minimum = 0x800; }
        else if (lead >= 0xf0 && lead <= 0xf4) { count = 3; value = lead & 0x07u; minimum = 0x10000; }
        else return false;
        if (count > text.size() - i - 1)
            return false;
        for (unsigned byte = 1; byte <= count; ++byte)
        {
            const auto next = static_cast<std::uint8_t>(text[i + byte]);
            if ((next & 0xc0u) != 0x80u)
                return false;
            value = (value << 6) | (next & 0x3fu);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
        i += count + 1;
    }
    return true;
}

bool validMetadata(const IrAsset::Metadata& metadata, std::string& error)
{
    return (utf8(metadata.title) && utf8(metadata.provenance) && utf8(metadata.license))
           || fail(error, "IR metadata");
}
bool validContent(const IrAsset& asset, std::string& error)
{
    if (!supportedRate(asset.sourceRate))
        return fail(error, "IR rate");
    const auto length = asset.matrix[0].size();
    if (length == 0 || length > MatrixConvolver::maxIrSamples)
        return fail(error, "IR length");
    for (const auto& path : asset.matrix)
    {
        if (path.size() != length)
            return fail(error, "IR shape");
        for (const auto sample : path)
            if (!std::isfinite(sample))
                return fail(error, "IR sample");
    }
    return true;
}

Digest contentIdentity(const IrAsset& asset) noexcept
{
    std::array<std::uint8_t, 12> header{};
    std::copy(airMagic.begin(), airMagic.end(), header.begin());
    putLe32(header.data() + 4, asset.sourceRate);
    putLe32(header.data() + 8, static_cast<std::uint32_t>(asset.matrix[0].size()));
    Sha256 sha;
    sha.update(header);
    std::array<std::uint8_t, 4096> buffer{};
    for (const auto& path : asset.matrix)
    {
        for (std::size_t first = 0; first < path.size();)
        {
            const auto count = std::min(buffer.size() / 4, path.size() - first);
            for (std::size_t i = 0; i < count; ++i)
                putLe32(buffer.data() + i * 4, std::bit_cast<std::uint32_t>(path[first + i]));
            sha.update(Bytes(buffer.data(), count * 4));
            first += count;
        }
    }
    return sha.finish();
}

struct WaveView
{
    std::uint32_t rate = 0;
    std::uint16_t channels = 0, bits = 0, validBits = 0, blockAlign = 0;
    bool floating = false;
    std::size_t frames = 0;
    Bytes data;
};

enum class WaveChannels { matrix, stereo, independent, mono };

bool parseFormat(Bytes fmt, WaveChannels channels, WaveView& view, std::string& error)
{
    if (fmt.size() < 16)
        return fail(error, "WAV fmt");
    const auto tag = le16(fmt.data());
    view.channels = le16(fmt.data() + 2);
    view.rate = le32(fmt.data() + 4);
    const auto byteRate = le32(fmt.data() + 8);
    view.blockAlign = le16(fmt.data() + 12);
    view.bits = le16(fmt.data() + 14);
    view.validBits = view.bits;
    if ((channels == WaveChannels::matrix && view.channels != 4)
        || (channels == WaveChannels::stereo && view.channels != 2)
        || (channels == WaveChannels::mono && view.channels != 1)
        || (channels == WaveChannels::independent && view.channels != 1 && view.channels != 2))
        return fail(error, "WAV channels");
    if (!supportedRate(view.rate))
        return fail(error, "WAV rate");

    if (tag == 1 || tag == 3)
    {
        if (fmt.size() != 16 && (fmt.size() != 18 || le16(fmt.data() + 16) != 0))
            return fail(error, "WAV fmt");
        view.floating = tag == 3;
    }
    else if (tag == 0xfffe)
    {
        if (fmt.size() != 40 || le16(fmt.data() + 16) != 22)
            return fail(error, "WAV fmt");
        view.validBits = le16(fmt.data() + 18);
        const auto mask = le32(fmt.data() + 20);
        if (mask != 0 && std::popcount(mask) != view.channels)
            return fail(error, "WAV mask");
        static constexpr std::array<std::uint8_t, 16> pcmGuid{{
            1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71
        }};
        static constexpr std::array<std::uint8_t, 16> floatGuid{{
            3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71
        }};
        if (std::equal(pcmGuid.begin(), pcmGuid.end(), fmt.begin() + 24))
            view.floating = false;
        else if (std::equal(floatGuid.begin(), floatGuid.end(), fmt.begin() + 24))
            view.floating = true;
        else
            return fail(error, "WAV subtype");
    }
    else
        return fail(error, "WAV encoding");

    if (view.floating)
    {
        if (view.bits != 32 || view.validBits != 32)
            return fail(error, "WAV bits");
    }
    else if ((view.bits != 16 && view.bits != 24 && view.bits != 32)
             || view.validBits == 0 || view.validBits > view.bits)
        return fail(error, "WAV bits");
    const auto alignment = std::uint64_t{view.channels} * (view.bits / 8);
    if (view.blockAlign != alignment || byteRate != std::uint64_t{view.rate} * alignment)
        return fail(error, "WAV alignment");
    return true;
}

bool parseWave(Bytes wav, WaveChannels channels, WaveView& view, std::string& error)
{
    if (wav.size() < 12 || wav.size() > IrAssetCodec::maxBytes)
        return fail(error, "WAV size");
    if (!fourcc(wav.data(), "RIFF") || !fourcc(wav.data() + 8, "WAVE"))
        return fail(error, "WAV header");
    if (std::uint64_t{le32(wav.data() + 4)} + 8 != wav.size())
        return fail(error, "WAV RIFF");
    bool hasFmt = false, hasData = false, hasFact = false;
    std::uint32_t factFrames = 0;
    for (std::size_t position = 12; position < wav.size();)
    {
        if (wav.size() - position < 8)
            return fail(error, "WAV chunk");
        const auto size = static_cast<std::size_t>(le32(wav.data() + position + 4));
        const auto payload = position + 8;
        if (size > wav.size() - payload)
            return fail(error, "WAV chunk");
        const auto end = payload + size;
        if ((size & 1) != 0 && end == wav.size())
            return fail(error, "WAV padding");
        const auto chunk = wav.subspan(payload, size);
        if (fourcc(wav.data() + position, "fmt "))
        {
            if (hasFmt)
                return fail(error, "WAV duplicate");
            if (!parseFormat(chunk, channels, view, error))
                return false;
            hasFmt = true;
        }
        else if (fourcc(wav.data() + position, "data"))
        {
            if (hasData)
                return fail(error, "WAV duplicate");
            if (!hasFmt)
                return fail(error, "WAV order");
            view.data = chunk;
            hasData = true;
        }
        else if (fourcc(wav.data() + position, "fact"))
        {
            if (hasFact)
                return fail(error, "WAV duplicate");
            if (size < 4)
                return fail(error, "WAV fact");
            factFrames = le32(chunk.data());
            hasFact = true;
        }
        // Unknown chunks are opaque, bounded, and include their odd-byte pad.
        // Scan to exact RIFF end even after data, so late duplicates cannot hide.
        position = end + (size & 1);
    }
    if (!hasFmt || !hasData)
        return fail(error, "WAV missing");
    if (view.data.size() % view.blockAlign != 0)
        return fail(error, "WAV alignment");
    view.frames = view.data.size() / view.blockAlign;
    if (view.frames == 0 || view.frames > MatrixConvolver::maxIrSamples)
        return fail(error, "WAV length");
    if (hasFact && factFrames != view.frames)
        return fail(error, "WAV fact");
    return true;
}

bool sample(const std::uint8_t* bytes, const WaveView& view, float& value, std::string& error)
{
    if (view.floating)
    {
        value = std::bit_cast<float>(le32(bytes));
        return std::isfinite(value) || fail(error, "WAV sample");
    }
    std::uint32_t container = 0;
    for (unsigned byte = 0; byte < static_cast<unsigned>(view.bits / 8); ++byte)
        container |= std::uint32_t{bytes[byte]} << (8 * byte);
    const auto padding = static_cast<unsigned>(view.bits - view.validBits);
    if (padding != 0 && (container & ((std::uint64_t{1} << padding) - 1)) != 0)
        return fail(error, "WAV padding");
    // Signed container division is valid for left-aligned reduced precision;
    // do not shift negative signed values or shift a uint32_t by 32.
    auto signedValue = static_cast<std::int64_t>(container);
    if ((container & (std::uint32_t{1} << (view.bits - 1))) != 0)
        signedValue -= std::int64_t{1} << view.bits;
    value = static_cast<float>(std::ldexp(static_cast<double>(signedValue), 1 - static_cast<int>(view.bits)));
    return true;
}

void allocateMatrix(IrAsset& asset, std::size_t frames)
{
    for (auto& path : asset.matrix)
        path.resize(frames);
}
bool decodeWave(const WaveView& view, IrAsset& asset, std::size_t sourceColumn, std::string& error)
{
    const auto bytesPerSample = static_cast<std::size_t>(view.bits / 8);
    for (std::size_t frame = 0; frame < view.frames; ++frame)
        for (std::size_t channel = 0; channel < view.channels; ++channel)
        {
            const auto path = view.channels == 4 ? channel : channel * 2 + sourceColumn;
            if (!sample(view.data.data() + frame * view.blockAlign + channel * bytesPerSample,
                        view, asset.matrix[path][frame], error))
                return false;
        }
    return true;
}
} // namespace

bool IrAssetCodec::importIndependentWav(Bytes wav, const IrAsset::Metadata& metadata,
                                       IrAsset& output, std::string& error)
{
    error.clear();
    try
    {
        WaveView view;
        if (!validMetadata(metadata, error) || !parseWave(wav, WaveChannels::independent, view, error))
            return false;
        IrAsset candidate;
        candidate.sourceRate = view.rate;
        candidate.metadata = metadata;
        // Value initialization leaves both crosspaths as positive zero.
        allocateMatrix(candidate, view.frames);
        const auto bytesPerSample = static_cast<std::size_t>(view.bits / 8);
        for (std::size_t frame = 0; frame < view.frames; ++frame)
        {
            const auto* bytes = view.data.data() + frame * view.blockAlign;
            if (!sample(bytes, view, candidate.matrix[0][frame], error))
                return false;
            if (view.channels == 1)
                candidate.matrix[3][frame] = candidate.matrix[0][frame];
            else if (!sample(bytes + bytesPerSample, view, candidate.matrix[3][frame], error))
                return false;
        }
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::importIndependentPair(Bytes leftMono, Bytes rightMono,
                                        const IrAsset::Metadata& metadata,
                                        IrAsset& output, std::string& error)
{
    error.clear();
    try
    {
        WaveView leftView, rightView;
        if (!validMetadata(metadata, error) || !parseWave(leftMono, WaveChannels::mono, leftView, error)
            || !parseWave(rightMono, WaveChannels::mono, rightView, error))
            return false;
        if (leftView.rate != rightView.rate || leftView.frames != rightView.frames)
            return fail(error, "WAV pair");
        IrAsset candidate;
        candidate.sourceRate = leftView.rate;
        candidate.metadata = metadata;
        // Equal-length independent corrections retain their authored delays and
        // levels. No source-column interpretation or crosspath is introduced.
        allocateMatrix(candidate, leftView.frames);
        for (std::size_t frame = 0; frame < leftView.frames; ++frame)
        {
            if (!sample(leftView.data.data() + frame * leftView.blockAlign, leftView,
                        candidate.matrix[0][frame], error)
                || !sample(rightView.data.data() + frame * rightView.blockAlign, rightView,
                           candidate.matrix[3][frame], error))
                return false;
        }
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::importMatrixWav(Bytes wav, const IrAsset::Metadata& metadata,
                                  IrAsset& output, std::string& error)
{
    error.clear();
    try
    {
        WaveView view;
        if (!validMetadata(metadata, error) || !parseWave(wav, WaveChannels::matrix, view, error))
            return false;
        IrAsset candidate;
        candidate.sourceRate = view.rate;
        candidate.metadata = metadata;
        allocateMatrix(candidate, view.frames);
        if (!decodeWave(view, candidate, 0, error))
            return false;
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::importStereoPair(Bytes left, Bytes right, const IrAsset::Metadata& metadata,
                                   IrAsset& output, std::string& error)
{
    error.clear();
    try
    {
        WaveView leftView, rightView;
        if (!validMetadata(metadata, error) || !parseWave(left, WaveChannels::stereo, leftView, error)
            || !parseWave(right, WaveChannels::stereo, rightView, error))
            return false;
        if (leftView.rate != rightView.rate || leftView.frames != rightView.frames)
            return fail(error, "WAV pair");
        IrAsset candidate;
        candidate.sourceRate = leftView.rate;
        candidate.metadata = metadata;
        allocateMatrix(candidate, leftView.frames);
        if (!decodeWave(leftView, candidate, 0, error) || !decodeWave(rightView, candidate, 1, error))
            return false;
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::identity(const IrAsset& asset, Digest& digest, std::string& error)
{
    error.clear();
    digest.fill(0);
    try
    {
        if (!validContent(asset, error))
            return false;
        digest = contentIdentity(asset);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::encode(const IrAsset& asset, std::vector<std::uint8_t>& bytes, std::string& error)
{
    error.clear();
    bytes.clear();
    try
    {
        if (!validContent(asset, error) || !validMetadata(asset.metadata, error))
            return false;
        const std::array<std::string_view, 3> text{{
            asset.metadata.title, asset.metadata.provenance, asset.metadata.license
        }};
        const auto canonicalSize = std::size_t{12} + asset.matrix[0].size() * 16;
        const auto wireSize = canonicalSize + 76 + text[0].size() + text[1].size() + text[2].size();
        if (wireSize > maxBytes)
            return fail(error, "AIR size");
        std::vector<std::uint8_t> candidate(wireSize);
        std::copy(airMagic.begin(), airMagic.end(), candidate.begin());
        putLe32(candidate.data() + 4, asset.sourceRate);
        putLe32(candidate.data() + 8, static_cast<std::uint32_t>(asset.matrix[0].size()));
        std::size_t position = 12;
        for (const auto& path : asset.matrix)
            for (const auto value : path)
            {
                putLe32(candidate.data() + position, std::bit_cast<std::uint32_t>(value));
                position += 4;
            }
        const auto content = hash(Bytes(candidate.data(), canonicalSize));
        std::copy(content.begin(), content.end(), candidate.data() + canonicalSize);
        position = canonicalSize + 44;
        for (std::size_t field = 0; field < text.size(); ++field)
        {
            putLe32(candidate.data() + canonicalSize + 32 + field * 4,
                    static_cast<std::uint32_t>(text[field].size()));
            if (!text[field].empty())
                std::memcpy(candidate.data() + position, text[field].data(), text[field].size());
            position += text[field].size();
        }
        const auto record = hash(Bytes(candidate.data(), wireSize - 32));
        std::copy(record.begin(), record.end(), candidate.data() + wireSize - 32);
        bytes = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}

bool IrAssetCodec::decode(Bytes bytes, IrAsset& output, std::string& error)
{
    error.clear();
    try
    {
        if (bytes.size() < 88 || bytes.size() > maxBytes)
            return fail(error, "AIR size");
        if (!std::equal(airMagic.begin(), airMagic.end(), bytes.begin()))
            return fail(error, "AIR version");
        const auto rate = le32(bytes.data() + 4);
        const auto length = static_cast<std::size_t>(le32(bytes.data() + 8));
        if (!supportedRate(rate))
            return fail(error, "IR rate");
        if (length == 0 || length > MatrixConvolver::maxIrSamples)
            return fail(error, "IR length");
        const auto canonicalSize = std::size_t{12} + length * 16;
        if (bytes.size() < canonicalSize + 76)
            return fail(error, "AIR size");
        std::array<std::size_t, 3> textLengths{};
        auto expectedSize = canonicalSize + 76;
        for (std::size_t field = 0; field < textLengths.size(); ++field)
        {
            textLengths[field] = le32(bytes.data() + canonicalSize + 32 + field * 4);
            if (textLengths[field] > maxMetadataBytes)
                return fail(error, "AIR metadata");
            expectedSize += textLengths[field];
        }
        // No ignored suffix, extension, or second record: AIR1 consumes exactly.
        if (bytes.size() != expectedSize)
            return fail(error, "AIR size");
        const auto content = hash(bytes.first(canonicalSize));
        if (!std::equal(content.begin(), content.end(), bytes.begin() + static_cast<std::ptrdiff_t>(canonicalSize)))
            return fail(error, "AIR content");
        const auto record = hash(bytes.first(bytes.size() - 32));
        if (!std::equal(record.begin(), record.end(), bytes.end() - 32))
            return fail(error, "AIR record");

        std::array<std::string_view, 3> text{};
        std::size_t position = canonicalSize + 44;
        for (std::size_t field = 0; field < text.size(); ++field)
        {
            text[field] = std::string_view(reinterpret_cast<const char*>(bytes.data() + position), textLengths[field]);
            if (!utf8(text[field]))
                return fail(error, "AIR metadata");
            position += textLengths[field];
        }
        // Check sample semantics even when both supplied checksums are valid.
        for (position = 12; position < canonicalSize; position += 4)
            if (!std::isfinite(std::bit_cast<float>(le32(bytes.data() + position))))
                return fail(error, "AIR sample");

        IrAsset candidate;
        candidate.sourceRate = rate;
        candidate.metadata.title.assign(text[0]);
        candidate.metadata.provenance.assign(text[1]);
        candidate.metadata.license.assign(text[2]);
        allocateMatrix(candidate, length);
        position = 12;
        for (auto& path : candidate.matrix)
            for (auto& value : path)
            {
                value = std::bit_cast<float>(le32(bytes.data() + position));
                position += 4;
            }
        // All bytes and text views have been consumed before an aliased output
        // can release their original storage. No user output changes on failure.
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail(error, "IR allocation"); }
    catch (...) { return fail(error, "IR codec"); }
}
} // namespace aura
