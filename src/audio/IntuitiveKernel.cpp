#include "IntuitiveKernel.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <utility>
#include <vector>

namespace aura
{
namespace
{
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
constexpr std::uint32_t magic = 0x31505649u; // IVP1, then 48 little-endian binary32 targets.
constexpr double dbScale = 0.1151292546497022842;
using Settings = IntuitiveKernel::Settings;
using Descriptor = IntuitiveKernel::Descriptor;
// Aliases are search vocabulary, not claims that every author uses a word in
// the same way. Operations describe this original implementation specifically.
constexpr std::array<Descriptor, 48> descriptions{{
    {"depth", "纵向声场", "Stage Depth", "纵深 深远 后延 厅堂 深场 front-back deep scale", "正向增加远反射与淡尾；负向突出直达起音；纵深不是高度。", 0},
    {"width", "横向声场", "Stage Width", "宽阔 开扬 spread wide", "调整低频以上侧声道比例；负向收窄；单声道不凭空变宽。", 0},
    {"detail", "解析", "Detail", "解析力 高解析 高分辨率 明晰 细节 辨析 resolution resolving microdetail analytical", "轻提中高频与局部包络对比；负向柔化；不能恢复遗失细节。", 0},
    {"warmth", "温暖", "Warmth", "暖润 醇和 warm mellow", "低中频加重并联动少量柔和泛音；负向偏清瘦，可能减少厚度。", 0},
    {"space", "空间感", "Space", "立体 房间 规模感 厅堂 大场面 room spatial scale hall", "正向加入短早反射；负向收紧侧向与持续声，不移除原录音混响。", 0},
    {"refinement", "素质感", "Refinement", "精致 高级感 细腻 polished refined delicacy quality", "平顺存在感、空气与起音轮廓；负向较粗锐；不是保真或音质评分。", 0},
    {"dynamics", "动态", "Dynamic Contrast", "强弱 起伏 macro contrast", "改变慢包络强弱对比；负向较凝实；不恢复削掉的峰值或改变速度。", 0},
    {"ambience", "氛围感", "Ambience", "堂音 湿润 atmospheric wet", "正向加入阻尼扩散尾音；负向压低持续与侧向成分，可能丢失尾韵。", 0},
    {"brightness", "明亮", "Brilliance", "清亮 鲜亮 bright brilliant", "改变约5kHz附近的宽频能量；过量可能突出齿音。", 1},
    {"air", "空气感", "Air", "通风 飘逸 光泽 晶莹 airy open top sheen sparkle", "改变最高两个固定频带的能量；也会改变已有底噪。", 1},
    {"sweetness", "甜润", "Sweetness", "甘甜 悦耳 sweet honey", "轻提中频、收敛上中频边缘并柔化起音；负向反之。", 1},
    {"silk", "丝滑", "Silk", "柔丝 细腻 silky satin delicacy delicate", "减轻高频短促边缘并调整高频光泽；负向更锋利。", 1},
    {"body", "厚度", "Body", "肉感 醇厚 full-bodied gutsy", "改变约220至1300Hz宽频支撑；过量会厚重或箱声。", 1},
    {"density", "密度", "Density", "扎实 实心 dense solid", "轻抬中低频并缩小慢包络对比；负向较疏朗，不增加信息量。", 1},
    {"richness", "丰润", "Richness", "丰厚 浓郁 光泽 rich lush sheen", "联动低中频、延音与少量泛音；负向较清淡，可能薄。", 1},
    {"liquid", "流畅", "Liquid", "流动 润泽 fluid flowing", "收敛上中频并稍延续持续成分；负向更干脆，非重排节拍。", 1},
    {"extension", "下潜", "Sub Depth", "低频延伸 deep bass sub extension", "主要改变35Hz附近现有成分；不能产生真实缺失的低频。", 2},
    {"weight", "低频量感", "Bass Weight", "分量 重量 下盘 底盘 权威感 bottom bass mass foundation authority", "改变35至220Hz低频分量；与温暖和厚度叠加，需留余量。", 2},
    {"punch", "低频弹跳", "Bass Punch", "弹性 弹跳 bouncy kick", "突出90Hz附近与低频快包络；负向较软，不等于全频起音。", 2},
    {"slam", "冲击力", "Slam", "拳感 爆发 impact visceral", "低频重量、宽频起音及慢对比联动；负向较克制。", 2},
    {"tightness", "收放", "Tightness", "紧致 控制力 tight controlled", "压低低频堆积与持续声、强调低频起音；负向较松，非硬件阻尼。", 2},
    {"elasticity", "弹性", "Elasticity", "回弹 spring elastic", "联动低频快慢包络与少量延音；负向更平整，可能改变律动感。", 2},
    {"texture", "纹理", "Texture", "颗粒 质地 grain textured", "突出中低频纹理与局部包络；负向较细软，不分离乐器。", 2},
    {"bloom", "蓬松", "Bloom", "膨松 绽放 billow bloom", "增加低中频延续和少量扩散尾音；负向收敛，过量会黏连。", 2},
    {"focus", "结像凝聚", "Image Focus", "聚焦 口型 pinpoint imaging", "收紧中频侧向并突出中频轮廓；负向较散，可能缩窄舞台。", 3},
    {"separation", "分离度", "Separation", "分明 分辨 separated distinct", "减轻中低频拥挤、增加侧向与起音差别；不做源分离。", 3},
    {"layering", "层次感", "Layering", "前后排列 立体层次 layered", "以快慢包络调制反射与直达对比；负向较平面，不重排各件乐器。", 3},
    {"openness", "开放感", "Openness", "开阔 松开 open spacious", "联动侧向展开、空气频带与短反射；负向内聚。", 3},
    {"presence", "存在感", "Presence", "前排 鲜明 present upfront", "突出约1至3kHz及直接起音；负向退后，可能变尖。", 3},
    {"distance", "距离感", "Distance", "远近 recessed distant", "正向降低存在频带、增加远反射；负向贴近；不表示实际米数。", 3},
    {"envelopment", "包围感", "Envelopment", "环抱 沉浸 离箱感 脱箱 脱头 immersive surrounding out-of-head externalization", "正向增加扩散侧声和晚期场；负向集中；不保证离箱或脱头。", 3},
    {"height", "高度感", "Elevation Impression", "垂直 上扬 lofty elevation", "仅改变新增反射的频谱峰谷；负向反向塑形；非个人HRTF或高度保证。", 3},
    {"naturalness", "自然感", "Naturalness", "平衡 中性 松弛 从容 宽松 balanced unforced effortless relaxed", "温和收敛低高两端与起音夸张；负向更鲜明；不是自动校准。", 4},
    {"analog", "模拟韵味", "Analogue Character", "胆味 模拟味 analogue euphonic", "轻度低中频倾斜、柔化起音并加入受控泛音；负向偏冷，非设备仿真。", 4},
    {"roundness", "圆润", "Roundness", "圆滑 丰满 rounded", "轻提中低频并柔化短峰；负向边缘更硬。", 4},
    {"crispness", "清脆", "Crispness", "锐利 清晰 crisp etched", "提高上中频与短时起音；负向柔软，可能突出录音瑕疵。", 4},
    {"transparency", "透明", "Transparency", "通透 去雾 transparent clear", "减轻约220至550Hz持续堆积，保留起音；负向较厚雾。", 4},
    {"cleanliness", "洁净", "Cleanliness", "干净 整洁 clean tidy", "减少低频隆隆与持续拖尾并轻收静隙；负向更松散，非通用去噪。", 4},
    {"blackness", "背景黑", "Quiet Background", "黑底 静谧 black background", "正向衰减低电平间隙；负向浮现静处并略增空气；会改变弱音。", 4},
    {"smoothness", "顺滑", "Smoothness", "耐听 平顺 smooth mellow", "收敛中高频宽带与快速起伏；负向更粗锐，不宣称移除所有失真。", 4},
    {"liveliness", "活生感", "Liveliness", "鲜活 灵动 engaging lively", "存在频带、起音和局部对比轻度联动；负向较安静克制。", 5},
    {"musicality", "乐感", "Musicality", "音乐味 乐趣 有机 musical involvement organic", "温和甜润中频、低频弹性与持续声组合；负向较冷静，不改变演奏节拍。", 5},
    {"coherence", "融合", "Cohesion", "整体 胶合 连贯 glue coherent cohesive organic", "轻收侧向与慢强弱对比、保留中频支撑；负向分散，非相位校准。", 5},
    {"speed", "速度感", "Speed", "敏捷 迅速 fast nimble", "缩短持续声并轻提高频起音；负向较缓，不改变播放速率。", 5},
    {"attack", "起音", "Attack", "瞬态 凌厉 transient leading edge", "主要改变全频快慢包络差形成的起音；负向软化，不是峰值限制。", 5},
    {"microdynamics", "微动态", "Microcontrast", "细小起伏 呼吸 nuance microdynamic", "局部快慢包络对比与弱音显著性联动；负向趋平，不恢复遗失细节。", 5},
    {"drive", "驱动力", "Drive", "推动 劲道 driven authority", "受控残差泛音配合低频与包络冲劲；负向内敛，非功放功率。", 5},
    {"prat", "节奏感", "PRaT", "步伐 韵律 pace rhythm timing", "低频收尾和起音重音联动；负向更舒展，不检测或改变BPM。", 5}
}};

enum Dimension : std::size_t
{
    bass35, bass90, low220, low550, mid1300, presence2700, edge5000, sheen8500, air12500,
    width, focus, attack, contrast, sustain, bassAttack, quiet,
    nearWet, farWet, lateWet, height, layering, diffuseWidth, feedback, damping, headroom, dimensions
};
using Physical = std::array<double, dimensions>;
bool neutral(const Settings &s) noexcept
{
    return std::all_of(s.begin(), s.end(), [](float value) { return value == 0; });
}
Physical targetsFor(const Settings &s, double rate) noexcept
{
    Physical p{};
    auto add = [&](std::size_t index, std::initializer_list<std::pair<Dimension, double>> contributions)
    {
        for (const auto &item : contributions) p[item.first] += double(s[index]) * item.second;
    };
    auto positive = [&](std::size_t index) { return std::max(0., double(s[index])); };
    // Each row has its own physical direction. These are bounded artistic
    // voicings, not forty-eight cascaded processors or synonymous dummy knobs.
    add(0, {{presence2700,-.8},{width,.05},{attack,-.035},{layering,.12}});
    p[farWet] += .055*positive(0); p[lateWet] += .018*positive(0);
    add(1, {{width,.55},{focus,-.035}});
    add(2, {{presence2700,.55},{edge5000,.75},{air12500,.15},{attack,.07},{quiet,-.035}});
    add(3, {{bass90,.45},{low220,1.25},{low550,.35},{edge5000,-.35}});
    add(4, {{width,.08},{sustain,.04},{diffuseWidth,.07}}); p[nearWet] += .09*positive(4);
    add(5, {{presence2700,-.32},{edge5000,-.85},{air12500,.45},{attack,-.025}});
    add(6, {{contrast,.22},{attack,.045}});
    add(7, {{width,.07},{sustain,.08},{diffuseWidth,.12}}); p[lateWet] += .10*positive(7);
    add(8, {{presence2700,.25},{edge5000,2.5},{sheen8500,.45}});
    add(9, {{sheen8500,.65},{air12500,2.7}});
    add(10, {{mid1300,.8},{presence2700,-.4},{edge5000,-.65},{sustain,.025}});
    add(11, {{edge5000,-1.15},{sheen8500,.2},{attack,-.065}});
    add(12, {{low220,.7},{low550,1.8},{mid1300,.55}});
    add(13, {{bass90,.3},{low550,.75},{mid1300,.35},{contrast,-.13},{sustain,.065}});
    add(14, {{low220,.7},{low550,.8},{air12500,.25},{sustain,.06}});
    add(15, {{presence2700,-.55},{edge5000,-.35},{sustain,.10},{attack,-.035}});
    add(16, {{bass35,3.0},{bass90,-.15}});
    add(17, {{bass35,.9},{bass90,2.3},{low220,.45}});
    add(18, {{bass90,1.0},{low220,-.25},{bassAttack,.18}});
    add(19, {{bass35,.5},{bass90,1.0},{attack,.105},{contrast,.075}});
    add(20, {{bass35,-.45},{low220,-.9},{bassAttack,.16},{sustain,-.12}});
    add(21, {{bass90,.35},{low220,.2},{bassAttack,.14},{sustain,.075}});
    add(22, {{low550,.35},{mid1300,.6},{presence2700,.25},{attack,.08}});
    add(23, {{low220,.6},{low550,.35},{sustain,.16}}); p[lateWet] += .024*positive(23);
    add(24, {{mid1300,.22},{focus,.42},{width,-.055}});
    add(25, {{low550,-.65},{width,.23},{focus,-.06},{attack,.055}});
    add(26, {{low550,-.22},{attack,.035},{layering,.35},{diffuseWidth,.08}}); p[farWet] += .038*positive(26);
    add(27, {{air12500,.75},{width,.20},{diffuseWidth,.1}}); p[nearWet] += .022*positive(27);
    add(28, {{mid1300,.4},{presence2700,1.65},{attack,.045},{layering,-.12}});
    add(29, {{presence2700,-1.25},{edge5000,-.4},{attack,-.04},{layering,.18}}); p[farWet] += .07*positive(29);
    add(30, {{width,.11},{diffuseWidth,.38},{sustain,.025}}); p[lateWet] += .06*positive(30);
    // Height is reflection-only, with both signs creating a small audible
    // branch. It changes a generic spectral impression, never a claimed HRTF.
    add(31, {{height,.42},{diffuseWidth,.025}}); p[farWet] += .037*std::abs(double(s[31]));
    add(32, {{bass35,-.2},{low550,.25},{edge5000,-.5},{attack,-.025}});
    add(33, {{low220,.75},{low550,.3},{sheen8500,-.45},{attack,-.04}});
    add(34, {{low220,.45},{mid1300,.2},{edge5000,-.35},{attack,-.12}});
    add(35, {{presence2700,.35},{edge5000,1.05},{attack,.16}});
    add(36, {{low220,-.7},{low550,-1.15},{air12500,.3},{sustain,-.03}});
    add(37, {{bass35,-.8},{low220,-.4},{sustain,-.08},{quiet,.07}});
    add(38, {{air12500,-.15},{quiet,.42},{sustain,-.025}});
    add(39, {{presence2700,-.45},{edge5000,-1.15},{sheen8500,-.2},{attack,-.065}});
    add(40, {{presence2700,.7},{sheen8500,.25},{attack,.075},{contrast,.055}});
    add(41, {{bass90,.25},{mid1300,.45},{edge5000,-.25},{bassAttack,.065},{sustain,.035}});
    add(42, {{low550,.35},{width,-.14},{focus,.08},{contrast,-.11},{sustain,.04}});
    add(43, {{low220,-.25},{edge5000,.3},{attack,.10},{sustain,-.18}});
    add(44, {{attack,.25},{contrast,.015}});
    add(45, {{presence2700,.15},{attack,.11},{contrast,.075},{quiet,-.12}});
    add(46, {{bass90,.4},{mid1300,.25},{attack,.065},{contrast,.045}});
    add(47, {{bass90,.2},{low220,-.35},{bassAttack,.13},{attack,.065},{sustain,-.10}});

    double spectralLoad = 0;
    for (std::size_t n = 0; n < 9; ++n)
    {
        p[n] = std::exp(std::clamp(p[n], -6., 6.) * dbScale) - 1.;
        spectralLoad += std::abs(p[n]);
    }
    p[width] = std::clamp(1. + p[width], .4, 1.7);
    p[focus] = std::clamp(p[focus], -.5, .5);
    p[attack] = std::clamp(p[attack], -.3, .3);
    p[contrast] = std::clamp(p[contrast], -.25, .25);
    p[sustain] = std::clamp(p[sustain], -.25, .25);
    p[bassAttack] = std::clamp(p[bassAttack], -.25, .25);
    p[quiet] = std::clamp(p[quiet], -.3, .45);
    p[height] = std::clamp(p[height], -.5, .5);
    p[layering] = std::clamp(p[layering], -.4, .4);
    p[diffuseWidth] = std::clamp(1. + p[diffuseWidth], .5, 1.5);
    const double wet = p[nearWet] + p[farWet] + p[lateWet];
    if (wet > .25) for (const auto n : {nearWet, farWet, lateWet}) p[n] *= .25 / wet;
    p[feedback] = std::clamp(.30 + .12*positive(7) + .04*positive(23), .25, .55);
    const double dampingAt48k = std::clamp(.35 + .18*positive(0) + .15*positive(29) - .15*positive(9), .15, .8);
    // Keep the late-field filter's decay per second as the sample period changes.
    // Convert per target so the audio loop only ramps the resulting coefficient.
    p[damping] = rate == 48000. ? dampingAt48k : std::pow(dampingAt48k, 48000. / rate);
    // Modest artistic headroom is deterministic target compensation. It is
    // neither a peak ceiling nor a measured equal-loudness correction.
    p[headroom] = 1. / std::sqrt(1. + .10*spectralLoad + .10*std::abs(p[width]-1.)
        + .08*(std::abs(p[attack])+std::abs(p[contrast])+std::abs(p[bassAttack])));
    return p;
}
std::uint32_t readLE(const std::uint8_t *bytes) noexcept
{
    std::uint32_t value = 0;
    for (int n = 0; n < 4; ++n) value |= std::uint32_t(bytes[n]) << (8*n);
    return value;
}
void writeLE(std::uint8_t *bytes, std::uint32_t value) noexcept
{
    for (int n = 0; n < 4; ++n) bytes[n] = std::uint8_t(value >> (8*n));
}
bool finiteFloat(float value) noexcept
{
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
}
void clear(float *left, float *right, std::size_t frames) noexcept
{
    if (left) std::fill_n(left, frames, 0.f);
    if (right) std::fill_n(right, frames, 0.f);
}
struct Biquad
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    std::array<double, 2> z1{}, z2{};
    std::array<double, 2> tick(const std::array<double, 2> &input) noexcept
    {
        std::array<double, 2> output;
        for (std::size_t channel = 0; channel < output.size(); ++channel)
        {
            output[channel] = b0*input[channel] + z1[channel];
            z1[channel] = b1*input[channel] - a1*output[channel] + z2[channel];
            z2[channel] = b2*input[channel] - a2*output[channel];
        }
        return output;
    }
    void reset() noexcept { z1 = z2 = {}; }
    static Biquad make(double hz, double rate, bool lowpass) noexcept
    {
        const double w = 2.*std::numbers::pi_v<double>*std::min(hz, rate*.40)/rate;
        const double c = std::cos(w), alpha = std::sin(w)/(2.*.7071067811865476), a0 = 1.+alpha;
        if (lowpass) return {(1.-c)*.5/a0, (1.-c)/a0, (1.-c)*.5/a0, -2.*c/a0, (1.-alpha)/a0};
        return {alpha/a0, 0, -alpha/a0, -2.*c/a0, (1.-alpha)/a0};
    }
};
double follow(double input, double previous, double attackPole, double releasePole) noexcept
{
    const double pole = input > previous ? attackPole : releasePole;
    return previous + (input-previous)*(1.-pole);
}
} // namespace

