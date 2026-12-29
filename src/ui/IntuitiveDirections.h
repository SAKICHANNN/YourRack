#pragma once
#include "audio/IntuitiveKernel.h"
#include <juce_core/juce_core.h>
#include <string_view>

namespace aura::voicing
{
// The signs describe the recipes in IntuitiveKernel, not a ranking of sound
// quality. Bind by stable parameter ID rather than by a bank or strip number.
struct Direction
{
    const char *id, *down, *up;
    juce::String hint() const { return juce::String::fromUTF8("下拉  ") + juce::String::fromUTF8(down) + juce::String::fromUTF8("      上推  ") + juce::String::fromUTF8(up); }
};

inline const Direction& directionFor(std::string_view id)
{
    static constexpr Direction labels[] = {
        {"depth", "直达声更近", "纵深更远"}, {"width", "声场收窄", "声场展开"},
        {"detail", "细节柔和", "轮廓清晰"}, {"warmth", "清瘦", "温厚"},
        {"space", "空间收紧", "短反射增多"}, {"refinement", "轮廓粗锐", "轮廓平顺"},
        {"dynamics", "强弱接近", "强弱分明"}, {"ambience", "尾音减少", "尾音弥散"},
        {"brightness", "高频柔暗", "高频明亮"}, {"air", "极高频收敛", "极高频提亮"},
        {"sweetness", "中频清冷", "中频甜润"}, {"silk", "边缘锋利", "边缘柔滑"},
        {"body", "中低频单薄", "中低频厚实"}, {"density", "疏朗", "紧密"},
        {"richness", "清淡", "丰润"}, {"liquid", "干脆", "连贯"},
        {"extension", "极低频减少", "极低频增多"}, {"weight", "低频轻", "低频重"},
        {"punch", "鼓点偏软", "鼓点突出"}, {"slam", "冲击收敛", "冲击增强"},
        {"tightness", "低频宽松", "低频紧致"}, {"elasticity", "低频平整", "低频回弹"},
        {"texture", "纹理细软", "纹理突出"}, {"bloom", "余音收敛", "余音蓬松"},
        {"focus", "轮廓松散", "轮廓凝聚"}, {"separation", "声部靠拢", "声部分明"},
        {"layering", "前后趋平", "层次分明"}, {"openness", "内聚", "开阔"},
        {"presence", "主体退后", "主体突出"}, {"distance", "听感贴近", "听感拉远"},
        {"envelopment", "声音集中", "四周弥散"}, {"height", "反射偏暗", "反射偏亮"},
        {"naturalness", "两端鲜明", "两端收敛"}, {"analog", "偏冷", "偏暖"},
        {"roundness", "边缘硬朗", "边缘圆润"}, {"crispness", "柔软", "清脆"},
        {"transparency", "中低频增厚", "中低频减薄"}, {"cleanliness", "拖尾增多", "拖尾减少"},
        {"blackness", "弱音浮现", "弱音减轻"}, {"smoothness", "粗锐", "平滑"},
        {"liveliness", "克制", "鲜活"}, {"musicality", "冷静", "甜润"},
        {"coherence", "分散", "融合"}, {"speed", "收尾舒缓", "收尾利落"},
        {"attack", "起音柔和", "起音鲜明"}, {"microdynamics", "小起伏趋平", "小起伏突出"},
        {"drive", "冲劲内敛", "冲劲增强"}, {"prat", "节奏舒展", "重音突出"}
    };
    static_assert(std::size(labels) == IntuitiveKernel::controlCount);
    for (const auto& label : labels) if (id == label.id) return label;
    jassertfalse;
    static constexpr Direction fallback{"", "", ""};
    return fallback;
}
}
