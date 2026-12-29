#include "audio/SpatialIr.h"
#include "audio/IrResampler.h"
#include "audio/SampleRates.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iostream>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <limits>
#include <numbers>
#include <string>

namespace
{
int checks = 0, failed = 0;
void check(const std::string& name, bool passed)
{
    ++checks;
    if (!passed) { ++failed; std::cerr << name << " FAILED\n"; }
}
bool equal(const aura::IrAsset& a, const aura::IrAsset& b)
{
    if (a.sourceRate != b.sourceRate || a.metadata.title != b.metadata.title
        || a.metadata.provenance != b.metadata.provenance || a.metadata.license != b.metadata.license) return false;
    for (std::size_t p = 0; p < 4; ++p)
    {
        if (a.matrix[p].size() != b.matrix[p].size()) return false;
        for (std::size_t n = 0; n < a.matrix[p].size(); ++n)
            if (std::bit_cast<std::uint32_t>(a.matrix[p][n]) != std::bit_cast<std::uint32_t>(b.matrix[p][n])) return false;
    }
    return true;
}
double sum(const std::vector<float>& path, std::size_t first = 0)
{
    double total = 0;
    for (std::size_t n = first; n < path.size(); ++n) total += path[n];
    return total;
}
double moment(const std::vector<float>& path)
{
    double total = 0;
    for (std::size_t n = 0; n < path.size(); ++n) total += double(n) * path[n];
    return total;
}
// Closed-form centroid of a truncated geometric sequence; no product taps or
// fractional-deposit implementation are used by this timing/pressure oracle.
double filterCentroid(double hz, int length)
{
    const auto p = std::exp(-2 * std::numbers::pi * hz / 48000.);
    return p / (1 - p) - length * std::pow(p, length) / (1 - std::pow(p, length));
}
std::array<double, 5> imageDistances(const aura::RoomSceneConfig& room, bool rightSource)
{
    const auto sourceX = (room.widthMetres + (rightSource ? 1 : -1) * room.speakerSpacingMetres) / 2;
    const auto earX = room.widthMetres / 2 - .09, earY = 1 + room.listenerDistanceMetres;
    const std::array<std::array<double, 2>, 5> images{{
        {sourceX, 1}, {-sourceX, 1}, {2 * room.widthMetres - sourceX, 1},
        {sourceX, -1}, {sourceX, 2 * room.depthMetres - 1}
    }};
    std::array<double, 5> result{};
    for (std::size_t i = 0; i < images.size(); ++i)
        result[i] = std::sqrt(std::pow(images[i][0] - earX, 2) + std::pow(images[i][1] - earY, 2));
    return result;
}
void math(const aura::RoomSceneConfig& room, const aura::IrAsset& asset)
{
    const auto nearest = imageDistances(room, false)[0];
    const auto commonGain = double(asset.matrix[0][0]) * nearest;
    bool passed = true;
    for (std::size_t path = 0; path < 2; ++path)
    {
        const auto distances = imageDistances(room, path == 1);
        double dc = (path == 0 ? 1 : .25) / distances[0];
        double firstMoment = dc * ((distances[0] - nearest) * 48000 / 343
            + (path == 0 ? 0 : filterCentroid(700, 495)));
        for (std::size_t image = 1; image < distances.size(); ++image)
        {
            const auto pressure = room.reflectionAmount * std::sqrt(1 - room.wallAbsorption) / distances[image];
            dc += pressure;
            firstMoment += pressure * ((distances[image] - nearest) * 48000 / 343 + filterCentroid(2500, 384));
        }
        passed &= std::abs(sum(asset.matrix[path]) - dc * commonGain) < 2e-7;
        passed &= std::abs(moment(asset.matrix[path]) - firstMoment * commonGain) < 2e-4;
    }
    check("independent five-image pressure and fractional centroid", passed);
    check("mirrored ears have identical float coefficients", asset.matrix[0] == asset.matrix[3] && asset.matrix[1] == asset.matrix[2]);
    check("common float row L1 <= 1", sum(asset.matrix[0]) + sum(asset.matrix[1]) <= 1);
    bool finite = true;
    for (const auto& path : asset.matrix)
        finite &= path.size() == asset.matrix[0].size() && std::all_of(path.begin(), path.end(), [](float x) { return std::isfinite(x) && x >= 0; });
    check("bounded finite paths", finite && asset.sourceRate == 48000 && asset.matrix[0].size() <= 8192);
}
}

