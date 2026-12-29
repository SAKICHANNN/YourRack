#include "TransparentToneKernel.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace aura
{
namespace
{
using Kernel = TransparentToneKernel;
constexpr std::array<Kernel::Descriptor, Kernel::controlCount> controls{{
    {"warmth", "温暖", "Warmth", "暖润 醇和 warm mellow", "180Hz低架±3dB；纯音色，不加入泛音或压缩。", EqBandType::lowShelf,180,1},
    {"body", "厚度", "Body", "饱满 实体感 full fullness", "350Hz宽钟形±3dB，Q0.7；改变低中频厚度。", EqBandType::bell,350,.7f},
    {"brightness", "明亮", "Brightness", "光亮 鲜明 bright brilliance", "3.5kHz高架±3dB；可能突出齿音，不是新增解析。", EqBandType::highShelf,3500,1},
    {"air", "空气感", "Air", "通透 光泽 airy sheen sparkle", "10kHz高架±3dB；不重建源中缺失的高频。", EqBandType::highShelf,10000,1},
    {"extension", "低频延伸", "Bass Extension", "下潜 深潜 sub bass reach", "45Hz低架±3dB；改变已有超低频，不扩展硬件能力。", EqBandType::lowShelf,45,1},
    {"weight", "低频分量", "Bass Weight", "下盘 底盘 权威感 foundation authority", "90Hz宽钟形±3dB，Q0.7；不加入包络或软削波。", EqBandType::bell,90,.7f}
}};

// All supported nonidentity RBJ sections have distinct conjugate poles. The
// infinite impulse tail is r^n*(A*cos(n theta)+B*sin(n theta)). Weighted
// Cauchy--Schwarz and a geometric series bound its absolute sum in closed form:
// sqrt((R^2/(2(1-r)) + Re((A-iB)^2/(1-r*exp(2i theta)))/2)/(1-r)).
// A short exact prefix sharpens high-frequency bounds; NO truncated-tail
// assumption, sampled frequency maximum or long impulse simulation is used.
double impulseBound(const EqCoefficients &c) noexcept
{
    if (!(c.a2 > 0 && c.a2 < 1)) return std::numeric_limits<double>::quiet_NaN();
    const double r = std::sqrt(c.a2), decay = 1-r, cosine = -c.a1/(2*r);
    if (!(decay > 0 && std::abs(cosine) < 1)) return std::numeric_limits<double>::quiet_NaN();
    const double sine = std::sqrt((1-cosine)*(1+cosine));
    double previous2 = 0, previous = 0, prefix = 0;
    constexpr int prefixLength = 16;
    for (int n = 0; n < prefixLength; ++n)
    {
        const double numerator = n == 0 ? c.b0 : n == 1 ? c.b1 : n == 2 ? c.b2 : 0;
        const double value = numerator-c.a1*previous-c.a2*previous2;
        prefix += std::abs(value); previous2 = previous; previous = value;
    }
    const double first = -c.a1*previous-c.a2*previous2;
    const double second = -c.a1*first-c.a2*previous;
    const double a = first, b = (second/r-first*cosine)/sine;
    const double realDen = 1-r*(cosine*cosine-sine*sine), imagDen = -2*r*cosine*sine;
    const double realSquare = a*a-b*b, imagSquare = -2*a*b;
    const double geometric = (realSquare*realDen+imagSquare*imagDen)/(realDen*realDen+imagDen*imagDen);
    const double energy = .5*((a*a+b*b)/decay+geometric);
    if (!(energy >= 0) || !std::isfinite(energy)) return std::numeric_limits<double>::quiet_NaN();
    const double tail = std::min(std::hypot(a,b)/decay,std::sqrt(energy/decay));
    // Numerical evaluation guard, including cancellation in numerator/pole
    // coordinates at 45Hz/384kHz. This is not an interval-arithmetic proof.
    const double scale = std::abs(c.b0)+std::abs(c.b1)+std::abs(c.b2);
    const double evaluationGuard = 64*std::numeric_limits<double>::epsilon()*scale/(decay*sine);
    return (prefix+tail)*(1+1e-6)+evaluationGuard;
}

bool sectionBounds(const EqCoefficients &c, double &norm, double &noiseNorm, double &roundedNorm) noexcept
{
    norm = impulseBound(c);
    const EqCoefficients denominator{1,0,0,c.a1,c.a2};
    noiseNorm = impulseBound(denominator);
    const double sumB = std::abs(c.b0)+std::abs(c.b1)+std::abs(c.b2), sumA = std::abs(c.a1)+std::abs(c.a2);
    // DF1 uses five multiplies/four additions. gamma16 also allows contraction
    // and coefficient-scaling rounding. Denominator noise is itself filtered
    // by 1/A(z); reserve headroom for that error, plus binary32 output rounding.
    constexpr double gamma16 = (16*std::numeric_limits<double>::epsilon())/(1-16*std::numeric_limits<double>::epsilon());
    const double error = gamma16*noiseNorm;
    if (!(norm > 0) || !std::isfinite(norm) || !std::isfinite(error) || error*sumA >= 1) return false;
    roundedNorm = (norm+error*sumB)/(1-error*sumA);
    return std::isfinite(roundedNorm) && roundedNorm >= norm;
}

// Conservative arithmetic-radius accounting for the optional tighter residue
// estimate. It detects ill-conditioned divisions and covers ordinary complex
// operation rounding. It is deliberately NOT advertised as a formally verified
// interval implementation of the C++ math library. The independent product
// bound remains the fallback whenever this computation cannot be qualified.
struct Ball
{
    std::complex<double> value;
    double error = 0;
};
constexpr double arithmeticGuard = 128*std::numeric_limits<double>::epsilon();
Ball add(Ball a, Ball b) noexcept
{ return {a.value+b.value,a.error+b.error+arithmeticGuard*(std::abs(a.value)+std::abs(b.value))}; }
Ball multiply(Ball a, Ball b) noexcept
{
    return {a.value*b.value,std::abs(a.value)*b.error+std::abs(b.value)*a.error+a.error*b.error
        +arithmeticGuard*std::abs(a.value)*std::abs(b.value)};
}
Ball subtract(Ball a, Ball b) noexcept
{ b.value = -b.value; return add(a,b); }
bool divide(Ball a, Ball b, Ball &out) noexcept
{
    const double denominator = std::abs(b.value)*(1-arithmeticGuard)-b.error;
    if (!(denominator > 1e-10) || !std::isfinite(denominator)) return false;
    const auto value = a.value/b.value;
    const double error = (a.error+std::abs(value)*b.error)/denominator+arithmeticGuard*std::abs(value);
    if (!std::isfinite(error) || !std::isfinite(std::abs(value))) return false;
    out = {value,error};
    return true;
}
Ball numerator(const EqCoefficients &c, Ball pole) noexcept
{ return add(multiply(add(multiply({{c.b0,0},0},pole),{{c.b1,0},0}),pole),{{c.b2,0},0}); }
Ball conjugated(Ball value) noexcept
{ value.value = std::conj(value.value); return value; }

struct Mode { Ball pole, amplitude; };
double modalTailBound(const std::array<Mode,2*Kernel::controlCount> &modes, std::size_t count) noexcept
{
    // On a finite block, sum |h[n]| <= sqrt(M*sum |h[n]|^2).
    // The energy of a sum of complex exponentials is a CLOSED geometric sum,
    // including all cross terms; this retains cancellations between sections.
    // Twelve dyadic blocks cover samples16..65535 at fixed bounded work. The
    // infinite remainder is still bounded geometrically, never discarded.
    constexpr Ball one{{1,0},0};
    std::array<std::array<Ball,2*Kernel::controlCount>,2*Kernel::controlCount> inverse{};
    std::array<Ball,2*Kernel::controlCount> amplitudes{}, powers{};
    for (std::size_t i = 0; i < count; ++i)
    {
        amplitudes[i] = modes[i].amplitude; powers[i] = one;
        for (int n = 0; n < 16; ++n) powers[i] = multiply(powers[i],modes[i].pole);
        for (std::size_t j = 0; j < count; ++j)
            if (!divide(one,subtract(one,multiply(modes[i].pole,conjugated(modes[j].pole))),inverse[i][j]))
                return std::numeric_limits<double>::infinity();
    }
    double result = 0;
    std::size_t length = 16;
    for (int block = 0; block < 12; ++block)
    {
        Ball energy{{0,0},0};
        for (std::size_t i = 0; i < count; ++i) for (std::size_t j = 0; j < count; ++j)
        {
            const auto geometric = multiply(subtract(one,multiply(powers[i],conjugated(powers[j]))),inverse[i][j]);
            energy = add(energy,multiply(multiply(amplitudes[i],conjugated(amplitudes[j])),geometric));
        }
        const double upper = std::max(0.,energy.value.real())+std::abs(energy.value.imag())+energy.error;
        if (!std::isfinite(upper)) return std::numeric_limits<double>::infinity();
        result += std::sqrt(double(length)*upper)*(1+1e-6);
        for (std::size_t i = 0; i < count; ++i)
        {
            amplitudes[i] = multiply(amplitudes[i],powers[i]);
            powers[i] = multiply(powers[i],powers[i]);
        }
        length *= 2;
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        const double r = std::abs(modes[i].pole.value)*(1+arithmeticGuard);
        if (!(r < 1)) return std::numeric_limits<double>::infinity();
        result += (std::abs(amplitudes[i].value)+amplitudes[i].error)/(1-r);
    }
    return result;
}

double cascadeBound(const std::array<EqCoefficients,Kernel::controlCount> &coefficients,
    const Kernel::Settings &settings, const std::array<double,Kernel::controlCount> &noiseNorms,
    double productBound) noexcept
{
    constexpr double infinity = std::numeric_limits<double>::infinity();
    std::array<std::complex<double>,Kernel::controlCount> poles{};
    double perturbationProduct = 1;
    for (std::size_t n = 0; n < poles.size(); ++n)
    {
        if (settings[n] == 0) continue;
        const auto &c = coefficients[n];
        const double re = -.5*c.a1, discriminant = c.a2-re*re;
        if (!(discriminant > 0)) return infinity;
        const double im = std::sqrt(discriminant);
        poles[n] = {re,im};
        // Rounded poles describe a nearby denominator A'. Its coefficient
        // perturbation delta is bounded here; ||1/A'|| <= ||1/A||/(1-delta||1/A||).
        const double delta = std::abs(re*re+im*im-c.a2)+arithmeticGuard*(re*re+im*im);
        const double change = delta*noiseNorms[n];
        if (!(change < .01)) return infinity;
        perturbationProduct /= 1-change;
    }
    // Exact short prefix of the cascade, with zero histories. The remaining
    // infinite tail is covered analytically, including pole/residue errors.
    struct H { double x1 = 0, x2 = 0, y1 = 0, y2 = 0; };
    std::array<H,Kernel::controlCount> histories{};
    constexpr int prefixLength = 16;
    double prefix = 0;
    for (int sample = 0; sample < prefixLength; ++sample)
    {
        double input = sample == 0 ? 1 : 0;
        for (std::size_t n = 0; n < coefficients.size(); ++n)
        {
            if (settings[n] == 0) continue;
            const auto &c = coefficients[n]; auto &h = histories[n];
            const double output = c.b0*input+c.b1*h.x1+c.b2*h.x2-c.a1*h.y1-c.a2*h.y2;
            h.x2 = h.x1; h.x1 = input; h.y2 = h.y1; h.y1 = output; input = output;
        }
        prefix += std::abs(input);
    }
    double tail = 0;
    std::array<Mode,2*Kernel::controlCount> modes{};
    std::size_t modeCount = 0;
    for (std::size_t n = 0; n < poles.size(); ++n)
    {
        if (settings[n] == 0) continue;
        const Ball pole{poles[n],0}, conjugate{std::conj(poles[n]),0};
        Ball residue;
        if (!divide(numerator(coefficients[n],pole),subtract(pole,conjugate),residue)) return infinity;
        for (std::size_t other = 0; other < poles.size(); ++other)
        {
            if (other == n || settings[other] == 0) continue;
            const auto denominator = multiply(subtract(pole,{poles[other],0}),subtract(pole,{std::conj(poles[other]),0}));
            Ball transfer;
            if (!divide(numerator(coefficients[other],pole),denominator,transfer)) return infinity;
            residue = multiply(residue,transfer);
        }
        // H(z)=direct+sum alpha/(z-p). Therefore h[k] for k>=1 is
        // sum alpha*p^(k-1). Conjugate pairs have tail absolute sum no greater
        // than 2*(|alpha*p^15|+error)/(1-|p|), starting after prefix sample15.
        for (int power = 0; power < prefixLength-1; ++power) residue = multiply(residue,pole);
        const double r = std::abs(pole.value)*(1+arithmeticGuard);
        if (!(r < 1) || !std::isfinite(residue.error)) return infinity;
        tail += 2*(std::abs(residue.value)+residue.error)/(1-r);
        modes[modeCount++] = {pole,residue};
        modes[modeCount++] = {conjugate,conjugated(residue)};
    }
    if (modeCount > 2) tail = std::min(tail,modalTailBound(modes,modeCount));
    const double value = prefix+tail+productBound*(perturbationProduct-1);
    return std::isfinite(value) ? value*(1+1e-6)+1e-6*productBound : infinity;
}
std::complex<double> invalidResponse() noexcept
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    return {nan,nan};
}
}

