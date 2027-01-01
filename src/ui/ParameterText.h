#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <charconv>
#include <cmath>
#include <optional>
#include <vector>

namespace aura
{
inline std::optional<double> parseControlText(const juce::String& text, const juce::String& unit, double minimum, double maximum)
{
    auto value = text.trim().toLowerCase();
    double multiplier = 1;
    if (unit == "Hz" && value.endsWith("khz"))
    { value = value.dropLastCharacters(3).trimEnd(); multiplier = 1000; }
    else if (unit == "Hz" && value.endsWithChar('k'))
    { value = value.dropLastCharacters(1).trimEnd(); multiplier = 1000; }
    else if (unit.isNotEmpty() && value.endsWith(unit.toLowerCase()))
        value = value.dropLastCharacters(unit.length()).trimEnd();
    if (value.startsWith("+-") || value.startsWith("++")) return {};
    if (value.startsWithChar('+')) value = value.substring(1);
    const auto bytes = value.toRawUTF8();
    const auto end = bytes + value.getNumBytesAsUTF8();
    double parsed = 0;
    const auto result = std::from_chars(bytes, end, parsed, std::chars_format::general);
    parsed *= multiplier;
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(parsed) || parsed < minimum || parsed > maximum) return {};
    return parsed;
}
// Run after sizing and at the start of each gesture. The same control can
// be a vertical fader on the desk, a horizontal insert or a rotary node.
inline void matchFaderTravel(juce::Slider& slider)
{
    const auto style = slider.getSliderStyle();
    if (style != juce::Slider::LinearVertical && style != juce::Slider::LinearHorizontal) return;
    const auto distance = std::abs(slider.getPositionOfValue(slider.getMaximum())
                                - slider.getPositionOfValue(slider.getMinimum()));
    if (distance > 0.f) slider.setMouseDragSensitivity(juce::jmax(1, juce::roundToInt(distance)));
}

