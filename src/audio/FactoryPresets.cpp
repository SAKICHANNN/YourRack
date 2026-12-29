#include "FactoryPresets.h"
#include "PluginLibrary.h"
#include "ColorProcessor.h"
#include "SpectralProcessor.h"
#include "MatrixIrProcessor.h"
#include "SpatialIr.h"
#include "CrossfeedProcessor.h"
#include "ParametricEqProcessor.h"
#include "PeakLimiterProcessor.h"
#include <cmath>

namespace aura
{
std::span<const FactoryPreset> factoryPresets()
{
    static constexpr FactoryPreset presets[]{
        {"neutral", "Neutral · 中性增益", "初始配置：Trim 0 dB；不添加染色。系统链仍可能包含格式转换，不代表 bit-perfect。"},
        {"parallel-space", "Parallel Space · 原声＋空间", "两条支路一起播放：原声保持清晰，空间添加早期反射。调两条推子决定混合量，最后汇入 MASTER 限幅。起始增益为原声80%、空间20%；空间只含归一化的合成反射，非实测房间。限幅约束本级采样峰值，非 true peak。"},
        {"colour-space", "Colour & Space · 染色空间链", "轻度4×染色（Drive3dB、Mix12%、Trim−3dB）→ 温和频谱抑制（Depth20%、最大1.5dB）→ 几何房间IR（Mix20%）→ MASTER采样峰值限幅（−1dBFS/3ms前瞻）。可逐级编辑、旁通和电平匹配；包含2048帧频谱及卷积/染色延迟，不适合极低延迟用途。非实测房间、自动校准或透明音质保证。"},
        {"precision-eq", "Precision EQ · 五段调音", "中性起始配置：低 / 高搁架与三段钟形滤波均为0dB，独立前级衰减。可手动调音，不是房间或耳机自动校准。"},
        {"soft-colour", "Soft colour · 轻度染色", "初始配置：4× 残差染色，Drive 6 dB、Mix 20%、Bias 0.05；输出 −3 dB 留余量。试听起点，可按电平调整。"},
        {"gentle-resonance", "Gentle resonance · 温和抑制", "初始配置：200 Hz–12 kHz 共振抑制，最大削减 2 dB、Depth 30%；2048 帧处理延迟。不是固定 EQ 或个性化校准。"},
        {"adjustable-crossfeed", "Crossfeed · 可调耳机串音", "可调起始配置：20% 对侧混合，700 Hz 低通、额外时差0.35ms，输出0dB。实时调节并展示静态目标响应；改变音色与相位，无新增缓冲PDC。非个性化HRTF或实测扬声器。"},
        {"gentle-crossfeed", "Gentle crossfeed · 耳机串音", "合成起始配置：直达 80% + 对侧 20%，对侧 700 Hz 低通并额外延迟约 0.35 ms；会改变音色。非 HRTF/个性化校准。48 kHz 处理延迟 256 帧。"},
        {"nearfield-room", "Nearfield room · 早期反射", "合成起始配置：76% 直达 + 六次弱早期反射，反射经过 2.5 kHz 低通；无长混响。非实测房间/扬声器/HRTF，48 kHz 处理延迟 256 帧。"},
        {"headphone-listening", "Headphone chain · 耳机听音链", "平直五段 EQ（前级 −3 dB）→ 20% 可调串音 → MASTER 立体声联动限幅（−1 dBFS、100 ms 释放、3 ms 前瞻）。各级可编辑；限幅只约束本级采样峰值，不保证 true peak、后级增益或设备输出。非耳机自动校准 / HRTF。"},
        {"speaker-listening", "Speaker chain · 扬声器听音链", "左右增益 / 极性 / 时差校准（初始中性）→ 平直五段 EQ（前级 −3 dB）→ MASTER 立体声联动限幅（−1 dBFS、100 ms 释放、3 ms 前瞻）。各级可编辑；限幅只约束本级采样峰值，不保证 true peak、后级增益或设备输出。需要自行测量和调音，非自动房间校准。"},
        {"first-listen", "First listen · 首次接通", "只用 Trim 降低12dB，便于首次核对声音路线；接通后可换听音预设。请先调低实际耳机或功放音量。降低增益不保证听力安全或 bit-perfect。"},
        {"headphone-light", "Headphone light · 耳机精简听音", "平直五段 EQ（前级−3dB）→ 20%可调串音（700Hz低通、对侧0.35ms时差）。预设本身不含限幅器，不设峰值上限；调高EQ或MASTER需留过载余量。比耳机听音少了3ms前瞻限幅。初始处理链报告0帧PDC，音色/相位及系统缓冲等待仍存在，不是零延迟。"},
        {"speaker-light", "Speaker light · 扬声器精简听音", "左右增益/极性/时差对齐（初始中性）→ 平直五段 EQ（前级−3dB）。预设本身不含限幅器，不设峰值上限；调高EQ或MASTER需留过载余量。比扬声器听音少了3ms前瞻限幅。初始处理链报告0帧PDC，调整EQ/时差及系统缓冲等待仍存在，不是零延迟。"},
        {"gentle-resonance-short", "Short resonance · 短窗温和抑制", "200 Hz–12 kHz 动态共振抑制，最大削减2dB、Depth30%。较短分析窗：48kHz本机1024帧/21.33ms等待，频率分辨更粗，削减结果与标准版不同；总声路仍有系统缓冲，不是低延迟保证。可打开机器调节，不含限幅或自动校准。"},
        {"headphone-speakers", "Virtual speakers · 耳机虚拟音箱", "用耳机听：MIT KEMAR 实测通用耳部响应，将左、右输入分别渲染为前方左右30°音箱。原始44.1kHz响应保留耳间时差与幅度关系；支路初始−6dB → MASTER采样峰值限幅−1dBFS。可调混合量与支路电平。非个人HRTF、耳机校准或实测房间；外部声像因人而异。"},
        {"empty-rack", "Empty rack · 空机架", "INPUT 直接连接 OUTPUT，无效果器或限幅器，仍可添加机器；MASTER 音量与静音有效。不保留被移除机器的衰减，例如原始「首次接通」中的 −12 dB Trim。系统格式转换与缓冲仍存在，不代表 bit-perfect 或零延迟。"},
        {"linear-precision-eq", "Linear Phase EQ · 线性相位五段均衡", "五段均从 0 dB 开始，可拖动频响控制点调音。线性相位滤波会增加处理延迟，实际帧数以开机后的读数为准。"}
    };
    return presets;
}
juce::var makeFactoryPreset(const juce::String& id, juce::String& error)
{
    error.clear(); const FactoryPreset* preset = nullptr;
    for (const auto& entry : factoryPresets()) if (id == entry.id) preset = &entry;
    if (!preset) { error = "Unknown factory preset."; return {}; }
    ProcessGraph graph; graph.protection = false;
    std::unique_ptr<Slot> slot;
    if (id == "empty-rack")
    {
        error = graph.setRoutingConnections({{"INPUT", 0, "OUTPUT", 0, 0}, {"INPUT", 1, "OUTPUT", 1, 0}});
        if (error.isNotEmpty()) return {};
    }
    else if (id == "headphone-speakers")
    {
        auto speakers = PluginLibrary::builtin("matrix-ir");
        auto limiter = PluginLibrary::builtin("peak-limiter");
        auto* r = speakers ? dynamic_cast<MatrixIrProcessor*>(speakers->processor.get()) : nullptr;
        auto* l = limiter ? dynamic_cast<PeakLimiterProcessor*>(limiter->processor.get()) : nullptr;
        std::string detail;
        if (!r || !l || !r->setOriginalAsset(makeKemarStereoIr(), detail)
            || !r->setParameterPlain("mix", 100) || !l->setParameterPlain("ceilingDb", -1)
            || !l->setParameterPlain("releaseMs", 100))
        { error = "Cannot configure virtual speakers: " + juce::String(detail); return {}; }
        auto* label = new juce::DynamicObject();
        label->setProperty("displayName", juce::String::fromUTF8("Virtual Speakers · 虚拟音箱"));
        speakers->sessionRecord = juce::var(label);
        graph.lanes[0]->name = "HEADPHONES / SPEAKERS";
        // Useful listening starting point, not a source/SRC peak-bound claim.
        // Signed HRIR row L1 is 9.3754; explicit master limiter handles peaks.
        graph.lanes[0]->gainDb = -6;
        graph.lanes[0]->slots.push_back(std::move(speakers));
        graph.master.slots.push_back(std::move(limiter));
    }
    else if (id == "parallel-space")
    {
        auto dry = PluginLibrary::builtin("Trim");
        auto room = PluginLibrary::builtin("matrix-ir");
        auto limiter = PluginLibrary::builtin("peak-limiter");
        auto* r = room ? dynamic_cast<MatrixIrProcessor*>(room->processor.get()) : nullptr;
        auto* l = limiter ? dynamic_cast<PeakLimiterProcessor*>(limiter->processor.get()) : nullptr;
        auto asset = makeSpatialIr(SpatialScene::earlyRoom);
        // Parallel wet branch must not include a second direct signal.
        asset.matrix[0][0] = asset.matrix[3][0] = 0;
        double rows[2]{};
        for (size_t path = 0; path < asset.matrix.size(); ++path)
            for (const auto sample : asset.matrix[path]) rows[path / 2] += std::abs(double(sample));
        const double scale = std::max(rows[0], rows[1]);
        std::string detail;
        if (!dry || !dry->processor || !r || !l || !std::isfinite(scale) || scale <= 0)
        { error = "Cannot create parallel space processors."; return {}; }
        for (auto& path : asset.matrix) for (auto& sample : path) sample = float(sample / scale);
        asset.metadata.title = "AURA Parallel Early Reflections / synthetic v1";
        asset.metadata.provenance = "Original synthetic earlyRoom derivative: direct taps removed; finite 2.5 kHz reflections, same-ear 7.3/11.8/17.1 ms, opposite-ear 8.9/13.2/19.6 ms. All four paths scaled by maximum source-rate row L1; row L1 <= 1.000001 at 48 kHz only. SRC may change peak bound. No measured room, HRTF or calibration.";
        if (!r->setOriginalAsset(asset, detail) || !r->setParameterPlain("mix", 100)
            || !l->setParameterPlain("ceilingDb", -1) || !l->setParameterPlain("releaseMs", 100))
        { error = "Cannot configure parallel space: " + juce::String(detail); return {}; }
        graph.lanes[0]->name = juce::String::fromUTF8("DRY / 原声");
        graph.lanes[0]->gainDb = float(20 * std::log10(.8));
        graph.lanes[0]->slots.push_back(std::move(dry));
        graph.addLane();
        graph.lanes[1]->name = juce::String::fromUTF8("SPACE / 早期反射");
        graph.lanes[1]->gainDb = float(20 * std::log10(.2));
        graph.lanes[1]->slots.push_back(std::move(room));
        graph.master.slots.push_back(std::move(limiter));
    }
    else if (id == "colour-space")
    {
        auto colour = PluginLibrary::builtin("harmonic-color-4x");
        auto spectral = PluginLibrary::builtin("spectral-resonance");
        auto room = PluginLibrary::builtin("matrix-ir");
        auto limiter = PluginLibrary::builtin("peak-limiter");
        auto* c = colour ? dynamic_cast<ColorProcessor*>(colour->processor.get()) : nullptr;
        auto* s = spectral ? dynamic_cast<SpectralProcessor*>(spectral->processor.get()) : nullptr;
        auto* r = room ? dynamic_cast<MatrixIrProcessor*>(room->processor.get()) : nullptr;
        auto* l = limiter ? dynamic_cast<PeakLimiterProcessor*>(limiter->processor.get()) : nullptr;
        IrAsset asset; std::string detail;
        if (!c || !s || !r || !l || !makeRoomIr(RoomSceneConfig{}, asset, detail)
            || !r->setOriginalAsset(asset, detail) || !r->setParameterPlain("mix", 20)
            || !c->setParameterPlain("drive", 3) || !c->setParameterPlain("mix", .12f)
            || !c->setParameterPlain("bias", .03f) || !c->setParameterPlain("trim", -3)
            || !s->setParameterPlain("depth", .2f) || !s->setParameterPlain("maxCut", 1.5f)
            || !s->setParameterPlain("selectivity", 10) || !s->setParameterPlain("attack", 20)
            || !s->setParameterPlain("release", 220) || !s->setParameterPlain("lowHz", 200)
            || !s->setParameterPlain("highHz", 12000) || !s->setParameterPlain("mix", 1)
            || !s->setParameterPlain("delta", 0) || !l->setParameterPlain("ceilingDb", -1)
            || !l->setParameterPlain("releaseMs", 100))
        { error = "Cannot configure colour and space chain: " + juce::String(detail); return {}; }
        graph.lanes[0]->name = "COLOUR / SPACE";
        graph.lanes[0]->slots.push_back(std::move(colour));
        graph.lanes[0]->slots.push_back(std::move(spectral));
        graph.lanes[0]->slots.push_back(std::move(room));
        graph.master.slots.push_back(std::move(limiter));
    }
    else if (id == "headphone-light" || id == "speaker-light")
    {
        const bool headphones = id == "headphone-light";
        auto eq = PluginLibrary::builtin("parametric-eq");
        auto first = PluginLibrary::builtin(headphones ? "crossfeed" : "channel-alignment");
        auto* eqProcessor = eq ? dynamic_cast<ParametricEqProcessor*>(eq->processor.get()) : nullptr;
        auto* crossfeed = first ? dynamic_cast<CrossfeedProcessor*>(first->processor.get()) : nullptr;
        if (!eqProcessor || !first || !first->processor || !eqProcessor->setParameterPlain("preamp", -3)
            || (headphones && (!crossfeed || !crossfeed->setParameterPlain("feed", 20))))
        { error = "Cannot configure light listening chain."; return {}; }
        graph.lanes[0]->name = headphones ? "HEADPHONES / LIGHT" : "SPEAKERS / LIGHT";
        if (headphones)
        {
            graph.lanes[0]->slots.push_back(std::move(eq));
            graph.lanes[0]->slots.push_back(std::move(first));
        }
        else
        {
            graph.lanes[0]->slots.push_back(std::move(first));
            graph.lanes[0]->slots.push_back(std::move(eq));
        }
    }
    else if (id == "headphone-listening" || id == "speaker-listening")
    {
        auto eq = PluginLibrary::builtin("parametric-eq");
        auto limiter = PluginLibrary::builtin("peak-limiter");
        auto first = PluginLibrary::builtin(id == "headphone-listening" ? "crossfeed" : "channel-alignment");
        auto* eqProcessor = eq ? dynamic_cast<ParametricEqProcessor*>(eq->processor.get()) : nullptr;
        auto* limiterProcessor = limiter ? dynamic_cast<PeakLimiterProcessor*>(limiter->processor.get()) : nullptr;
        auto* crossfeed = first ? dynamic_cast<CrossfeedProcessor*>(first->processor.get()) : nullptr;
        if (!eqProcessor || !limiterProcessor || !first || !first->processor
            || !eqProcessor->setParameterPlain("preamp", -3)
            || !limiterProcessor->setParameterPlain("ceilingDb", -1)
            || !limiterProcessor->setParameterPlain("releaseMs", 100)
            || (id == "headphone-listening" && (!crossfeed || !crossfeed->setParameterPlain("feed", 20))))
        { error = "Cannot configure listening chain."; return {}; }
        graph.lanes[0]->name = id == "headphone-listening" ? "HEADPHONES" : "SPEAKERS";
        if (id == "headphone-listening")
        {
            graph.lanes[0]->slots.push_back(std::move(eq));
            graph.lanes[0]->slots.push_back(std::move(first));
        }
        else
        {
            graph.lanes[0]->slots.push_back(std::move(first));
            graph.lanes[0]->slots.push_back(std::move(eq));
        }
        graph.master.slots.push_back(std::move(limiter));
    }
    else if (id == "first-listen")
    {
        slot = PluginLibrary::builtin("Trim");
        auto* trim = slot ? dynamic_cast<Builtin*>(slot->processor.get()) : nullptr;
        if (!trim || !trim->amount) { error = "Cannot configure first-listen gain."; return {}; }
        *trim->amount = -12.0f;
        graph.lanes[0]->name = "FIRST LISTEN";
    }
    else if (id == "neutral") slot = PluginLibrary::builtin("Trim");
    else if (id == "precision-eq") slot = PluginLibrary::builtin("parametric-eq");
    else if (id == "linear-precision-eq") slot = PluginLibrary::builtin("parametric-eq-linear");
    else if (id == "adjustable-crossfeed")
    {
        slot = PluginLibrary::builtin("crossfeed");
        auto* effect = dynamic_cast<CrossfeedProcessor*>(slot->processor.get());
        if (!effect || !effect->setParameterPlain("feed", 20))
        { error = "Cannot configure crossfeed preset."; return {}; }
    }
    else if (id == "soft-colour")
    {
        slot = PluginLibrary::builtin("harmonic-color-4x");
        auto* colour = dynamic_cast<ColorProcessor*>(slot->processor.get());
        if (!colour || !colour->setParameterPlain("drive", 6) || !colour->setParameterPlain("bias", .05f)
            || !colour->setParameterPlain("mix", .2f) || !colour->setParameterPlain("trim", -3))
        { error = "Cannot configure colour preset."; return {}; }
    }
    else if (id == "gentle-resonance" || id == "gentle-resonance-short")
    {
        slot = PluginLibrary::builtin(id == "gentle-resonance-short" ? "spectral-resonance-short" : "spectral-resonance");
        auto* effect = dynamic_cast<SpectralProcessor*>(slot->processor.get());
        if (!effect || !effect->setParameterPlain("depth", .3f) || !effect->setParameterPlain("maxCut", 2)
            || !effect->setParameterPlain("selectivity", 10) || !effect->setParameterPlain("attack", 20)
            || !effect->setParameterPlain("release", 220) || !effect->setParameterPlain("lowHz", 200)
            || !effect->setParameterPlain("highHz", 12000) || !effect->setParameterPlain("mix", 1)
            || !effect->setParameterPlain("delta", 0))
        { error = "Cannot configure resonance preset."; return {}; }
    }
    else
    {
        slot = PluginLibrary::builtin("matrix-ir");
        auto* processor = dynamic_cast<MatrixIrProcessor*>(slot->processor.get());
        std::string detail;
        if (!processor || !processor->setOriginalAsset(makeSpatialIr(id == "gentle-crossfeed" ? SpatialScene::crossfeed : SpatialScene::earlyRoom), detail))
        { error = "Cannot configure spatial preset: " + juce::String(detail); return {}; }
    }
    if (graph.lanes[0]->slots.empty() && id != "empty-rack")
    {
        if (!slot || !slot->processor) { error = "Cannot create preset processor."; return {}; }
        graph.lanes[0]->slots.push_back(std::move(slot));
    }
    auto session = graph.session(&error); if (!session.isObject()) return {};
    session.getDynamicObject()->setProperty("name", juce::String::fromUTF8(preset->name));
    auto* metadata = new juce::DynamicObject(); metadata->setProperty("id", preset->id);
    metadata->setProperty("version", 1); metadata->setProperty("description", juce::String::fromUTF8(preset->description));
    session.getDynamicObject()->setProperty("factoryPreset", juce::var(metadata));
    return session;
}
}