struct IntuitiveKernel::State
{
    Settings requested{};
    Physical current{}, target{}, step{};
    std::array<Biquad, 9> bands{};
    Biquad low, reflectedLow, reflectedHigh;
    std::array<std::vector<double>, 2> early;
    std::array<std::vector<double>, 4> late;
    std::array<std::size_t, 4> latePosition{}, earlyTaps{};
    std::array<double, 4> lateFiltered{};
    std::size_t earlyPosition = 0;
    double rate = 0, fast = 0, slow = 0, average = 0, lowFast = 0, lowSlow = 0;
    double fastAttack = 0, fastRelease = 0, slowAttack = 0, slowRelease = 0, averagePole = 0;
    double lowAttack = 0, lowRelease = 0;
    int rampLength = 1, remaining = 0;
    bool failed = false, neutralWanted = true;

    void reset() noexcept
    {
        for (auto &filter : bands) filter.reset();
        low.reset(); reflectedLow.reset(); reflectedHigh.reset();
        for (auto &channel : early) std::fill(channel.begin(), channel.end(), 0.);
        for (auto &line : late) std::fill(line.begin(), line.end(), 0.);
        earlyPosition = 0; latePosition = {}; lateFiltered = {};
        fast = slow = average = lowFast = lowSlow = 0;
        current = target; step = {}; remaining = 0;
    }
};

