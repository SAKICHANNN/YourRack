#include "SpatialIr.h"
#include "../../third_party/kemar/Kemar30Data.h"
#include "../../third_party/kemar/KemarAnglesData.h"
#include <charconv>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <new>
#include <numbers>
#include <sstream>
#include <utility>
#include <vector>

namespace aura
{
IrAsset makeKemarStereoIr()
{
    IrAsset asset;
    asset.sourceRate = 44100;
    asset.metadata.title = "KEMAR Virtual Stereo Speakers / +/-30 deg";
    asset.metadata.provenance = "Bill Gardner and Keith Martin, HRTF Measurements of a KEMAR Dummy-Head Microphone, MIT Media Lab Technical Report #280 (1994). "
        "https://sound.media.mit.edu/resources/KEMAR/compact.zip; elev0/H0e030a.wav SHA-256 c70f9f2ac84851bdbd1443ee6256e03513d23e8dc9f0e05cc38a0fddd5737f11. "
        "Compact small-left-pinna symmetric, speaker-inverse-filtered 128-tap HRIR at 44100 Hz. "
        "Original interleaved left/right PCM16 decoded /32768 without normalization or trimming. Positive MIT azimuth is right; "
        "right source +30 deg, left source mirrored -30 deg; LL/LR/RL/RR=ipsilateral/contralateral/contralateral/ipsilateral. "
        "Preserves interaural time and level differences. Generic head, no individualized HRTF, headphone equalization or room measurement.";
    asset.metadata.license = "Copyright 1994 MIT Media Laboratory. Unrestricted use with citation of Bill Gardner and Keith Martin, including research/commercial applications. "
        "https://sound.media.mit.edu/resources/KEMAR/README (dataset permission, not SPDX MIT software license).";
    for (auto& path : asset.matrix) path.resize(128);
    for (std::size_t n = 0; n < 128; ++n)
    {
        const float contra = float(kemar::right30[2 * n]) / 32768.0f;
        const float ipsi = float(kemar::right30[2 * n + 1]) / 32768.0f;
        asset.matrix[0][n] = asset.matrix[3][n] = ipsi;
        asset.matrix[1][n] = asset.matrix[2][n] = contra;
    }
    return asset;
}
namespace
{
struct KemarSource
{
    int angle;
    const std::array<std::int16_t, 256>* samples;
    const char* member;
    const char* sha256;
};
constexpr std::array<KemarSource, 4> kemarSources{{
    {15, &kemar::right15, "elev0/H0e015a.wav", "bfb6dcb2b295efbb815e90d1ba4ce659ebf19f2ce2c970dfe5884caf1305d334"},
    {30, &kemar::right30, "elev0/H0e030a.wav", "c70f9f2ac84851bdbd1443ee6256e03513d23e8dc9f0e05cc38a0fddd5737f11"},
    {45, &kemar::right45, "elev0/H0e045a.wav", "4f4b9dfbc10dbdd18caa1f7c93ede32f37513983ee462f0a0bf66ff4ac6b1871"},
    {60, &kemar::right60, "elev0/H0e060a.wav", "7e74dce6af51573be98e198906c9f6a0c44eac7b89af2cc6c6b7ffca7e61fc49"}
}};
}
bool makeKemarStereoIr(int angle, IrAsset& output, std::string& error)
{
    error.clear();
    const auto source = std::find_if(kemarSources.begin(), kemarSources.end(),
        [angle](const auto& entry) { return entry.angle == angle; });
    if (source == kemarSources.end()) { error = "KEMAR angle"; return false; }
    try
    {
        IrAsset candidate;
        if (angle == 30) candidate = makeKemarStereoIr();
        else
        {
            candidate.sourceRate = 44100;
            candidate.metadata.title = "KEMAR Virtual Stereo Speakers / +/-" + std::to_string(angle) + " deg";
            candidate.metadata.provenance = "Bill Gardner and Keith Martin, HRTF Measurements of a KEMAR Dummy-Head Microphone, MIT Media Lab Technical Report #280 (1994). "
                "https://sound.media.mit.edu/resources/KEMAR/compact.zip; " + std::string(source->member)
                + " SHA-256 " + source->sha256 + ". "
                "Compact small-left-pinna symmetric, speaker-inverse-filtered 128-tap HRIR at 44100 Hz. "
                "Original interleaved left/right PCM16 decoded /32768 without normalization or trimming. Positive MIT azimuth is right; "
                "right source +" + std::to_string(angle) + " deg, left source mirrored -" + std::to_string(angle)
                + " deg; LL/LR/RL/RR=ipsilateral/contralateral/contralateral/ipsilateral. "
                "Preserves interaural time and level differences. Generic head, no individualized HRTF, headphone equalization or room measurement.";
            candidate.metadata.license = "Copyright 1994 MIT Media Laboratory. Unrestricted use with citation of Bill Gardner and Keith Martin, including research/commercial applications. "
                "https://sound.media.mit.edu/resources/KEMAR/README (dataset permission, not SPDX MIT software license).";
            for (auto& path : candidate.matrix) path.resize(128);
            for (std::size_t n = 0; n < 128; ++n)
            {
                const float contra = float((*source->samples)[2 * n]) / 32768.0f;
                const float ipsi = float((*source->samples)[2 * n + 1]) / 32768.0f;
                candidate.matrix[0][n] = candidate.matrix[3][n] = ipsi;
                candidate.matrix[1][n] = candidate.matrix[2][n] = contra;
            }
        }
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { error = "KEMAR alloc"; }
    catch (...) { error = "KEMAR asset"; }
    return false;
}
int recallKemarSpeakerAngle(const IrAsset& asset) noexcept
{
    if (asset.sourceRate != 44100) return 0;
    for (const auto& path : asset.matrix) if (path.size() != 128) return 0;
    for (const auto& source : kemarSources)
    {
        bool same = true;
        for (std::size_t n = 0; n < 128 && same; ++n)
        {
            const float contra = float((*source.samples)[2 * n]) / 32768.0f;
            const float ipsi = float((*source.samples)[2 * n + 1]) / 32768.0f;
            const auto exact = [](float actual, float expected) noexcept
            { return std::bit_cast<std::uint32_t>(actual) == std::bit_cast<std::uint32_t>(expected); };
            same = exact(asset.matrix[0][n], ipsi) && exact(asset.matrix[3][n], ipsi)
                && exact(asset.matrix[1][n], contra) && exact(asset.matrix[2][n], contra);
        }
        if (same) return source.angle;
    }
    return 0;
}
namespace
{
// Finite, nonnegative one-pole response, normalized for the authored DC gain.
// Truncation is explicit; no runtime recursive filter or hidden normalization.
std::vector<double> lowpass(double hz, size_t count)
{
    const double pole = std::exp(-2 * std::numbers::pi * hz / 48000.0);
    std::vector<double> taps(count);
    double sum = 0, value = 1;
    for (auto& tap : taps) { tap = value; sum += value; value *= pole; }
    for (auto& tap : taps) tap /= sum;
    return taps;
}
void add(std::vector<float>& destination, const std::vector<double>& taps, size_t offset, double gain)
{
    for (size_t n = 0; n < taps.size(); ++n) destination[offset + n] += float(taps[n] * gain);
}
}
IrAsset makeSpatialIr(SpatialScene scene)
{
    IrAsset asset; asset.sourceRate = 48000;
    asset.metadata.license = "AGPL-3.0-or-later; original AURA generated coefficients";
    const bool crossfeed = scene == SpatialScene::crossfeed;
    for (auto& path : asset.matrix) path.assign(crossfeed ? 512 : 2048, 0);
    if (crossfeed)
    {
        asset.metadata.title = "AURA Gentle Crossfeed / synthetic v1";
        asset.metadata.provenance = "Original synthetic model: direct 0.8; opposite channel 0.2, 700 Hz finite one-pole, 17 samples (0.354 ms) extra delay at 48 kHz. Mono tone is altered; not BS2B, HRTF, room or speaker calibration. Source-rate row L1 <= 1.000001; SRC may change peak bound.";
        asset.matrix[0][0] = asset.matrix[3][0] = .8f;
        const auto taps = lowpass(700, 495);
        add(asset.matrix[1], taps, 17, .2); add(asset.matrix[2], taps, 17, .2);
    }
    else
    {
        asset.metadata.title = "AURA Nearfield Early Room / synthetic v1";
        asset.metadata.provenance = "Original synthetic early-reflection illustration: direct 0.76; same-ear taps at 7.3/11.8/17.1 ms, opposite-ear taps at 8.9/13.2/19.6 ms; gains 0.03/0.025/0.015 each side; finite 2.5 kHz one-pole reflections. No geometric, HRTF, measured-room or late-reverb model. Source-rate row L1 <= 0.900001; SRC may change peak bound.";
        asset.matrix[0][0] = asset.matrix[3][0] = .76f;
        const auto taps = lowpass(2500, 384);
        constexpr double same[]{7.3, 11.8, 17.1}, opposite[]{8.9, 13.2, 19.6}, gains[]{.03, .025, .015};
        for (size_t n = 0; n < 3; ++n)
        {
            const auto nearOffset = size_t(std::lround(same[n] * 48));
            const auto farOffset = size_t(std::lround(opposite[n] * 48));
            add(asset.matrix[0], taps, nearOffset, gains[n]); add(asset.matrix[3], taps, nearOffset, gains[n]);
            add(asset.matrix[1], taps, farOffset, gains[n]); add(asset.matrix[2], taps, farOffset, gains[n]);
        }
    }
    return asset;
}

namespace
{
constexpr double roomRate = 48000.0, soundSpeed = 343.0, earOffset = .09;
constexpr double roomMargin = .2;
constexpr std::size_t roomMaxSourceSamples = 8192;
// 8192 at 48 kHz, including complete SRC filter wings at the largest supported
// 192 kHz rate, fits comfortably under MatrixConvolver::maxIrSamples (131072).
static_assert(roomMaxSourceSamples * 4 + 2048 < MatrixConvolver::maxIrSamples);

bool within(double value, double minimum, double maximum)
{
    return value >= minimum && value <= maximum;
}
struct RoomRay
{
    double distance, amplitude;
    const std::vector<double>* kernel;
};

// A floorplan mirrored across x=0 is computed once per input for the left ear,
// then copied to the right ear. The centered coordinates avoid cancellation in
// mirrored x positions and make LL=RR and LR=RL bit-exact by construction.
std::array<RoomRay, 5> roomRays(const RoomSceneConfig& room, double speakerX,
                              bool oppositeEar, const std::vector<double>& direct,
                              const std::vector<double>& cross,
                              const std::vector<double>& reflection)
{
    const auto distance = [&](double imageX, double imageY)
    {
        return std::hypot(imageX + earOffset, imageY - (1 + room.listenerDistanceMetres));
    };
    const auto nearest = distance(speakerX, 1);
    const auto reflected = room.reflectionAmount * std::sqrt(1 - room.wallAbsorption);
    std::array<RoomRay, 5> rays{{
        {nearest, (oppositeEar ? .25 : 1.0) / nearest, oppositeEar ? &cross : &direct},
        {distance(-room.widthMetres - speakerX, 1), 0, &reflection},
        {distance(room.widthMetres - speakerX, 1), 0, &reflection},
        {distance(speakerX, -1), 0, &reflection},
        {distance(speakerX, 2 * room.depthMetres - 1), 0, &reflection}
    }};
    for (std::size_t i = 1; i < rays.size(); ++i)
        rays[i].amplitude = reflected / rays[i].distance;
    return rays;
}
void addRoomRay(std::vector<double>& path, const RoomRay& ray, double nearestDirect)
{
    if (ray.amplitude == 0) return;
    const auto delay = std::max(0.0, (ray.distance - nearestDirect) * roomRate / soundSpeed);
    const auto offset = static_cast<std::size_t>(std::floor(delay));
    const auto fraction = delay - double(offset);
    // Linear fractional delay: h=[1-f,f]. Both coefficients are nonnegative,
    // sum to one, and have centroid f. No additional common kernel delay.
    for (std::size_t n = 0; n < ray.kernel->size(); ++n)
    {
        const auto value = ray.amplitude * (*ray.kernel)[n];
        path[offset + n] += value * (1 - fraction);
        path[offset + n + 1] += value * fraction;
    }
}
}

bool recallRoomScene(const IrAsset& asset, RoomSceneConfig& output)
{
    try
    {
        if(asset.sourceRate!=48000 || asset.metadata.title!="AURA Geometric Early Room / synthetic v1"
            || asset.metadata.provenance.size()>IrAssetCodec::maxMetadataBytes) return false;
        RoomSceneConfig candidate;
        const std::array<const char*,6> names{"widthMetres=","depthMetres=","listenerDistanceMetres=",
            "speakerSpacingMetres=","wallAbsorption=","reflectionAmount="};
        const std::array<double*,6> values{&candidate.widthMetres,&candidate.depthMetres,&candidate.listenerDistanceMetres,
            &candidate.speakerSpacingMetres,&candidate.wallAbsorption,&candidate.reflectionAmount};
        const auto& text=asset.metadata.provenance;
        for(size_t n=0;n<names.size();++n)
        {
            const auto at=text.find(names[n]); if(at==std::string::npos) return false;
            const auto first=text.data()+at+std::char_traits<char>::length(names[n]);
            const auto parsed=std::from_chars(first,text.data()+text.size(),*values[n]);
            if(parsed.ec!=std::errc{} || parsed.ptr==text.data()+text.size()
                || (*parsed.ptr!=';' && *parsed.ptr!=' ')) return false;
        }
        IrAsset regenerated; std::string error;
        if(!makeRoomIr(candidate,regenerated,error) || regenerated.metadata.title!=asset.metadata.title
            || regenerated.metadata.provenance!=asset.metadata.provenance || regenerated.metadata.license!=asset.metadata.license) return false;
        IrAssetCodec::Digest expected{},actual{};
        if(!IrAssetCodec::identity(regenerated,expected,error) || !IrAssetCodec::identity(asset,actual,error) || expected!=actual) return false;
        output=candidate; return true;
    }
    catch(...) { return false; }
}
bool makeRoomIr(const RoomSceneConfig& room, IrAsset& output, std::string& error)
{
    error.clear();
    const auto fail = [&](const char* reason) { error = reason; return false; };
    try
    {
        const std::array values{room.widthMetres, room.depthMetres,
            room.listenerDistanceMetres, room.speakerSpacingMetres,
            room.wallAbsorption, room.reflectionAmount};
        for (const auto value : values)
            if (!std::isfinite(value)) return fail("Room nonfinite");
        if (!within(room.widthMetres, 3, 10)) return fail("Room width 3..10 m");
        if (!within(room.depthMetres, 3, 12)) return fail("Room depth 3..12 m");
        if (!within(room.listenerDistanceMetres, 1, 4)) return fail("Room distance 1..4 m");
        if (!within(room.speakerSpacingMetres, .8, 3)) return fail("Room spacing .8..3 m");
        if (!within(room.wallAbsorption, 0, 1)) return fail("Room absorption 0..1");
        if (!within(room.reflectionAmount, 0, .3)) return fail("Room reflection 0...3");
        const auto listenerY = 1 + room.listenerDistanceMetres;
        if (room.widthMetres < room.speakerSpacingMetres + 2 * roomMargin
            || room.widthMetres / 2 < earOffset + roomMargin
            || !within(1, roomMargin, room.depthMetres - roomMargin)
            || listenerY < roomMargin || listenerY + roomMargin > room.depthMetres)
            return fail("Room margin <0.2 m");

        const std::vector<double> direct{1};
        const auto cross = lowpass(700, 495), reflection = lowpass(2500, 384);
        const auto left = roomRays(room, -room.speakerSpacingMetres / 2, false, direct, cross, reflection);
        const auto right = roomRays(room, room.speakerSpacingMetres / 2, true, direct, cross, reflection);
        const auto nearestDirect = left[0].distance;
        std::size_t length = 1;
        for (const auto& rays : {left, right})
            for (const auto& ray : rays)
            {
                if (!std::isfinite(ray.distance) || ray.distance <= 0 || !std::isfinite(ray.amplitude))
                    return fail("Room path");
                if (ray.amplitude == 0) continue;
                const auto delay = std::max(0.0, (ray.distance - nearestDirect) * roomRate / soundSpeed);
                if (!std::isfinite(delay) || delay > double(roomMaxSourceSamples - 496))
                    return fail("Room length");
                length = std::max(length, static_cast<std::size_t>(std::floor(delay)) + ray.kernel->size() + 1);
            }
        if (length > roomMaxSourceSamples) return fail("Room length");
        std::array<std::vector<double>, 2> authored;
        for (auto& path : authored) path.assign(length, 0);
        for (const auto& ray : left) addRoomRay(authored[0], ray, nearestDirect);
        for (const auto& ray : right) addRoomRay(authored[1], ray, nearestDirect);
        double rowSum = 0;
        for (const auto& path : authored) for (const auto value : path) rowSum += value;
        if (!std::isfinite(rowSum) || rowSum <= 0) return fail("Room gain");
        // Nonnegative authored taps allow a common DC/row-L1 normalization.
        // Float rounding headroom is explicit; no per-path/peak normalization.
        const auto gain = (1 - 8 * double(std::numeric_limits<float>::epsilon())) / rowSum;
        IrAsset candidate;
        candidate.sourceRate = 48000;
        for (std::size_t p = 0; p < authored.size(); ++p)
        {
            candidate.matrix[p].resize(length);
            for (std::size_t n = 0; n < length; ++n)
                candidate.matrix[p][n] = static_cast<float>(authored[p][n] * gain);
        }
        candidate.matrix[2] = candidate.matrix[1];
        candidate.matrix[3] = candidate.matrix[0];
        double publishedRowSum = 0;
        for (std::size_t p = 0; p < 2; ++p)
            for (const auto value : candidate.matrix[p])
            {
                if (!std::isfinite(value) || value < 0) return fail("Room sample");
                publishedRowSum += value;
            }
        if (publishedRowSum > 1) return fail("Room gain");

        candidate.metadata.title = "AURA Geometric Early Room / synthetic v1";
        candidate.metadata.license = "AGPL-3.0-or-later; original AURA generated coefficients";
        std::ostringstream description;
        description.imbue(std::locale::classic());
        description << std::setprecision(17)
            << "Original synthetic symmetric 2D rectangular floorplan, direct plus four first-order wall images. "
            << "widthMetres=" << room.widthMetres << "; depthMetres=" << room.depthMetres
            << "; listenerDistanceMetres=" << room.listenerDistanceMetres
            << "; speakerSpacingMetres=" << room.speakerSpacingMetres
            << "; wallAbsorption=" << room.wallAbsorption << " (energy loss)"
            << "; reflectionAmount=" << room.reflectionAmount << " (per-image amplitude multiplier). "
            << "Speakers x=(width +/- spacing)/2,y=1 m; listener x=width/2,y=1+distance m; "
            << "ears x=listener +/- 0.09 m. c=343 m/s, sourceRate=48000 Hz. "
            << "Pressure weights 1/distance; wall pressure coefficient sqrt(1-wallAbsorption); "
            << "all reflections use a DC-normalized 384-tap 2500 Hz finite one-pole. "
            << "Opposite-ear direct uses deliberate 0.25 amplitude and DC-normalized 495-tap 700 Hz finite one-pole crossfeed; "
            << "this is a listening design choice, not head-shadow physics. "
            << "Causal two-tap linear fractional delay [1-f,f], exact DC/centroid with HF attenuation. "
            << "Removed common nearest-direct delay=" << nearestDirect / soundSpeed << " s ("
            << nearestDirect * roomRate / soundSpeed << " source samples); relative delays retained. "
            << "Common matrix gain=" << gain << "; source-rate row L1 <= 1, SRC may change bound. "
            << "No absolute SPL calibration, HRTF, head/pinna model, floor/ceiling, diffraction, measured room, "
            << "late reverberation, or physical speaker correction.";
        candidate.metadata.provenance = description.str();
        output = std::move(candidate);
        return true;
    }
    catch (const std::bad_alloc&) { return fail("Room allocation"); }
    catch (...) { return fail("Room generation"); }
}
}
