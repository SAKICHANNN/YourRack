#pragma once
#include "audio/LinearParametricEq.h"
#include "HifiLookAndFeel.h"
#include "GraphicEqPhaseControl.h"
#include "audio/EqTextImport.h"
#include "audio/GraphicEqText.h"
#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>

namespace aura
{
// Informational file-selection preview. Open still rereads and validates the file.
// No processor preparation, file writes, device access or network operations.
class EqTextFilePreview final : public juce::FilePreviewComponent, public juce::SettableTooltipClient
{
public:
    using PhaseMode = GraphicEqDesign::PhaseMode;
    explicit EqTextFilePreview(PhaseMode initialPhase = PhaseMode::minimumPhase, double rate = 0)
        : initialPhase(initialPhase), phase(initialPhase), processingRate(rate)
    {
        setLookAndFeel(&theme); setSize(340, 440);
        setupGraphicEqPhaseChoices(phaseSelector, initialPhase);
        phaseSelector.setComponentID("eqFilePhase");
        phaseSelector.onChange = [this]
        {
            const auto selected = static_cast<PhaseMode>(phaseSelector.getSelectedId() - 1);
            if (!GraphicEqDesign::validPhase(selected)) return;
            manualPhase = selected;
            selectedFileChanged(previewedFile);
        };
        addChildComponent(phaseSelector);
        setTitle(u("EQ 文件预览")); selectedFileChanged({});
    }
    ~EqTextFilePreview() override { setLookAndFeel(nullptr); }
    // JUCE's default dialog width depends on the preview's already laid-out
    // width, while its browser allocates only one third to the preview.
    // Size this owned chooser after launch; leave other file dialogs alone.
    void sizeChooser()
    {
        if (auto* dialog = findParentComponentOfClass<juce::FileChooserDialogBox>())
        {
            dialog->setResizeLimits(780, 500, 1200, 1000);
            dialog->centreWithSize(900, 560);
        }
    }
    void selectedFileChanged(const juce::File& file) override
    {
        pastedText = false;
        if (file != previewedFile) manualPhase.reset();
        previewedFile = file;
        phaseSelector.setVisible(false);
        document = juce::var(); curve.reset(); valid = false; name = file.getFileName();
        status = u("选择 EQ 文本文件");
        auto finish = [&] { setTooltip(name + "\n" + status); repaint(); };
        if (file == juce::File() || !file.existsAsFile()) { finish(); return; }
        auto fail = [&](const juce::String& error) { status = u("无法预览：") + error; document = juce::var(); curve.reset(); finish(); };
        constexpr int limit = 64 * 1024;
        auto stream = file.createInputStream();
        if (!stream || stream->getTotalLength() <= 0 || stream->getTotalLength() > limit)
        { fail(u("需要不超过 64 KiB 的 UTF-8 文本")); return; }
        const auto expected = stream->getTotalLength();
        juce::MemoryBlock bytes(size_t(limit + 1));
        const int count = stream->read(bytes.getData(), int(bytes.getSize()));
        const auto* data = static_cast<const char*>(bytes.getData());
        if (stream->getStatus().failed() || count != expected || count > limit || !stream->isExhausted()
            || !juce::CharPointer_UTF8::isValidString(data, count))
        { fail(u("读取不完整、文件已变化或编码无效")); return; }
        const std::string_view text(data, size_t(count));
        parseText(text, file.getFileNameWithoutExtension().substring(0, 128));
    }
    // Explicit user paste/edit preview, with no clipboard/file/device access.
    void previewText(std::string_view text, const juce::String& label)
    {
        pastedText = true;
        phaseSelector.setVisible(false);
        document = juce::var(); curve.reset(); valid = false; name = label;
        status = u("请粘贴 EQ 文本");
        if (text.empty()) { setTooltip(name + "\n" + status); repaint(); return; }
        if (text.size() > 64 * 1024 || !juce::CharPointer_UTF8::isValidString(text.data(), int(text.size())))
        { status = u("无法预览：需要不超过 64 KiB 的 UTF-8 文本"); setTooltip(name + "\n" + status); repaint(); return; }
        parseText(text, label.substring(0, 128));
    }
    void setProcessingRate(double rate)
    {
        if (processingRate == rate) return;
        processingRate = rate;
        if (valid)
        {
            updateValidStatus();
            setTooltip(name + "\n" + status);
            repaint(14, getHeight() - 78, getWidth() - 28, 60);
        }
    }
    PhaseMode phaseMode() const noexcept { return phase; }
    void setPastedPhase(PhaseMode selected) noexcept { manualPhase = selected; }
    std::optional<PhaseMode> phaseForRead(const juce::File& file, std::string_view freshText) const
    {
        if (file == previewedFile && manualPhase) return manualPhase;
        if (initialPhase != PhaseMode::minimumPhase) return initialPhase;
        const auto freshHint = GraphicEqText::exportedPhase(freshText);
        if (file == previewedFile && valid && freshHint != phaseHint) return {};
        return freshHint.value_or(initialPhase);
    }
    bool validText() const noexcept { return valid; }
    void resized() override { phaseSelector.setBounds(24, 84, std::max(0, getWidth() - 48), 24); }
    void paint(juce::Graphics& g) override
    {
        hifi::machineShell(g, getLocalBounds(), hifi::MachineFinish::pewter, float(getHeight()));
        const auto ink = hifi::ink, accent = juce::Colour(0xff9db99b);
        const int width = getWidth();
        hifi::lacquerGlass(g, {14.f, 18.f, float(width - 28), 110.f}, 3);
        hifi::screenLabel(g, pastedText ? "EQ / TEXT" : "EQ / FILE", {24, 26, width - 48, 16}, 10, hifi::copper);
        hifi::screenText(g, name.isEmpty() ? u("未选择文件") : name, {24, 48, width - 48, 38}, 12, ink, juce::Justification::centredLeft, 2);
        if (!phaseSelector.isVisible())
            hifi::screenLabel(g, valid ? graphicEqPhaseLabel(phase) : u("EQ 文本"),
                {24, 92, width - 48, 16}, 10, hifi::muted);
        const auto plot = plotArea();
        hifi::lacquerGlass(g, {14.f, 132.f, float(width - 28), float(getHeight() - 220)}, 3);
        if (curve)
        {
            double low = -12, high = 6;
            for (const auto& point : curve->points)
            { low = std::min(low, point.gainDb + curve->preampDb); high = std::max(high, point.gainDb + curve->preampDb); }
            low = std::floor(low / 6) * 6 - 6; high = std::ceil(high / 6) * 6 + 6;
            const auto y = [&](double db) { return plot.getBottom() - float((db - low) / (high - low)) * plot.getHeight(); };
            g.setColour(accent.withAlpha(.15f));
            for (const double hz : {100., 1000., 10000.})
            {
                const float x = plot.getX() + float(std::log(hz / 20.) / std::log(1000.)) * plot.getWidth();
                g.drawVerticalLine(int(x), plot.getY(), plot.getBottom());
                hifi::screenLabel(g, hz < 1000 ? "100" : hz == 1000 ? "1k" : "10k", {int(x) - 14, int(plot.getBottom()) + 2, 30, 14}, 8, hifi::muted);
                g.setColour(accent.withAlpha(.15f));
            }
            g.drawHorizontalLine(int(y(0)), plot.getX(), plot.getRight());
            juce::Path response;
            for (int i = 0; i <= 192; ++i)
            {
                const double hz = 20 * std::pow(1000., double(i) / 192);
                const float x = plot.getX() + plot.getWidth() * i / 192.f;
                const float pointY = y(GraphicEqDesign::targetDb(*curve, hz));
                if (i == 0) response.startNewSubPath(x, pointY); else response.lineTo(x, pointY);
            }
            g.setColour(accent.withAlpha(.15f)); g.strokePath(response, juce::PathStrokeType(4));
            g.setColour(accent); g.strokePath(response, juce::PathStrokeType(1.5f));
            hifi::screenLabel(g, u("目标 / dB"), {int(plot.getX()), 138, int(plot.getWidth()), 14}, 9, hifi::muted);
            hifi::screenLabel(g, juce::String(high, 0), {int(plot.getRight()) - 28, int(plot.getY()), 28, 13}, 8, hifi::muted);
            hifi::screenLabel(g, juce::String(low, 0), {int(plot.getRight()) - 28, int(plot.getBottom()) - 13, 28, 13}, 8, hifi::muted);
            hifi::screenLabel(g, juce::String(int(curve->points.size())) + u(" 点 · 前级 ") + juce::String(curve->preampDb, 1) + " dB",
                {24, 111, width - 48, 15}, 9, hifi::copper);
        }
        else
        {
            hifi::screenText(g, valid ? u("参数 EQ") : u("无曲线预览"), plot.toNearestInt(), 17, hifi::muted);
        }
        hifi::lacquerGlass(g, {14.f, float(getHeight() - 78), float(width - 28), 60.f}, 3);
        hifi::screenText(g, status, {24, getHeight() - 70, width - 48, 44}, 10,
            valid ? accent : hifi::copper, juce::Justification::centredLeft, 3);
    }
private:
    friend juce::var runBuiltinEditorTests(const juce::File&);
    void parseText(std::string_view text, const juce::String& title)
    {
        auto finish = [&] { setTooltip(name + "\n" + status); repaint(); };
        auto fail = [&](const juce::String& error)
        { status = u("无法预览：") + error; document = juce::var(); curve.reset(); valid = false; finish(); };
        phaseHint = !manualPhase && initialPhase == PhaseMode::minimumPhase
            ? GraphicEqText::exportedPhase(text) : std::nullopt;
        phase = manualPhase.value_or(phaseHint.value_or(initialPhase));
        phaseSelector.setSelectedId(int(phase) + 1, juce::dontSendNotification);
        juce::String error;
        document = makeEqTextSession(text, title, error, phase);
        if (!document.isObject())
        {
            phaseSelector.setVisible(!pastedText && phase != PhaseMode::minimumPhase);
            fail(error);
            return;
        }
        if (document["eqTextImport"]["kind"].toString() == "graphic-eq")
        {
            GraphicEqCurve parsed; std::string detail;
            if (!GraphicEqText::parse(text, parsed, detail)) { fail(juce::String(detail)); return; }
            curve = std::move(parsed);
        }
        phaseSelector.setVisible(!pastedText);
        valid = true;
        updateValidStatus();
        finish();
    }
    void updateValidStatus()
    {
        auto estimate = curve ? graphicEqLatencyFloor(processingRate, phase) : juce::String();
        if (!curve && GraphicEqDesign::isLinearPhase(phase))
        {
            const auto minimum = LinearParametricEq::minimumLatencySamples(processingRate, phase == PhaseMode::shortLinearPhase);
            const auto metadata = document["eqTextImport"];
            int serial = int(metadata["processorCount"]);
            if (bool(metadata["channelAware"]))
                serial = std::max(int(metadata["channels"][0]["processorCount"]), int(metadata["channels"][1]["processorCount"]));
            if (minimum && serial > 0)
                estimate = u("参数 EQ 延迟至少约 ") + juce::String(1000.0 * minimum * serial / processingRate, 1) + " ms";
        }
        status = estimate.isEmpty() ? u("文本可解析 · 导入后检查滤波器")
            : estimate + u("\n实际延迟取决于曲线");
        if (phaseHint && curve) status += u("\n已读取导出相位");
    }
    static juce::String u(const char* text) { return juce::String::fromUTF8(text); }
    juce::Rectangle<float> plotArea() const { return {30.f, 160.f, float(getWidth() - 60), float(std::max(60, getHeight() - 278))}; }
    hifi::LookAndFeel theme;
    const PhaseMode initialPhase;
    PhaseMode phase;
    std::optional<PhaseMode> manualPhase, phaseHint;
    double processingRate;
    juce::ComboBox phaseSelector;
    juce::File previewedFile;
    juce::var document;
    std::optional<GraphicEqCurve> curve;
    juce::String name, status;
    bool valid = false, pastedText = false;
};
}