const std::array<IntuitiveKernel::Descriptor, 48> &IntuitiveKernel::descriptors() noexcept { return descriptions; }
bool IntuitiveKernel::validRate(double rate) noexcept
{
    return std::isfinite(rate) && rate >= minimumSampleRate && rate <= maximumSampleRate;
}
bool IntuitiveKernel::validSettings(const Settings &s) noexcept
{
    return std::all_of(s.begin(), s.end(), [](float value) { return finiteFloat(value) && value >= -1 && value <= 1; });
}
IntuitiveKernel::Settings IntuitiveKernel::canonical(const Settings &s) noexcept
{
    Settings result{};
    for (std::size_t n = 0; n < s.size(); ++n) result[n] = float(std::round(double(s[n])*1000.)/1000.);
    return result;
}
bool IntuitiveKernel::encodeState(const Settings &s, std::array<std::uint8_t, stateSize> &bytes) noexcept
{
    if (!validSettings(s)) return false;
    const auto values = canonical(s);
    writeLE(bytes.data(), magic);
    for (std::size_t n = 0; n < values.size(); ++n) writeLE(bytes.data()+4+4*n, std::bit_cast<std::uint32_t>(values[n]));
    return true;
}
bool IntuitiveKernel::decodeState(const void *data, std::size_t size, Settings &output) noexcept
{
    if (!data || size != stateSize) return false;
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    if (readLE(bytes) != magic) return false;
    Settings candidate{};
    for (std::size_t n = 0; n < candidate.size(); ++n) candidate[n] = std::bit_cast<float>(readLE(bytes+4+4*n));
    if (!validSettings(candidate)) return false;
    output = canonical(candidate);
    return true;
}
std::array<float, 4> IntuitiveKernel::colourTargets(const Settings &settings) noexcept
{
    if (!validSettings(settings))
    {
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        return {nan,nan,nan,nan};
    }
    const auto s = canonical(settings);
    const double amount = std::clamp(.18*std::abs(double(s[3])) + .24*std::abs(double(s[14]))
        + .30*std::abs(double(s[33])) + .40*std::abs(double(s[46])), 0., 1.);
    const double bias = std::clamp(.035*double(s[3]) + .045*double(s[14]) + .06*double(s[33]) + .025*double(s[46]), -.12, .12);
    return {float(9.*amount), float(bias), float(.18*amount), 0.f};
}
IntuitiveKernel::IntuitiveKernel() = default;
IntuitiveKernel::~IntuitiveKernel() = default;
bool IntuitiveKernel::prepare(const Settings &settings, double rate) noexcept
{
    release();
    if (!validSettings(settings) || !validRate(rate)) return false;
    try
    {
        auto next = std::make_unique<State>();
        next->rate = rate; next->requested = canonical(settings); next->target = targetsFor(next->requested, rate);
        next->neutralWanted = neutral(next->requested); next->rampLength = std::max(1, int(std::round(rate*.02)));
        constexpr std::array<double, 9> hz{35,90,220,550,1300,2700,5000,8500,12500};
        for (std::size_t n = 0; n < hz.size(); ++n) next->bands[n] = Biquad::make(hz[n],rate,false);
        next->low = Biquad::make(180,rate,true);
        next->reflectedLow = Biquad::make(2400,rate,true);
        next->reflectedHigh = Biquad::make(7000,rate,true);
        for (auto &channel : next->early) channel.resize(std::size_t(std::ceil(rate*.025))+2,0.);
        constexpr std::array<double, 4> earlySeconds{.0041,.0079,.0137,.0233};
        constexpr std::array<double, 4> lateSeconds{.0297,.0371,.0411,.0437};
        for (std::size_t n = 0; n < 4; ++n)
        {
            next->earlyTaps[n] = std::max(std::size_t(1),std::size_t(std::round(rate*earlySeconds[n])));
            next->late[n].resize(std::max(std::size_t(1),std::size_t(std::round(rate*lateSeconds[n]))),0.);
        }
        auto pole = [&](double seconds) { return std::exp(-1./(seconds*rate)); };
        next->fastAttack = pole(.002); next->fastRelease = pole(.012);
        next->slowAttack = pole(.040); next->slowRelease = pole(.100);
        next->averagePole = pole(.320); next->lowAttack = pole(.010); next->lowRelease = pole(.080);
        next->reset(); state = std::move(next); return true;
    }
    catch (...) { return false; }
}
bool IntuitiveKernel::setSettings(const Settings &settings) noexcept
{
    if (!state || state->failed) return false;
    auto &s = *state;
    // The stored target was already validated and canonicalised. Unchanged
    // controls do not need another scan and rounding pass on each audio block.
    if (settings == s.requested) return true;
    if (!validSettings(settings)) return false;
    const auto value = canonical(settings);
    if (value == s.requested) return true;
    s.requested = value; s.target = targetsFor(value, s.rate); s.neutralWanted = neutral(value);
    s.remaining = s.rampLength;
    for (std::size_t n = 0; n < dimensions; ++n) s.step[n] = (s.target[n]-s.current[n])/double(s.remaining);
    return true;
}
bool IntuitiveKernel::process(float *left, float *right, std::size_t frames) noexcept
{
    auto fail = [&]
    {
        clear(left,right,frames);
        if (state) state->failed = true;
        return false;
    };
    if (!state || state->failed || !left || !right) return fail();
    for (std::size_t frame = 0; frame < frames; ++frame)
        if (!finiteFloat(left[frame]) || !finiteFloat(right[frame])) return fail();
    auto &s = *state;
    const auto earlyLength = s.early[0].size();
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        if (s.remaining > 0)
        {
            for (std::size_t n = 0; n < dimensions; ++n) s.current[n] += s.step[n];
            if (--s.remaining == 0) s.current = s.target;
        }
        const auto &p = s.current;
        const std::array<double, 2> input{left[frame],right[frame]};
        std::array<double, 2> toned = input, centreBand{};
        const auto bass = s.low.tick(input);
        for (std::size_t n = 0; n < s.bands.size(); ++n)
        {
            const auto band = s.bands[n].tick(input);
            for (std::size_t channel = 0; channel < band.size(); ++channel)
            {
                toned[channel] += p[n]*band[channel];
                if (n == mid1300 || n == presence2700) centreBand[channel] += .5*band[channel];
            }
        }
        const double peak = std::max(std::abs(toned[0]),std::abs(toned[1]));
        const double lowPeak = std::max(std::abs(bass[0]),std::abs(bass[1]));
        s.fast = follow(peak,s.fast,s.fastAttack,s.fastRelease);
        s.slow = follow(peak,s.slow,s.slowAttack,s.slowRelease);
        s.average += (peak-s.average)*(1.-s.averagePole);
        s.lowFast = follow(lowPeak,s.lowFast,s.lowAttack,s.fastRelease);
        s.lowSlow = follow(lowPeak,s.lowSlow,s.slowAttack,s.lowRelease);
        // Keep all followers warm while omitting divisions that cannot
        // contribute to the current sample. A later ramp can use the history.
        const double transient = p[attack] != 0. || p[sustain] != 0. || p[layering] != 0.
            ? std::clamp((s.fast-s.slow)/(s.slow+1e-12),-1.,1.) : 0.;
        const double contrastValue = p[contrast] != 0.
            ? std::clamp((s.slow-s.average)/(s.average+1e-12),-1.,1.) : 0.;
        const double lowTransient = p[bassAttack] != 0.
            ? std::clamp((s.lowFast-s.lowSlow)/(s.lowSlow+1e-12),-1.,1.) : 0.;
        const double sustainValue = std::max(0.,-transient);
        const double envelopeGain = std::clamp(1.+p[attack]*transient+p[contrast]*contrastValue+p[sustain]*sustainValue,
                                               .7079457843841379,1.4125375446227544);
        const double quietGain = p[quiet] != 0. ? 1.-p[quiet]*(.001/(s.average+.001)) : 1.;
        for (std::size_t channel = 0; channel < 2; ++channel)
            toned[channel] = (toned[channel]+p[bassAttack]*lowTransient*bass[channel])*envelopeGain*quietGain;
        const double mid = .5*(toned[0]+toned[1]), side = .5*(toned[0]-toned[1]);
        const double lowSide = .5*(bass[0]-bass[1]);
        const double focusedSide = lowSide+(side-lowSide)*p[width]-.5*p[focus]*(centreBand[0]-centreBand[1]);
        const std::array<double, 2> direct{mid+focusedSide,mid-focusedSide};
        const auto tapPosition = [&](std::size_t tap)
        {
            // Both channels share this cursor and length. Prepare keeps each
            // delay shorter than the ring, so at most one wrap is needed.
            const auto position = s.earlyPosition + earlyLength - s.earlyTaps[tap];
            return position >= earlyLength ? position - earlyLength : position;
        };
        const auto nearFirst = tapPosition(0), nearSecond = tapPosition(1);
        const auto farFirst = tapPosition(2), farSecond = tapPosition(3);
        const auto &earlyLeft = s.early[0], &earlyRight = s.early[1];
        std::array<double, 2> reflected{
            p[nearWet]*(.65*earlyLeft[nearFirst]+.35*earlyRight[nearSecond])+p[farWet]*(.5*earlyRight[farFirst]+.5*earlyLeft[farSecond]),
            p[nearWet]*(.65*earlyRight[nearFirst]+.35*earlyLeft[nearSecond])+p[farWet]*(.5*earlyLeft[farFirst]+.5*earlyRight[farSecond])};
        std::array<double, 4> line{};
        for (std::size_t n = 0; n < 4; ++n)
        {
            const double read = s.late[n][s.latePosition[n]];
            s.lateFiltered[n] += (read-s.lateFiltered[n])*(1.-p[damping]);
            line[n] = s.lateFiltered[n];
        }
        reflected[0] += p[lateWet]*.5*(line[0]+line[1]-line[2]-line[3]);
        reflected[1] += p[lateWet]*.5*(line[0]-line[1]+line[2]-line[3]);
        const auto roomLow = s.reflectedLow.tick(reflected), roomHigh = s.reflectedHigh.tick(reflected);
        for (std::size_t channel = 0; channel < reflected.size(); ++channel)
        {
            const double low = roomLow[channel], high = roomHigh[channel];
            reflected[channel] += p[height]*((reflected[channel]-high)-.7*(high-low));
            reflected[channel] *= 1.+p[layering]*transient;
        }
        const double roomMid = .5*(reflected[0]+reflected[1]);
        const double roomSide = .5*(reflected[0]-reflected[1])*p[diffuseWidth];
        const std::array<double, 2> output{p[headroom]*(direct[0]+roomMid+roomSide),p[headroom]*(direct[1]+roomMid-roomSide)};
        const bool passthrough = s.neutralWanted && s.remaining == 0;
        if (!passthrough) for (const auto value : output)
            if (!std::isfinite(value) || std::abs(value)>double(std::numeric_limits<float>::max())) return fail();
        // Histories advance even when all macros are neutral. Preserve the
        // original float bits after all twenty-millisecond target ramps settle.
        if (!passthrough)
        {
            left[frame] = float(output[0]); right[frame] = float(output[1]);
        }
        s.early[0][s.earlyPosition] = direct[0]; s.early[1][s.earlyPosition] = direct[1];
        if (++s.earlyPosition == earlyLength) s.earlyPosition = 0;
        const std::array<double, 4> fed{
            .5*(line[0]+line[1]+line[2]+line[3]), .5*(line[0]-line[1]+line[2]-line[3]),
            .5*(line[0]+line[1]-line[2]-line[3]), .5*(line[0]-line[1]-line[2]+line[3])};
        const std::array<double, 4> injection{.25*direct[0],.25*direct[1],.125*(direct[0]+direct[1]),.125*(direct[0]-direct[1])};
        for (std::size_t n = 0; n < 4; ++n)
        {
            s.late[n][s.latePosition[n]] = injection[n]+p[feedback]*fed[n];
            if (++s.latePosition[n] == s.late[n].size()) s.latePosition[n] = 0;
        }
    }
    return true;
}
void IntuitiveKernel::reset() noexcept { if (state) state->reset(); }
void IntuitiveKernel::release() noexcept { state.reset(); }
bool IntuitiveKernel::isPrepared() const noexcept { return bool(state); }
double IntuitiveKernel::sampleRate() const noexcept { return state ? state->rate : 0.; }
} // namespace aura