const std::array<TransparentToneKernel::Descriptor,TransparentToneKernel::controlCount> &TransparentToneKernel::descriptors() noexcept
{ return controls; }
bool TransparentToneKernel::validRate(double value) noexcept
{ return std::isfinite(value) && value >= minimumSampleRate && value <= maximumSampleRate; }
bool TransparentToneKernel::validSettings(const Settings &values) noexcept
{ return std::all_of(values.begin(),values.end(),[](float value) { return std::isfinite(value) && value >= -1 && value <= 1; }); }
TransparentToneKernel::Settings TransparentToneKernel::canonical(const Settings &values) noexcept
{
    if (!validSettings(values)) return values;
    Settings result{};
    for (std::size_t n = 0; n < result.size(); ++n)
    {
        result[n] = float(std::round(double(values[n])*1000)/1000);
        if (result[n] == 0) result[n] = 0; // Canonical targets, never input PCM.
    }
    return result;
}
bool TransparentToneKernel::configure(const Settings &values, double sr, Configuration &output) noexcept
{
    if (!validRate(sr) || !validSettings(values)) return false;
    Configuration next;
    next.settings = canonical(values);
    std::array<double,controlCount> noiseNorms{};
    double product = 1, roundedProduct = 1;
    for (std::size_t n = 0; n < controlCount; ++n)
    {
        if (next.settings[n] == 0) continue;
        const auto &d = controls[n];
        const auto c = ParametricEqKernel::coefficients({d.type,d.frequencyHz,3*next.settings[n],d.q},sr);
        double norm = 1, roundedNorm = 1;
        if (!sectionBounds(c,norm,noiseNorms[n],roundedNorm)) return false;
        next.coefficients[n] = c;
        product *= norm; roundedProduct *= roundedNorm;
        next.neutral = false;
    }
    if (!next.neutral)
    {
        const double exactBound = std::min(product,cascadeBound(next.coefficients,next.settings,noiseNorms,product));
        constexpr double guard = 2e-6+4*std::numeric_limits<float>::epsilon();
        const double bound = exactBound+std::max(0.,roundedProduct-product);
        if (!(bound > 0) || !std::isfinite(bound)) return false;
        next.gain = std::min(1.,1/bound)*(1-guard);
        next.padDb = 20*std::log10(next.gain);
    }
    output = next;
    return true;
}
double TransparentToneKernel::headroomDb(const Settings &s, double sr) noexcept
{
    Configuration config;
    return configure(s,sr,config) ? config.padDb : std::numeric_limits<double>::quiet_NaN();
}
std::complex<double> TransparentToneKernel::response(const Settings &s, double sr, double hz) noexcept
{
    if (!std::isfinite(hz) || !validRate(sr) || hz < 0 || hz > sr*.5) return invalidResponse();
    Configuration config;
    if (!configure(s,sr,config)) return invalidResponse();
    const auto z = std::polar(1.,-2*std::numbers::pi_v<double>*hz/sr);
    const auto z2 = z*z;
    std::complex<double> result{1,0};
    for (const auto &c : config.coefficients)
        result *= (c.b0+c.b1*z+c.b2*z2)/(1.+c.a1*z+c.a2*z2);
    return config.gain*result;
}
double TransparentToneKernel::Bank::tick(std::size_t channel, double input) noexcept
{
    if (config.neutral) return input;
    for (std::size_t n = 0; n < controlCount; ++n)
    {
        if (config.settings[n] == 0) continue;
        const auto &c = config.coefficients[n];
        auto &h = history[channel][n];
        const double output = c.b0*input+c.b1*h.x1+c.b2*h.x2-c.a1*h.y1-c.a2*h.y2;
        h.x2 = h.x1; h.x1 = input; h.y2 = h.y1; h.y1 = output;
        input = output;
    }
    return config.gain*input;
}
bool TransparentToneKernel::prepare(const Settings &s, double sr) noexcept
{
    release();
    Configuration config;
    if (!configure(s,sr,config)) return false;
    rate = sr; requested = config.settings; requestedHeadroom = config.padDb;
    banks[0].config = config; active = 0;
    fadeLength = std::max(std::size_t(1),std::size_t(std::round(sr*.02)));
    prepared = true; failed = false;
    return true;
}
void TransparentToneKernel::beginFade(const Configuration &config) noexcept
{
    const auto other = 1-active;
    banks[other].config = config; banks[other].history = {};
    fadePosition = 0; fading = true;
}
bool TransparentToneKernel::setSettings(const Settings &s) noexcept
{
    if (!prepared || failed || !validSettings(s)) return false;
    const auto next = canonical(s);
    if (next == requested) return true;
    Configuration config;
    if (!configure(next,rate,config)) return false;
    requested = next; requestedHeadroom = config.padDb;
    if (fading)
    {
        queuePending = config.settings != banks[1-active].config.settings;
        if (queuePending) queued = config;
    }
    else if (config.settings != banks[active].config.settings) beginFade(config);
    return true;
}
bool TransparentToneKernel::fail(float *left, float *right, std::size_t frames) noexcept
{
    if (left) std::fill_n(left,frames,0.f);
    if (right) std::fill_n(right,frames,0.f);
    failed = true;
    return false;
}
bool TransparentToneKernel::process(float *left, float *right, std::size_t frames) noexcept
{
    if (!prepared || failed || frames > maximumFrames || (frames && (!left || !right))) return fail(left,right,frames);
    // Scan before any mutation: invalid PCM may not hide behind a filter/pad.
    for (std::size_t n = 0; n < frames; ++n)
        if (!std::isfinite(left[n]) || !std::isfinite(right[n])) return fail(left,right,frames);
    for (std::size_t n = 0; n < frames; ++n)
    {
        const std::array<float,2> input{left[n],right[n]};
        if (!fading && banks[active].config.neutral) continue; // Exact signed-zero identity.
        std::array<double,2> output{};
        const double weight = fading ? double(fadePosition+1)/double(fadeLength) : 0;
        for (std::size_t channel = 0; channel < 2; ++channel)
        {
            const double old = banks[active].tick(channel,double(input[channel]));
            output[channel] = fading ? (1-weight)*old+weight*banks[1-active].tick(channel,double(input[channel])) : old;
            if (!std::isfinite(output[channel]) || std::abs(output[channel]) > double(std::numeric_limits<float>::max())) return fail(left,right,frames);
        }
        left[n] = float(output[0]); right[n] = float(output[1]);
        if (fading && ++fadePosition == fadeLength)
        {
            active = 1-active; fading = false; fadePosition = 0;
            if (queuePending)
            {
                queuePending = false;
                if (queued.settings != banks[active].config.settings) beginFade(queued);
            }
        }
    }
    return true;
}
void TransparentToneKernel::reset() noexcept
{
    if (!prepared) return;
    // Latest requested configuration may be queued. Reset is explicit and
    // resolves it immediately with zero histories; it never heals a fault.
    const auto config = queuePending ? queued : fading ? banks[1-active].config : banks[active].config;
    banks = {}; banks[0].config = config; active = 0;
    fading = queuePending = false; fadePosition = 0;
}
void TransparentToneKernel::release() noexcept
{
    banks = {}; queued = {}; requested = {};
    rate = requestedHeadroom = 0; active = fadePosition = 0; fadeLength = 1;
    prepared = fading = queuePending = false;
    // A latched failure survives release; only successful prepare rearms it.
}
} // namespace aura