int main(int argc, char** argv)
{
    // Read the retained official WAV through the independent WAV decoder,
    // rather than reusing the compiled table as the oracle.
    std::vector<std::uint8_t> wav;
    if (argc == 2)
    {
        std::ifstream stream(argv[1], std::ios::binary);
        wav.assign(std::istreambuf_iterator<char>(stream), {});
    }
    aura::IrAsset reference;
    std::string wavError;
    const bool wavDecoded = aura::IrAssetCodec::importIndependentWav(wav, {}, reference, wavError);
    const auto measured = aura::makeKemarStereoIr();
    check("official KEMAR WAV loads with 44.1k/128 stereo PCM", wavDecoded && reference.sourceRate == 44100 && reference.matrix[0].size() == 128);
    if (wavDecoded)
    {
        check("KEMAR mirrored source mapping preserves every signed sample", measured.sourceRate == reference.sourceRate
            && measured.matrix[0] == reference.matrix[3] && measured.matrix[1] == reference.matrix[0]
            && measured.matrix[2] == reference.matrix[0] && measured.matrix[3] == reference.matrix[3]);
        check("KEMAR original ear delay and polarity anchors", measured.matrix[0][16] == 19976.f / 32768
            && measured.matrix[1][28] == 6521.f / 32768 && measured.matrix[0][10] == -9586.f / 32768);
        for (int source = 0; source < 2; ++source)
        {
            aura::MatrixConvolver core;
            const bool prepared = core.prepare(measured.matrix);
            std::vector<float> left(640, 0), right(640, 0), outLeft(640), outRight(640);
            (source == 0 ? left : right)[0] = 1;
            core.process(left.data(), right.data(), outLeft.data(), outRight.data(), left.size());
            double worst = 0;
            for (std::size_t n = 0; n < 640; ++n)
            {
                const bool tap = n >= 256 && n < 384;
                const auto& same = reference.matrix[3];
                const auto& other = reference.matrix[0];
                const double expectedLeft = tap ? (source == 0 ? same : other)[n - 256] : 0;
                const double expectedRight = tap ? (source == 0 ? other : same)[n - 256] : 0;
                worst = std::max({worst, std::abs(outLeft[n] - expectedLeft), std::abs(outRight[n] - expectedRight)});
            }
            check(source == 0 ? "left speaker convolution follows official ears" : "right speaker convolution follows official ears", prepared && worst < 2e-6);
        }
    }
    std::vector<std::uint8_t> saved;
    aura::IrAsset recalled;
    std::string measuredError;
    check("KEMAR AIR1 preserves original coefficients and citation", aura::IrAssetCodec::encode(measured, saved, measuredError)
        && aura::IrAssetCodec::decode(saved, recalled, measuredError) && equal(measured, recalled)
        && recalled.metadata.license.find("Gardner") != std::string::npos);
    std::array<aura::IrAsset, 4> measuredAngles;
    const auto wavFolder = argc == 2 ? std::filesystem::path(argv[1]).parent_path() : std::filesystem::path{};
    for (std::size_t angleIndex = 0; angleIndex < aura::kemarSpeakerAngles.size(); ++angleIndex)
    {
        const int angle = aura::kemarSpeakerAngles[angleIndex];
        auto& selected = measuredAngles[angleIndex];
        std::string diagnostic = "stale";
        const auto label = std::to_string(angle) + " degrees";
        const bool constructed = aura::makeKemarStereoIr(angle, selected, diagnostic);
        check("measured speaker angle constructs complete original asset " + label, constructed && diagnostic.empty());
        const auto member = "H0e0" + std::to_string(angle) + "a.wav";
        std::ifstream stream(wavFolder / member, std::ios::binary);
        const std::vector<std::uint8_t> originalWav(std::istreambuf_iterator<char>(stream), {});
        aura::IrAsset decoded;
        const bool decodedWav = aura::IrAssetCodec::importIndependentWav(originalWav, {}, decoded, diagnostic);
        check("retained angle WAV independently decodes at 44100 Hz with 128 ear samples " + label,
            decodedWav && decoded.sourceRate == 44100 && decoded.matrix[0].size() == 128 && decoded.matrix[3].size() == 128);
        check("measured angle preserves every original signed ear sample and mirrored source mapping " + label,
            constructed && decodedWav && selected.sourceRate == decoded.sourceRate
            && selected.matrix[0] == decoded.matrix[3] && selected.matrix[3] == decoded.matrix[3]
            && selected.matrix[1] == decoded.matrix[0] && selected.matrix[2] == decoded.matrix[0]);
        if (constructed && decodedWav)
        {
            for (int source = 0; source < 2; ++source)
            {
                aura::MatrixConvolver core;
                const bool prepared = core.prepare(selected.matrix);
                std::vector<float> left(640, 0), right(640, 0), outLeft(640), outRight(640);
                (source == 0 ? left : right)[0] = 1;
                core.process(left.data(), right.data(), outLeft.data(), outRight.data(), left.size());
                double worst = 0;
                for (std::size_t n = 0; n < 640; ++n)
                {
                    const bool tap = n >= 256 && n < 384;
                    const double expectedLeft = tap ? (source == 0 ? decoded.matrix[3] : decoded.matrix[0])[n - 256] : 0;
                    const double expectedRight = tap ? (source == 0 ? decoded.matrix[0] : decoded.matrix[3])[n - 256] : 0;
                    worst = std::max({worst, std::abs(outLeft[n] - expectedLeft), std::abs(outRight[n] - expectedRight)});
                }
                check("angle pulse maps to independently decoded ears / " + label + "/source" + std::to_string(source), prepared && worst < 2e-6);
            }
        }
        std::vector<std::uint8_t> bytes;
        aura::IrAsset restored;
        check("angle AIR1 roundtrip retains exact content citation and recognized angle " + label,
            constructed && aura::IrAssetCodec::encode(selected, bytes, diagnostic)
            && aura::IrAssetCodec::decode(bytes, restored, diagnostic) && equal(selected, restored)
            && aura::recallKemarSpeakerAngle(restored) == angle);
        if (angle == 30)
            check("30 degree overload preserves exact legacy AIR1 bytes", constructed && bytes == saved && equal(selected, measured));
        if (constructed)
        {
            auto renamed = selected;
            renamed.metadata.title = "Different angle / arbitrary filename"; renamed.metadata.provenance = "Do not infer angle from this text.";
            check("angle recognition uses complete coefficients rather than metadata " + label, aura::recallKemarSpeakerAngle(renamed) == angle);
            auto modified = selected;
            modified.matrix[2][17] = std::nextafter(modified.matrix[2][17], std::numeric_limits<float>::infinity());
            check("a changed coefficient cannot acquire a measured-angle fascia " + label, aura::recallKemarSpeakerAngle(modified) == 0);
        }
    }
    bool distinctAngles = true;
    for (std::size_t a = 0; a < measuredAngles.size(); ++a)
        for (std::size_t b = a + 1; b < measuredAngles.size(); ++b)
            distinctAngles &= !measuredAngles[a].matrix[0].empty() && measuredAngles[a].matrix != measuredAngles[b].matrix;
    check("all four measured angles have different actual response coefficients", distinctAngles);
    auto unchangedAngle = measured;
    bool transactional = true;
    for (const int unsupported : {-1, 0, 31, 90})
    {
        measuredError = "stale";
        transactional &= !aura::makeKemarStereoIr(unsupported, unchangedAngle, measuredError)
            && !measuredError.empty() && equal(unchangedAngle, measured);
    }
    check("unsupported angle preserves the complete original asset", transactional);
    auto wrongRate = measured; wrongRate.sourceRate = 48000;
    auto wrongShape = measured; wrongShape.matrix[3].pop_back();
    check("measured angle recognition rejects a changed source rate or partial matrix",
        aura::recallKemarSpeakerAngle(wrongRate) == 0 && aura::recallKemarSpeakerAngle(wrongShape) == 0);
    aura::RoomSceneConfig room;
    aura::IrAsset asset;
    std::string error = "stale";
    check("default generation", aura::makeRoomIr(room, asset, error) && error.empty());
    if (asset.matrix[0].empty()) return 1;
    math(room, asset);
    const auto distances = imageDistances(room, false);
    const auto earliest = *std::min_element(distances.begin() + 1, distances.end());
    const auto firstReflection = std::find_if(asset.matrix[0].begin() + 1, asset.matrix[0].end(), [](float x) { return x > 0; });
    check("first reflected arrival is floor geometric relative time", std::size_t(firstReflection - asset.matrix[0].begin()) == std::size_t(std::floor((earliest - distances[0]) * 48000 / 343)));
    check("nearest direct begins at zero", asset.matrix[0][0] > 0);
    check("metadata binds all geometry and limitations", asset.metadata.provenance.find("wallAbsorption=") != std::string::npos
        && asset.metadata.provenance.find("speakerSpacingMetres=") != std::string::npos
        && asset.metadata.provenance.find("Removed common nearest-direct delay=") != std::string::npos
        && asset.metadata.license.find("AGPL-3.0-or-later") != std::string::npos);

    aura::IrAsset unabsorbed, halfPressure, dry;
    room.wallAbsorption = 0;
    check("unabsorbed generation", aura::makeRoomIr(room, unabsorbed, error));
    room.wallAbsorption = .75;
    check("absorbed generation", aura::makeRoomIr(room, halfPressure, error));
    const auto reflected0 = sum(unabsorbed.matrix[0], 1) / unabsorbed.matrix[0][0];
    const auto reflected75 = sum(halfPressure.matrix[0], 1) / halfPressure.matrix[0][0];
    check("energy absorption .75 produces half reflected pressure", std::abs(reflected75 / reflected0 - .5) < 2e-7);
    room.wallAbsorption = 1;
    check("complete absorption removes all reflections", aura::makeRoomIr(room, dry, error) && sum(dry.matrix[0], 1) == 0);
    math(room, dry);
    const auto oppositeDistances = imageDistances(room, true);
    const auto crossFirst = std::find_if(dry.matrix[1].begin(), dry.matrix[1].end(), [](float x) { return x > 0; });
    check("direct inter-ear propagation difference retained", std::size_t(crossFirst - dry.matrix[1].begin()) == std::size_t(std::floor((oppositeDistances[0] - distances[0]) * 48000 / 343)));
    room = {}; room.reflectionAmount = 0;
    aura::IrAsset noReflection;
    check("zero reflection equals fully absorbed coefficients", aura::makeRoomIr(room, noReflection, error) && noReflection.matrix == dry.matrix);

    const auto sentinel = asset;
    for (double aura::RoomSceneConfig::* field : {&aura::RoomSceneConfig::widthMetres, &aura::RoomSceneConfig::depthMetres,
         &aura::RoomSceneConfig::listenerDistanceMetres, &aura::RoomSceneConfig::speakerSpacingMetres,
         &aura::RoomSceneConfig::wallAbsorption, &aura::RoomSceneConfig::reflectionAmount})
    {
        room = {}; room.*field = std::numeric_limits<double>::quiet_NaN();
        check("nonfinite rejects atomically", !aura::makeRoomIr(room, asset, error) && !error.empty() && equal(asset, sentinel));
    }
    room = {}; room.widthMetres = 3; room.speakerSpacingMetres = 3;
    check("outside source rejects atomically", !aura::makeRoomIr(room, asset, error) && equal(asset, sentinel));
    room = {}; room.depthMetres = 3;
    check("outside listener rejects atomically", !aura::makeRoomIr(room, asset, error) && equal(asset, sentinel));
    room = {}; room.wallAbsorption = -0.01;
    check("invalid absorption rejects atomically", !aura::makeRoomIr(room, asset, error) && equal(asset, sentinel));
    room = {}; room.widthMetres = 3.4; room.speakerSpacingMetres = 3; room.depthMetres = 3.2;
    aura::IrAsset margin;
    check("exact decimal 0.2 m margins accepted", aura::makeRoomIr(room, margin, error));
    room = {}; room.widthMetres = 5.5;
    aura::IrAsset changed;
    check("geometry changes actual coefficients", aura::makeRoomIr(room, changed, error) && changed.matrix != sentinel.matrix);
    room = {}; room.widthMetres = 10; room.depthMetres = 12; room.listenerDistanceMetres = 4;
    room.speakerSpacingMetres = 3; room.wallAbsorption = 0; room.reflectionAmount = .3;
    aura::IrAsset extreme;
    check("maximum geometry generation", aura::makeRoomIr(room, extreme, error));
    math(room, extreme);

    std::vector<std::uint8_t> bytes;
    aura::IrAsset decoded;
    check("AIR1 exact coefficients and metadata round trip", aura::IrAssetCodec::encode(sentinel, bytes, error)
        && aura::IrAssetCodec::decode(bytes, decoded, error) && equal(decoded, sentinel));
    aura::RoomSceneConfig recovered;
    check("saved model geometry recalls after AIR1 decode",aura::recallRoomScene(decoded,recovered)
        && recovered.widthMetres==4.5 && recovered.depthMetres==6 && recovered.wallAbsorption==.6);
    auto damaged=decoded; damaged.matrix[0][0]+=1e-5f; recovered.widthMetres=9;
    check("modified coefficients cannot claim saved geometry",!aura::recallRoomScene(damaged,recovered)&&recovered.widthMetres==9);
    damaged=decoded; damaged.metadata.provenance+=" edited";
    check("modified metadata cannot claim generated model",!aura::recallRoomScene(damaged,recovered)&&recovered.widthMetres==9);
    damaged=aura::makeSpatialIr(aura::SpatialScene::earlyRoom);
    check("legacy fixed room keeps ordinary IR behavior",!aura::recallRoomScene(damaged,recovered));
    room={};room.widthMetres=4.53123887;room.wallAbsorption=.61234897;
    check("non-grid dimensions retain exact original doubles",aura::makeRoomIr(room,damaged,error)
        &&aura::recallRoomScene(damaged,recovered)&&recovered.widthMetres==room.widthMetres&&recovered.wallAbsorption==room.wallAbsorption);
    for (const auto rate : aura::audioSampleRates)
    {
        aura::IrResampler::Result derived;
        const auto ok = aura::IrResampler::convert(extreme.matrix, extreme.sourceRate, rate, derived, error);
        bool finite = ok && derived.sampleRate == rate && derived.matrix[0].size() <= aura::MatrixConvolver::maxIrSamples;
        for (const auto& path : derived.matrix)
            finite &= !path.empty() && std::all_of(path.begin(), path.end(), [](float x) { return std::isfinite(x); });
        check("complete SRC support at " + std::to_string(rate), finite);
    }
    const auto legacyCross = aura::makeSpatialIr(aura::SpatialScene::crossfeed);
    const auto legacyRoom = aura::makeSpatialIr(aura::SpatialScene::earlyRoom);
    check("legacy spatial scenes retained", legacyCross.matrix[0].size() == 512 && legacyRoom.matrix[0].size() == 2048
        && legacyCross.matrix[0][0] == .8f && legacyRoom.matrix[0][0] == .76f
        && legacyCross.matrix[0] == legacyCross.matrix[3] && legacyRoom.matrix[1] == legacyRoom.matrix[2]);
    std::cout << "{\"checks\":" << checks << ",\"failed\":" << failed
        << ",\"claimLimit\":\"Offline synthetic geometry/SRC plus measured KEMAR decoding, speaker routing and AIR1 only; no physical audio, personal HRTF, calibration or listening-quality proof.\"}\n";
    return failed ? 1 : 0;
}
