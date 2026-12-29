#include "HeadphoneProfiles.h"
#include "GraphicEqProcessor.h"
#include "GraphicEqText.h"
#include "PluginLibrary.h"

namespace aura
{
namespace
{
constexpr const char* choicePrefix = "headphone-profile:";
juce::String utf8(const char* text) { return juce::String::fromUTF8(text); }
}

const std::vector<HeadphoneProfile>& headphoneProfiles()
{
    // Generated from byte-preserved upstream text by scripts/fetch-headphone-profiles.py.
    // AUTOEQ_CATALOG_BEGIN
    static const std::vector<HeadphoneProfile> profiles {
        { utf8(R"AUTOEQ(sennheiser-hd600-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Sennheiser HD 600)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20600/Sennheiser%20HD%20600%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Sennheiser HD 600
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20600/Sennheiser%20HD%20600%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 32ae417f6e22a60126a2383fd436d96bc42af4ccd77358cc6427ffabd50c505c
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.2; 29 -0.2; 30 -0.2; 32 -0.2; 34 -0.2; 36 -0.2; 38 -0.2; 40 -0.2; 43 -0.2; 45 -0.5; 48 -0.9; 50 -1.2; 53 -1.5; 56 -1.8; 59 -2.0; 63 -2.3; 66 -2.6; 70 -2.9; 74 -3.2; 78 -3.5; 83 -3.9; 87 -4.2; 92 -4.6; 97 -5.0; 103 -5.4; 109 -5.7; 115 -6.0; 121 -6.3; 128 -6.6; 136 -6.8; 143 -7.0; 151 -7.2; 160 -7.3; 169 -7.5; 178 -7.6; 188 -7.7; 199 -7.8; 210 -7.8; 222 -7.8; 235 -7.7; 248 -7.6; 262 -7.4; 277 -7.3; 292 -7.1; 309 -6.9; 326 -6.8; 345 -6.6; 364 -6.5; 385 -6.4; 406 -6.3; 429 -6.2; 453 -6.2; 479 -6.1; 506 -6.1; 534 -6.1; 565 -6.0; 596 -6.0; 630 -6.0; 665 -6.0; 703 -6.0; 743 -6.0; 784 -6.0; 829 -6.1; 875 -6.2; 924 -6.4; 977 -6.6; 1032 -6.7; 1090 -6.9; 1151 -7.1; 1216 -7.2; 1284 -7.3; 1357 -7.3; 1433 -7.3; 1514 -7.1; 1599 -6.9; 1689 -6.6; 1784 -6.3; 1885 -6.0; 1991 -5.8; 2103 -5.7; 2221 -5.7; 2347 -5.8; 2479 -6.1; 2618 -6.6; 2766 -7.0; 2921 -7.3; 3086 -7.6; 3260 -7.8; 3443 -7.7; 3637 -7.2; 3842 -6.3; 4058 -5.2; 4287 -4.6; 4528 -5.2; 4783 -6.2; 5052 -6.7; 5337 -6.8; 5637 -6.3; 5955 -5.2; 6290 -3.9; 6644 -3.1; 7018 -3.3; 7414 -3.6; 7831 -3.5; 8272 -3.3; 8738 -3.1; 9230 -3.1; 9749 -3.2; 10298 -3.4; 10878 -3.9; 11490 -4.5; 12137 -5.2; 12821 -6.0; 13543 -6.9; 14305 -8.0; 15110 -9.1; 15961 -10.4; 16860 -11.8; 17809 -13.3; 18812 -14.9; 19871 -16.6)AUTOEQ") },
        { utf8(R"AUTOEQ(sennheiser-hd650-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Sennheiser HD 650)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20650/Sennheiser%20HD%20650%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Sennheiser HD 650
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20650/Sennheiser%20HD%20650%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 8ede5afbe56883787af314b7055f23c68f8fc848b74dc876e985c1c787d07f5f
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.2; 29 -0.2; 30 -0.2; 32 -0.2; 34 -0.2; 36 -0.2; 38 -0.3; 40 -0.5; 43 -0.9; 45 -1.1; 48 -1.5; 50 -1.7; 53 -2.0; 56 -2.3; 59 -2.6; 63 -2.8; 66 -3.0; 70 -3.3; 74 -3.5; 78 -3.8; 83 -4.3; 87 -4.7; 92 -5.1; 97 -5.5; 103 -5.9; 109 -6.2; 115 -6.5; 121 -6.8; 128 -7.1; 136 -7.4; 143 -7.5; 151 -7.7; 160 -7.9; 169 -8.1; 178 -8.2; 188 -8.3; 199 -8.3; 210 -8.4; 222 -8.3; 235 -8.2; 248 -8.1; 262 -8.0; 277 -7.8; 292 -7.7; 309 -7.5; 326 -7.3; 345 -7.1; 364 -7.0; 385 -6.9; 406 -6.8; 429 -6.7; 453 -6.6; 479 -6.5; 506 -6.5; 534 -6.4; 565 -6.4; 596 -6.4; 630 -6.4; 665 -6.3; 703 -6.3; 743 -6.3; 784 -6.4; 829 -6.4; 875 -6.5; 924 -6.6; 977 -6.7; 1032 -6.9; 1090 -7.1; 1151 -7.2; 1216 -7.3; 1284 -7.2; 1357 -7.1; 1433 -6.9; 1514 -6.7; 1599 -6.4; 1689 -6.1; 1784 -5.8; 1885 -5.5; 1991 -5.3; 2103 -5.2; 2221 -5.3; 2347 -5.6; 2479 -6.0; 2618 -6.5; 2766 -7.0; 2921 -7.4; 3086 -7.6; 3260 -7.5; 3443 -7.2; 3637 -6.7; 3842 -5.9; 4058 -5.2; 4287 -4.8; 4528 -5.2; 4783 -5.9; 5052 -6.3; 5337 -6.5; 5637 -6.1; 5955 -4.9; 6290 -3.5; 6644 -2.7; 7018 -2.5; 7414 -2.4; 7831 -2.1; 8272 -1.7; 8738 -1.5; 9230 -1.4; 9749 -1.5; 10298 -1.7; 10878 -2.2; 11490 -2.7; 12137 -3.5; 12821 -4.3; 13543 -5.3; 14305 -6.5; 15110 -7.7; 15961 -9.1; 16860 -10.6; 17809 -12.3; 18812 -14.1; 19871 -16.0)AUTOEQ") },
        { utf8(R"AUTOEQ(sennheiser-hd800s-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Sennheiser HD 800 S)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20800%20S/Sennheiser%20HD%20800%20S%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Sennheiser HD 800 S
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20800%20S/Sennheiser%20HD%20800%20S%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: ef5f019c10f88b7bee56efcf6d5019a69c53df9a71647d38e911232f2bb180a2
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.2; 29 -0.2; 30 -0.2; 32 -0.2; 34 -0.4; 36 -0.6; 38 -0.8; 40 -1.0; 43 -1.1; 45 -1.2; 48 -1.4; 50 -1.6; 53 -1.8; 56 -1.9; 59 -2.0; 63 -2.0; 66 -2.1; 70 -2.2; 74 -2.6; 78 -3.0; 83 -3.6; 87 -3.9; 92 -4.3; 97 -4.7; 103 -5.1; 109 -5.5; 115 -5.8; 121 -6.1; 128 -6.5; 136 -6.8; 143 -7.0; 151 -7.2; 160 -7.5; 169 -7.7; 178 -7.9; 188 -8.1; 199 -8.3; 210 -8.4; 222 -8.4; 235 -8.4; 248 -8.3; 262 -8.2; 277 -8.1; 292 -8.0; 309 -7.8; 326 -7.7; 345 -7.5; 364 -7.4; 385 -7.4; 406 -7.3; 429 -7.2; 453 -7.1; 479 -7.1; 506 -7.0; 534 -6.9; 565 -6.8; 596 -6.7; 630 -6.6; 665 -6.6; 703 -6.5; 743 -6.5; 784 -6.5; 829 -6.6; 875 -6.6; 924 -6.6; 977 -6.5; 1032 -6.5; 1090 -6.2; 1151 -5.9; 1216 -5.4; 1284 -4.7; 1357 -4.2; 1433 -3.8; 1514 -3.7; 1599 -3.7; 1689 -3.7; 1784 -3.8; 1885 -3.8; 1991 -3.9; 2103 -4.0; 2221 -4.3; 2347 -4.6; 2479 -4.9; 2618 -5.2; 2766 -5.3; 2921 -5.1; 3086 -4.7; 3260 -4.2; 3443 -4.2; 3637 -4.7; 3842 -5.4; 4058 -5.7; 4287 -5.6; 4528 -5.8; 4783 -6.6; 5052 -8.1; 5337 -9.5; 5637 -10.0; 5955 -9.6; 6290 -8.7; 6644 -7.2; 7018 -6.4; 7414 -6.3; 7831 -6.3; 8272 -6.2; 8738 -6.1; 9230 -6.1; 9749 -6.1; 10298 -6.3; 10878 -6.6; 11490 -7.1; 12137 -7.6; 12821 -8.2; 13543 -9.0; 14305 -9.8; 15110 -10.7; 15961 -11.7; 16860 -12.8; 17809 -14.0; 18812 -15.3; 19871 -16.7)AUTOEQ") },
        { utf8(R"AUTOEQ(sennheiser-hd560s-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Sennheiser HD 560S)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20560S/Sennheiser%20HD%20560S%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Sennheiser HD 560S
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Sennheiser%20HD%20560S/Sennheiser%20HD%20560S%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: ddf52cf1fa2a68a76bf08f0360d717721837d3929d01ec897b46d7a700caeb22
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.4; 27 -0.6; 29 -0.9; 30 -1.1; 32 -1.4; 34 -1.7; 36 -2.0; 38 -2.2; 40 -2.4; 43 -2.7; 45 -2.9; 48 -3.1; 50 -3.2; 53 -3.4; 56 -3.5; 59 -3.6; 63 -3.6; 66 -3.7; 70 -3.9; 74 -4.0; 78 -4.0; 83 -4.1; 87 -4.3; 92 -4.5; 97 -4.8; 103 -5.2; 109 -5.4; 115 -5.7; 121 -5.9; 128 -6.1; 136 -6.3; 143 -6.4; 151 -6.5; 160 -6.7; 169 -6.8; 178 -6.9; 188 -7.0; 199 -7.0; 210 -7.1; 222 -7.0; 235 -7.0; 248 -6.9; 262 -6.7; 277 -6.6; 292 -6.5; 309 -6.3; 326 -6.3; 345 -6.2; 364 -6.1; 385 -6.1; 406 -6.1; 429 -6.1; 453 -6.1; 479 -6.1; 506 -6.1; 534 -6.1; 565 -6.1; 596 -6.1; 630 -6.0; 665 -6.0; 703 -6.0; 743 -6.0; 784 -6.3; 829 -6.6; 875 -6.8; 924 -7.0; 977 -7.2; 1032 -7.4; 1090 -7.5; 1151 -7.6; 1216 -7.6; 1284 -7.5; 1357 -7.4; 1433 -7.2; 1514 -6.9; 1599 -6.4; 1689 -6.0; 1784 -5.7; 1885 -5.5; 1991 -5.5; 2103 -5.7; 2221 -5.9; 2347 -6.1; 2479 -6.1; 2618 -6.2; 2766 -6.5; 2921 -6.8; 3086 -6.9; 3260 -6.7; 3443 -6.3; 3637 -5.5; 3842 -5.1; 4058 -6.3; 4287 -7.9; 4528 -8.0; 4783 -7.2; 5052 -6.7; 5337 -6.8; 5637 -7.0; 5955 -6.6; 6290 -5.5; 6644 -4.5; 7018 -4.2; 7414 -4.0; 7831 -3.5; 8272 -2.9; 8738 -2.5; 9230 -2.3; 9749 -2.3; 10298 -2.4; 10878 -3.0; 11490 -3.8; 12137 -4.7; 12821 -5.8; 13543 -7.0; 14305 -8.4; 15110 -10.0; 15961 -11.8; 16860 -13.7; 17809 -15.8; 18812 -18.1; 19871 -20.5)AUTOEQ") },
        { utf8(R"AUTOEQ(akg-k371-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AKG K371)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/AKG%20K371/AKG%20K371%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / AKG K371
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/AKG%20K371/AKG%20K371%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 40723ebe6a10c7b04297f98bb7f3c90c45083cb9b1f60986a86c4b12975395a9
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -8.6; 21 -8.5; 22 -8.5; 23 -8.5; 24 -8.6; 26 -8.5; 27 -8.5; 29 -8.4; 30 -8.4; 32 -8.3; 34 -8.2; 36 -8.0; 38 -7.9; 40 -7.8; 43 -7.5; 45 -7.4; 48 -7.1; 50 -6.9; 53 -6.6; 56 -6.2; 59 -5.9; 63 -5.6; 66 -5.5; 70 -5.5; 74 -5.6; 78 -5.8; 83 -6.1; 87 -6.3; 92 -6.6; 97 -6.8; 103 -6.8; 109 -6.9; 115 -7.1; 121 -7.3; 128 -7.5; 136 -7.8; 143 -8.0; 151 -8.1; 160 -8.0; 169 -7.9; 178 -8.0; 188 -8.2; 199 -8.2; 210 -8.1; 222 -7.9; 235 -7.6; 248 -7.4; 262 -7.3; 277 -7.3; 292 -7.1; 309 -6.9; 326 -6.7; 345 -6.6; 364 -6.4; 385 -6.3; 406 -6.2; 429 -6.1; 453 -6.0; 479 -6.0; 506 -6.0; 534 -5.9; 565 -5.9; 596 -5.9; 630 -5.9; 665 -6.0; 703 -6.1; 743 -6.2; 784 -6.3; 829 -6.4; 875 -6.5; 924 -6.6; 977 -6.7; 1032 -6.8; 1090 -6.8; 1151 -6.7; 1216 -6.6; 1284 -6.4; 1357 -6.2; 1433 -6.1; 1514 -6.2; 1599 -6.1; 1689 -6.0; 1784 -5.8; 1885 -5.6; 1991 -5.3; 2103 -5.2; 2221 -5.3; 2347 -5.6; 2479 -5.8; 2618 -5.9; 2766 -5.8; 2921 -5.6; 3086 -5.1; 3260 -4.8; 3443 -4.1; 3637 -2.7; 3842 -1.2; 4058 -0.2; 4287 -1.2; 4528 -2.8; 4783 -4.3; 5052 -5.5; 5337 -6.3; 5637 -6.5; 5955 -6.4; 6290 -6.2; 6644 -6.0; 7018 -6.1; 7414 -5.7; 7831 -5.5; 8272 -5.3; 8738 -4.8; 9230 -4.1; 9749 -3.4; 10298 -3.0; 10878 -3.0; 11490 -3.0; 12137 -3.1; 12821 -3.2; 13543 -3.4; 14305 -3.7; 15110 -4.0; 15961 -4.4; 16860 -4.9; 17809 -5.4; 18812 -6.0; 19871 -6.6)AUTOEQ") },
        { utf8(R"AUTOEQ(akg-k702-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AKG K702)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/AKG%20K702/AKG%20K702%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / AKG K702
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/AKG%20K702/AKG%20K702%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 1ef8b87a11c47ff0fa36f763170b0524101e7eddb3be7d8863efdb113cd6167b
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.2; 29 -0.2; 30 -0.2; 32 -0.4; 34 -0.7; 36 -0.9; 38 -1.1; 40 -1.3; 43 -1.6; 45 -1.8; 48 -2.1; 50 -2.2; 53 -2.5; 56 -2.7; 59 -2.8; 63 -3.0; 66 -3.1; 70 -3.2; 74 -3.3; 78 -3.5; 83 -3.7; 87 -3.8; 92 -3.9; 97 -4.1; 103 -4.5; 109 -4.9; 115 -5.4; 121 -5.8; 128 -6.2; 136 -6.6; 143 -6.9; 151 -7.2; 160 -7.4; 169 -7.6; 178 -7.9; 188 -8.1; 199 -8.2; 210 -8.3; 222 -8.4; 235 -8.3; 248 -8.2; 262 -8.1; 277 -7.9; 292 -7.8; 309 -7.7; 326 -7.5; 345 -7.4; 364 -7.2; 385 -7.1; 406 -7.0; 429 -6.8; 453 -6.6; 479 -6.4; 506 -6.0; 534 -5.6; 565 -5.1; 596 -4.8; 630 -4.6; 665 -4.4; 703 -4.2; 743 -4.1; 784 -3.9; 829 -4.0; 875 -4.3; 924 -4.8; 977 -5.2; 1032 -5.4; 1090 -5.5; 1151 -5.5; 1216 -5.4; 1284 -5.4; 1357 -5.5; 1433 -5.7; 1514 -6.0; 1599 -6.4; 1689 -6.9; 1784 -7.2; 1885 -7.6; 1991 -8.3; 2103 -8.9; 2221 -9.3; 2347 -9.3; 2479 -9.0; 2618 -8.5; 2766 -7.5; 2921 -6.3; 3086 -5.1; 3260 -4.2; 3443 -3.7; 3637 -3.6; 3842 -3.7; 4058 -4.1; 4287 -4.4; 4528 -5.0; 4783 -6.4; 5052 -8.1; 5337 -9.3; 5637 -9.6; 5955 -8.7; 6290 -7.2; 6644 -6.3; 7018 -6.0; 7414 -5.6; 7831 -5.0; 8272 -4.4; 8738 -3.7; 9230 -3.2; 9749 -2.9; 10298 -2.9; 10878 -3.2; 11490 -3.6; 12137 -4.2; 12821 -4.9; 13543 -5.8; 14305 -6.8; 15110 -8.0; 15961 -9.3; 16860 -10.7; 17809 -12.3; 18812 -14.1; 19871 -15.9)AUTOEQ") },
        { utf8(R"AUTOEQ(audio-technica-ath-m50x-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Audio-Technica ATH-M50x)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Audio-Technica%20ATH-M50x/Audio-Technica%20ATH-M50x%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Audio-Technica ATH-M50x
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Audio-Technica%20ATH-M50x/Audio-Technica%20ATH-M50x%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 70f23a73a0ae6242dea6ad27710ef9c2f36c923ec12beea584d10f3f409d3640
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -1.6; 21 -1.7; 22 -1.9; 23 -2.2; 24 -2.4; 26 -2.8; 27 -3.0; 29 -3.3; 30 -3.4; 32 -3.6; 34 -3.8; 36 -3.9; 38 -4.1; 40 -4.2; 43 -4.3; 45 -4.4; 48 -4.4; 50 -4.4; 53 -4.3; 56 -4.0; 59 -3.7; 63 -3.3; 66 -3.3; 70 -3.7; 74 -4.2; 78 -4.5; 83 -4.8; 87 -5.1; 92 -5.8; 97 -6.4; 103 -6.9; 109 -7.2; 115 -7.2; 121 -7.4; 128 -7.5; 136 -7.6; 143 -7.6; 151 -7.6; 160 -7.5; 169 -7.4; 178 -7.2; 188 -6.9; 199 -6.5; 210 -5.9; 222 -5.2; 235 -4.4; 248 -3.6; 262 -2.7; 277 -1.9; 292 -1.3; 309 -0.8; 326 -0.4; 345 -0.2; 364 -0.2; 385 -0.5; 406 -0.9; 429 -1.4; 453 -1.8; 479 -2.2; 506 -2.6; 534 -2.8; 565 -3.1; 596 -3.3; 630 -3.4; 665 -3.5; 703 -3.6; 743 -3.6; 784 -3.7; 829 -3.7; 875 -3.7; 924 -3.6; 977 -3.5; 1032 -3.4; 1090 -3.3; 1151 -3.3; 1216 -3.4; 1284 -3.3; 1357 -3.1; 1433 -2.8; 1514 -2.6; 1599 -2.4; 1689 -2.4; 1784 -2.6; 1885 -2.8; 1991 -2.8; 2103 -2.9; 2221 -3.0; 2347 -3.3; 2479 -3.6; 2618 -3.6; 2766 -3.5; 2921 -3.2; 3086 -2.5; 3260 -1.6; 3443 -0.9; 3637 -0.9; 3842 -2.0; 4058 -3.6; 4287 -4.4; 4528 -3.6; 4783 -2.4; 5052 -1.6; 5337 -1.8; 5637 -2.4; 5955 -2.2; 6290 -1.0; 6644 -0.3; 7018 -0.8; 7414 -1.2; 7831 -1.2; 8272 -1.5; 8738 -1.9; 9230 -2.3; 9749 -2.4; 10298 -2.7; 10878 -3.2; 11490 -3.8; 12137 -4.4; 12821 -5.1; 13543 -5.9; 14305 -6.8; 15110 -7.7; 15961 -8.7; 16860 -9.7; 17809 -10.9; 18812 -12.1; 19871 -13.4)AUTOEQ") },
        { utf8(R"AUTOEQ(hifiman-sundara-post2020-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(HIFIMAN Sundara (post-2020 earpads))AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/HIFIMAN%20Sundara%20%28post-2020%20earpads%29/HIFIMAN%20Sundara%20%28post-2020%20earpads%29%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / HIFIMAN Sundara (post-2020 earpads)
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/HIFIMAN%20Sundara%20%28post-2020%20earpads%29/HIFIMAN%20Sundara%20%28post-2020%20earpads%29%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: dff4787253e6f6078ad09d6f4f435711b48e85f9b5ee3a5f525a7e5d8ece701c
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.3; 29 -0.5; 30 -0.7; 32 -1.0; 34 -1.2; 36 -1.4; 38 -1.5; 40 -1.7; 43 -1.9; 45 -2.1; 48 -2.4; 50 -2.6; 53 -2.9; 56 -3.1; 59 -3.2; 63 -3.4; 66 -3.5; 70 -3.7; 74 -3.8; 78 -3.9; 83 -4.1; 87 -4.2; 92 -4.4; 97 -4.6; 103 -4.8; 109 -5.0; 115 -5.3; 121 -5.5; 128 -5.8; 136 -6.1; 143 -6.2; 151 -6.4; 160 -6.6; 169 -6.8; 178 -7.0; 188 -7.3; 199 -7.5; 210 -7.6; 222 -7.6; 235 -7.6; 248 -7.6; 262 -7.6; 277 -7.5; 292 -7.4; 309 -7.4; 326 -7.3; 345 -7.2; 364 -7.2; 385 -7.2; 406 -7.2; 429 -7.2; 453 -7.0; 479 -6.8; 506 -6.5; 534 -6.3; 565 -6.3; 596 -6.6; 630 -6.8; 665 -7.0; 703 -7.2; 743 -7.4; 784 -7.5; 829 -7.7; 875 -7.9; 924 -8.0; 977 -7.9; 1032 -7.7; 1090 -7.4; 1151 -7.3; 1216 -7.3; 1284 -7.1; 1357 -6.8; 1433 -6.5; 1514 -6.1; 1599 -5.6; 1689 -5.2; 1784 -4.9; 1885 -4.8; 1991 -4.6; 2103 -4.4; 2221 -4.2; 2347 -4.2; 2479 -4.6; 2618 -5.1; 2766 -5.4; 2921 -5.7; 3086 -5.9; 3260 -6.0; 3443 -5.8; 3637 -5.6; 3842 -5.6; 4058 -5.8; 4287 -6.2; 4528 -6.5; 4783 -6.2; 5052 -5.5; 5337 -5.0; 5637 -4.8; 5955 -4.7; 6290 -5.3; 6644 -5.5; 7018 -4.9; 7414 -4.7; 7831 -4.8; 8272 -4.8; 8738 -4.8; 9230 -4.9; 9749 -5.1; 10298 -5.3; 10878 -5.7; 11490 -6.1; 12137 -6.6; 12821 -7.2; 13543 -7.8; 14305 -8.5; 15110 -9.2; 15961 -10.0; 16860 -10.9; 17809 -11.8; 18812 -12.8; 19871 -13.8)AUTOEQ") },
        { utf8(R"AUTOEQ(hifiman-edition-xs-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(HIFIMAN Edition XS)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/HIFIMAN%20Edition%20XS/HIFIMAN%20Edition%20XS%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / HIFIMAN Edition XS
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/HIFIMAN%20Edition%20XS/HIFIMAN%20Edition%20XS%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: c5a32c2b3758e955d1035ba7606d7a28aa035f507a874312ef2b25e698f423cb
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.3; 23 -0.4; 24 -0.5; 26 -0.7; 27 -0.7; 29 -0.9; 30 -1.0; 32 -1.1; 34 -1.2; 36 -1.4; 38 -1.5; 40 -1.6; 43 -1.7; 45 -1.9; 48 -2.1; 50 -2.3; 53 -2.5; 56 -2.7; 59 -2.8; 63 -3.0; 66 -3.2; 70 -3.5; 74 -3.7; 78 -3.8; 83 -4.0; 87 -4.1; 92 -4.2; 97 -4.4; 103 -4.6; 109 -4.9; 115 -5.1; 121 -5.4; 128 -5.6; 136 -5.8; 143 -6.0; 151 -6.2; 160 -6.4; 169 -6.5; 178 -6.7; 188 -6.8; 199 -6.8; 210 -6.7; 222 -6.5; 235 -6.4; 248 -6.3; 262 -6.2; 277 -6.3; 292 -6.3; 309 -6.4; 326 -6.4; 345 -6.4; 364 -6.5; 385 -6.5; 406 -6.4; 429 -6.1; 453 -5.7; 479 -5.3; 506 -5.1; 534 -5.2; 565 -5.5; 596 -5.7; 630 -5.8; 665 -5.6; 703 -5.2; 743 -4.7; 784 -4.8; 829 -5.3; 875 -5.8; 924 -5.9; 977 -5.5; 1032 -4.9; 1090 -4.5; 1151 -4.3; 1216 -3.8; 1284 -3.1; 1357 -2.5; 1433 -2.2; 1514 -2.0; 1599 -1.8; 1689 -1.6; 1784 -1.5; 1885 -1.5; 1991 -1.8; 2103 -2.2; 2221 -2.9; 2347 -4.0; 2479 -5.3; 2618 -6.4; 2766 -7.1; 2921 -7.6; 3086 -7.6; 3260 -7.2; 3443 -6.5; 3637 -5.8; 3842 -5.3; 4058 -4.7; 4287 -4.3; 4528 -4.5; 4783 -4.9; 5052 -5.2; 5337 -4.5; 5637 -3.6; 5955 -4.7; 6290 -6.1; 6644 -6.2; 7018 -5.3; 7414 -5.0; 7831 -5.3; 8272 -5.6; 8738 -5.8; 9230 -6.0; 9749 -6.2; 10298 -6.4; 10878 -6.9; 11490 -7.4; 12137 -8.0; 12821 -8.6; 13543 -9.3; 14305 -10.1; 15110 -10.9; 15961 -11.8; 16860 -12.7; 17809 -13.7; 18812 -14.7; 19871 -15.8)AUTOEQ") },
        { utf8(R"AUTOEQ(beyerdynamic-dt770-pro-80ohm-crinacle)AUTOEQ"),
          utf8(R"AUTOEQ(Beyerdynamic DT 770 Pro (80 Ohm))AUTOEQ"),
          utf8(R"AUTOEQ(crinacle)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/crinacle/GRAS%2043AG-7%20over-ear/Beyerdynamic%20DT%20770%20Pro%20%2880%20Ohm%29/Beyerdynamic%20DT%20770%20Pro%20%2880%20Ohm%29%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Beyerdynamic DT 770 Pro (80 Ohm)
# Measurement source: crinacle / GRAS 43AG-7 over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/crinacle/GRAS%2043AG-7%20over-ear/Beyerdynamic%20DT%20770%20Pro%20%2880%20Ohm%29/Beyerdynamic%20DT%20770%20Pro%20%2880%20Ohm%29%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 11baa26ad74fafdc9520776c8101ca972599a4fffb52f3814d027799966387e8
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -3.1; 21 -3.4; 22 -3.6; 23 -3.9; 24 -4.2; 26 -4.8; 27 -5.1; 29 -5.4; 30 -5.7; 32 -6.1; 34 -6.4; 36 -6.6; 38 -6.9; 40 -7.2; 43 -7.6; 45 -7.8; 48 -8.1; 50 -8.3; 53 -8.5; 56 -8.6; 59 -8.6; 63 -8.7; 66 -8.5; 70 -8.2; 74 -7.7; 78 -7.2; 83 -6.9; 87 -6.6; 92 -7.0; 97 -7.4; 103 -6.5; 109 -5.9; 115 -6.3; 121 -6.7; 128 -6.9; 136 -6.8; 143 -6.5; 151 -5.7; 160 -4.5; 169 -3.2; 178 -2.1; 188 -1.1; 199 -0.5; 210 -0.5; 222 -1.0; 235 -1.7; 248 -2.4; 262 -3.0; 277 -3.6; 292 -4.1; 309 -4.4; 326 -4.6; 345 -4.8; 364 -4.9; 385 -5.0; 406 -5.1; 429 -5.1; 453 -5.1; 479 -5.0; 506 -4.9; 534 -4.8; 565 -4.7; 596 -4.6; 630 -4.6; 665 -4.6; 703 -4.7; 743 -4.9; 784 -5.2; 829 -5.5; 875 -5.7; 924 -6.0; 977 -5.9; 1032 -5.6; 1090 -5.2; 1151 -5.0; 1216 -5.0; 1284 -5.1; 1357 -5.0; 1433 -4.8; 1514 -4.6; 1599 -4.6; 1689 -4.7; 1784 -4.8; 1885 -5.0; 1991 -5.3; 2103 -5.7; 2221 -5.9; 2347 -5.9; 2479 -5.6; 2618 -5.2; 2766 -4.7; 2921 -4.0; 3086 -3.0; 3260 -1.6; 3443 -0.2; 3637 -0.5; 3842 -2.0; 4058 -3.4; 4287 -4.8; 4528 -6.3; 4783 -7.5; 5052 -8.1; 5337 -8.5; 5637 -8.1; 5955 -7.4; 6290 -8.7; 6644 -9.4; 7018 -9.1; 7414 -8.7; 7831 -8.1; 8272 -7.2; 8738 -6.3; 9230 -5.7; 9749 -5.3; 10298 -5.1; 10878 -5.4; 11490 -5.7; 12137 -6.2; 12821 -6.8; 13543 -7.4; 14305 -8.2; 15110 -9.1; 15961 -10.1; 16860 -11.2; 17809 -12.4; 18812 -13.8; 19871 -15.2)AUTOEQ") },
        { utf8(R"AUTOEQ(beyerdynamic-dt990-pro-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Beyerdynamic DT 990 Pro)AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Beyerdynamic%20DT%20990%20Pro/Beyerdynamic%20DT%20990%20Pro%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Beyerdynamic DT 990 Pro
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Beyerdynamic%20DT%20990%20Pro/Beyerdynamic%20DT%20990%20Pro%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: 995de4268c06ab92ea3f771b7a54b79ffba648eb9552875ad2fce19f5a4a2fce
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.4; 29 -0.9; 30 -1.1; 32 -1.5; 34 -1.9; 36 -2.2; 38 -2.6; 40 -2.8; 43 -3.2; 45 -3.4; 48 -3.8; 50 -4.0; 53 -4.3; 56 -4.6; 59 -4.8; 63 -5.0; 66 -5.1; 70 -5.3; 74 -5.5; 78 -5.6; 83 -5.8; 87 -5.9; 92 -6.0; 97 -6.3; 103 -6.7; 109 -7.0; 115 -7.3; 121 -7.5; 128 -7.7; 136 -7.9; 143 -8.0; 151 -8.0; 160 -8.0; 169 -7.9; 178 -7.9; 188 -7.9; 199 -7.9; 210 -7.7; 222 -7.5; 235 -7.2; 248 -6.9; 262 -6.6; 277 -6.2; 292 -5.9; 309 -5.5; 326 -5.1; 345 -4.8; 364 -4.4; 385 -4.2; 406 -4.2; 429 -4.2; 453 -4.1; 479 -3.9; 506 -3.6; 534 -3.4; 565 -3.2; 596 -3.1; 630 -3.0; 665 -2.9; 703 -2.9; 743 -3.0; 784 -3.3; 829 -3.7; 875 -4.1; 924 -4.5; 977 -4.9; 1032 -5.1; 1090 -5.3; 1151 -5.4; 1216 -5.5; 1284 -5.5; 1357 -5.5; 1433 -5.3; 1514 -5.2; 1599 -5.1; 1689 -5.0; 1784 -4.9; 1885 -4.8; 1991 -4.7; 2103 -4.8; 2221 -4.9; 2347 -5.2; 2479 -5.6; 2618 -6.0; 2766 -6.3; 2921 -6.4; 3086 -6.2; 3260 -5.9; 3443 -5.7; 3637 -5.8; 3842 -6.2; 4058 -6.5; 4287 -6.6; 4528 -6.7; 4783 -7.1; 5052 -8.0; 5337 -9.5; 5637 -11.3; 5955 -12.2; 6290 -11.3; 6644 -9.8; 7018 -8.7; 7414 -9.5; 7831 -10.3; 8272 -10.5; 8738 -10.4; 9230 -10.5; 9749 -10.6; 10298 -10.8; 10878 -11.3; 11490 -11.9; 12137 -12.5; 12821 -13.2; 13543 -13.9; 14305 -14.7; 15110 -15.6; 15961 -16.5; 16860 -17.6; 17809 -18.7; 18812 -19.8; 19871 -21.0)AUTOEQ") },
        { utf8(R"AUTOEQ(beyerdynamic-dt1990-analytic-oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(Beyerdynamic DT 1990 (analytic earpads))AUTOEQ"),
          utf8(R"AUTOEQ(oratory1990)AUTOEQ"),
          utf8(R"AUTOEQ(AutoEq仓库预计算目标（见来源）)AUTOEQ"),
          utf8(R"AUTOEQ(https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Beyerdynamic%20DT%201990%20%28analytic%20earpads%29/Beyerdynamic%20DT%201990%20%28analytic%20earpads%29%20GraphicEQ.txt)AUTOEQ"),
          utf8(R"AUTOEQ(# AutoEq / Beyerdynamic DT 1990 (analytic earpads)
# Measurement source: oratory1990 / over-ear
# Target: AutoEq仓库预计算目标（见来源）
# Source: https://raw.githubusercontent.com/jaakkopasanen/AutoEq/7ae0f56d53074872b028649617a22bbb4232feb7/results/oratory1990/over-ear/Beyerdynamic%20DT%201990%20%28analytic%20earpads%29/Beyerdynamic%20DT%201990%20%28analytic%20earpads%29%20GraphicEQ.txt
# AutoEq commit: 7ae0f56d53074872b028649617a22bbb4232feb7
# Original GraphicEQ SHA-256: ca10d70b106c5919a7a8ee1d1d68d2a09c9f81812462949bfaf995fff3837c72
# MIT License - Copyright (c) 2018-2022 Jaakko Pasanen
GraphicEQ: 20 -0.2; 21 -0.2; 22 -0.2; 23 -0.2; 24 -0.2; 26 -0.2; 27 -0.2; 29 -0.2; 30 -0.2; 32 -0.3; 34 -0.5; 36 -0.7; 38 -0.8; 40 -1.0; 43 -1.2; 45 -1.4; 48 -1.6; 50 -1.8; 53 -2.0; 56 -2.2; 59 -2.3; 63 -2.6; 66 -2.8; 70 -3.0; 74 -3.2; 78 -3.4; 83 -3.5; 87 -3.7; 92 -4.0; 97 -4.3; 103 -4.7; 109 -5.1; 115 -5.4; 121 -5.7; 128 -6.0; 136 -6.4; 143 -6.6; 151 -6.9; 160 -7.2; 169 -7.4; 178 -7.6; 188 -7.9; 199 -8.0; 210 -8.1; 222 -8.2; 235 -8.2; 248 -8.1; 262 -8.0; 277 -7.9; 292 -7.7; 309 -7.5; 326 -7.4; 345 -7.2; 364 -7.1; 385 -6.9; 406 -6.8; 429 -6.7; 453 -6.5; 479 -6.3; 506 -6.2; 534 -6.0; 565 -5.8; 596 -5.7; 630 -5.6; 665 -5.5; 703 -5.4; 743 -5.3; 784 -5.2; 829 -5.1; 875 -5.1; 924 -5.2; 977 -5.2; 1032 -5.3; 1090 -5.4; 1151 -5.4; 1216 -5.4; 1284 -5.5; 1357 -5.4; 1433 -5.4; 1514 -5.3; 1599 -5.3; 1689 -5.2; 1784 -5.2; 1885 -5.2; 1991 -5.0; 2103 -4.9; 2221 -4.9; 2347 -5.0; 2479 -5.2; 2618 -5.4; 2766 -5.4; 2921 -5.2; 3086 -4.9; 3260 -4.5; 3443 -4.2; 3637 -3.8; 3842 -3.0; 4058 -1.6; 4287 -1.0; 4528 -2.3; 4783 -3.8; 5052 -5.2; 5337 -6.4; 5637 -6.9; 5955 -6.7; 6290 -7.0; 6644 -9.0; 7018 -10.4; 7414 -10.2; 7831 -10.2; 8272 -10.5; 8738 -10.5; 9230 -10.6; 9749 -10.7; 10298 -10.9; 10878 -11.2; 11490 -11.5; 12137 -11.9; 12821 -12.2; 13543 -12.6; 14305 -12.9; 15110 -13.3; 15961 -13.7; 16860 -14.1; 17809 -14.6; 18812 -15.0; 19871 -15.4)AUTOEQ") }
    };
    // AUTOEQ_CATALOG_END
    return profiles;
}

const HeadphoneProfile* findHeadphoneProfile(const juce::String& id)
{
    for (const auto& profile : headphoneProfiles())
        if (profile.id == id) return &profile;
    return nullptr;
}

juce::String headphoneProfileChoiceId(const HeadphoneProfile& profile, GraphicEqDesign::PhaseMode phase)
{
    if (!GraphicEqDesign::validPhase(phase)) return {};
    return juce::String(choicePrefix) + profile.id + ":" + GraphicEqDesign::phaseKey(phase);
}

bool parseHeadphoneProfileChoice(const juce::String& choice,
                                const HeadphoneProfile*& profile, GraphicEqDesign::PhaseMode& phase)
{
    using PhaseMode = GraphicEqDesign::PhaseMode;
    profile = nullptr; phase = PhaseMode::minimumPhase;
    if (!choice.startsWith(choicePrefix)) return false;
    const auto body = choice.substring(juce::String(choicePrefix).length());
    const auto separator = body.lastIndexOfChar(':');
    if (separator <= 0) return false;
    const auto mode = body.substring(separator + 1);
    if (mode != "minimum" && mode != "linear" && mode != "linear-short") return false;
    const auto* candidate = findHeadphoneProfile(body.substring(0, separator));
    if (candidate == nullptr) return false;
    profile = candidate;
    phase = mode == "linear-short" ? PhaseMode::shortLinearPhase
        : mode == "linear" ? PhaseMode::linearPhase : PhaseMode::minimumPhase;
    return true;
}

std::unique_ptr<Slot> makeHeadphoneProfile(PluginLibrary& library,
                                         const HeadphoneProfile& selected,
                                         GraphicEqDesign::PhaseMode phase, juce::String& error)
{
    error.clear();
    // Stable IDs resolve only to this pinned catalog, never to an arbitrary
    // caller-supplied source or a runtime network lookup.
    const auto* profile = findHeadphoneProfile(selected.id);
    if (profile == nullptr) { error = "Unknown headphone correction profile."; return {}; }
    GraphicEqCurve curve; std::string problem;
    const auto source = profile->sourceText.toStdString();
    if (!GraphicEqText::parse(source, curve, problem))
    { error = juce::String(problem); return {}; }
    auto slot = library.builtin("graphic-eq");
    auto* processor = slot ? dynamic_cast<GraphicEqProcessor*>(slot->processor.get()) : nullptr;
    const auto title = utf8("耳机校正 · ") + profile->model;
    if (!processor || !processor->setPhaseMode(phase, problem)
        || !processor->setCurve(curve, problem, source, title.toStdString()))
    { error = problem.empty() ? "Cannot configure the headphone Curve EQ." : juce::String(problem); return {}; }

    auto* metadata = new juce::DynamicObject;
    metadata->setProperty("id", profile->id);
    metadata->setProperty("model", profile->model);
    metadata->setProperty("provider", profile->measurementSource);
    metadata->setProperty("target", profile->target);
    metadata->setProperty("sourceUrl", profile->sourceUrl);
    if (!slot->sessionRecord.isObject()) slot->sessionRecord = new juce::DynamicObject;
    slot->sessionRecord.getDynamicObject()->setProperty("displayName", title);
    slot->sessionRecord.getDynamicObject()->setProperty("headphoneProfile", juce::var(metadata));
    return slot;
}
}