// Defaults use the control's plain units, not normalised host values.
inline void configureControlInteraction(juce::Slider& slider, double defaultValue)
{
    slider.getProperties().set("auraNativeControlText", true);
    // No Alt-click reset: the first press of a double-click, even at the
    // top of a gain track, must never send a transient jump to the engine.
    slider.setDoubleClickReturnValue(true, defaultValue, juce::ModifierKeys{});
    slider.setSliderSnapsToMousePosition(false);
    if (!slider.onDragStart && (slider.isVertical() || slider.isHorizontal()))
        slider.onDragStart = [&slider] { matchFaderTravel(slider); };
    slider.setChangeNotificationOnlyOnRelease(false);
}
// Opt-in native controls only. Never infer ownership from a vendor's widget
// type or force its focus/text callbacks while saving the host cabinet.
inline bool commitNativeControlText(juce::Component& root, juce::Component* excluded = nullptr)
{
    juce::Component::SafePointer<juce::Component> owner(&root);
    std::vector<juce::Component::SafePointer<juce::Label>> editors;
    const auto collect = [&](auto&& self, juce::Component& component) -> void
    {
        if (&component == excluded) return;
        if (auto* slider = dynamic_cast<juce::Slider*>(&component); slider && bool(slider->getProperties()["auraNativeControlText"]))
        {
            for (auto* child : slider->getChildren())
                if (auto* label = dynamic_cast<juce::Label*>(child); label && label->isBeingEdited()) editors.emplace_back(label);
            return;
        }
        for (auto* child : component.getChildren()) self(self, *child);
    };
    collect(collect, root);
    for (const auto& editor : editors)
    {
        if (!owner || !editor || !owner->isParentOf(editor)) return false;
        editor->hideEditor(false); // Slider's value callback is synchronous.
        if (!owner) return false;
    }
    return true;
}
// Only newly created listening racks opt into a quiet master. The preset
// can request the fixed quiet reference, never an arbitrary reset level.
inline constexpr double firstListeningGainDb = -30.0;
inline bool quietMasterReset(const juce::var& presentation)
{
    const auto& flag = presentation["quietMasterReset"];
    return flag.isBool() && bool(flag);
}
inline void setMasterReset(juce::Slider& slider, bool quiet)
{
    const auto level = quiet ? firstListeningGainDb : 0.0;
    if (!slider.isDoubleClickReturnEnabled() || slider.getDoubleClickReturnValue() != level)
        slider.setDoubleClickReturnValue(true, level, juce::ModifierKeys{});
}
inline void configureGainText(juce::Slider& slider)
{
    configureControlInteraction(slider, 0);
    slider.valueFromTextFunction = [&slider](const juce::String& text)
    { return parseControlText(text, "dB", slider.getMinimum(), slider.getMaximum()).value_or(slider.getValue()); };
    slider.setTooltip(slider.getTooltip() + juce::String::fromUTF8(" · 可输入 dB；无效或越界输入保留当前增益"));
}
inline void configurePanText(juce::Slider& slider)
{
    configureControlInteraction(slider, 0);
    slider.textFromValueFunction = [](double value)
    {
        const int percent = juce::roundToInt(std::abs(value) * 100);
        return percent == 0 ? juce::String("C") : juce::String(value < 0 ? "L" : "R") + juce::String(percent);
    };
    slider.valueFromTextFunction = [&slider](const juce::String& text)
    {
        const auto value = text.trim().toUpperCase();
        if (value == "CENTER" || value == "C") return 0.0;
        if (value.startsWithChar('L') || value.startsWithChar('R'))
        {
            const auto percent = parseControlText(value.substring(1), "%", 0, 100);
            return percent ? *percent / 100 * (value.startsWithChar('L') ? -1 : 1) : slider.getValue();
        }
        return parseControlText(value, "", -1, 1).value_or(slider.getValue());
    };
    slider.setTooltip(slider.getTooltip() + juce::String::fromUTF8(" · 支持 L 25 / R 25 / CENTER；无效输入保留当前声像"));
}
inline bool isControlTextBeingEdited(const juce::Slider& slider)
{
    for (auto* child : slider.getChildren())
        if (auto* label = dynamic_cast<juce::Label*>(child); label && label->isBeingEdited()) return true;
    return false;
}
// Native AURA controls only. Host parameter text/state and third-party editors
// retain their own contracts; invalid entry never becomes an unintended zero.
inline void configureParameterText(juce::Slider& slider, juce::RangedAudioParameter& parameter)
{
    configureControlInteraction(slider, parameter.convertFrom0to1(parameter.getDefaultValue()));
    // JUCE sliders default to no keyboard focus. Native machine controls must
    // participate in Tab traversal for arrow adjustment and viewport reveal.
    slider.setWantsKeyboardFocus(true);
    const auto name = parameter.getName(128);
    // This parameter supplies its complete OFF/Hz text through the native
    // parameter formatter. A generic suffix would produce "OFF Hz" / "Hz Hz".
    const bool detectorHighpass = parameter.getParameterID() == "detectorHighpassHz";
    const juce::String unit = parameter.getParameterID() == "frequencyBias" ? "dB/oct" : name.contains("(Hz)") ? "Hz" : name.contains("(dB") ? "dB"
        : name.contains("(ms)") ? "ms" : name.contains("(oct)") ? "oct" : name.contains("(%)") ? "%" : name.endsWith(" Q") ? "Q" : "";
    if (detectorHighpass) slider.setTextValueSuffix({});
    else if (slider.getTextValueSuffix().isEmpty() && unit.isNotEmpty()) slider.setTextValueSuffix(" " + unit);
    slider.setTooltip(slider.getTooltip() + juce::String::fromUTF8(
        " · 双击旋钮恢复默认值；拖动实时调整。可输入数值；无效或越界输入保留当前值")
        + (unit == "Hz" ? juce::String::fromUTF8("；支持 1k / 1kHz / 1000 Hz") : juce::String()));
    // SliderParameterAttachment installs its callbacks first; replace only the
    // native text parser, retaining JUCE's host gesture and range snapping.
    slider.valueFromTextFunction = [&parameter, unit, detectorHighpass](const juce::String& text)
    {
        if (detectorHighpass && text.trim().equalsIgnoreCase("OFF")) return 0.0;
        const auto& range = parameter.getNormalisableRange();
        const auto parsed = parseControlText(text, unit, range.start, range.end);
        if (!parsed)
            return double(parameter.convertFrom0to1(parameter.getValue()));
        return double(parameter.convertFrom0to1(parameter.convertTo0to1(float(*parsed))));
    };
}
}
