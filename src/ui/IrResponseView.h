#pragma once
#include "HifiLookAndFeel.h"
#include "audio/IrAssetCodec.h"
#include "IrSpectrumSnapshot.h"
#include <cmath>

namespace aura
{
// Owned original-response snapshot shared by authoring and live worker editors.
class IrResponseView final : public juce::Component
{
public:
    IrResponseView(const juce::String& text, const IrAsset* source, const juce::String& processing, std::function<void()> replace)
        : processingSummary(processing)
    {
        if (source) asset = *source; // Owned snapshot; never retain a processor pointer.
        float largest = 0;
        for (const auto& path : asset.matrix) for (float sample : path) largest = std::max(largest, std::abs(sample));
        if (largest > 1) upperDb = 20 * std::ceil(20 * std::log10(largest) / 20);
        details.setMultiLine(true); details.setReadOnly(true); details.setScrollbarsShown(true);
        metadataTheme.setColour(juce::ScrollBar::thumbColourId, hifi::accent.withAlpha(.65f));
        metadataTheme.setColour(juce::ScrollBar::backgroundColourId, hifi::base);
        metadataTheme.setColour(juce::TextEditor::outlineColourId, juce::Colour(0xff465054));
        metadataTheme.setColour(juce::TextEditor::focusedOutlineColourId, hifi::accent);
        details.setLookAndFeel(&metadataTheme); details.setFont(juce::Font(juce::FontOptions(11)));
        details.setColour(juce::TextEditor::backgroundColourId, juce::Colour(0xff101619));
        details.setColour(juce::TextEditor::textColourId, hifi::muted); details.setText(text);
        details.setComponentID("irMetadata"); addAndMakeVisible(details);
        button.setButtonText(juce::String::fromUTF8("替换响应 / 修复资产…")); button.onClick = std::move(replace);
        button.setTooltip(juce::String::fromUTF8("停止播放后导入独立校正、四通道矩阵或两份立体声响应；原会话保留到新响应完整验证通过。"));
        button.setComponentID("replaceIr"); addAndMakeVisible(button);
        button.setVisible(bool(button.onClick)); button.setEnabled(bool(button.onClick));
        range.setComponentID("irTimeRange"); range.addItem(juce::String::fromUTF8("前 40 ms"), 1);
        range.addItem(juce::String::fromUTF8("完整响应"), 2); range.setSelectedId(1, juce::dontSendNotification);
        range.onChange = [this] { rebuildEnvelope(); repaint(); };
        range.setEnabled(source != nullptr); addAndMakeVisible(range);
        domain.setComponentID("irDisplayDomain"); domain.setTitle(juce::String::fromUTF8("响应视图"));
        domain.addItem(juce::String::fromUTF8("时间响应"), 1); domain.addItem(juce::String::fromUTF8("频率响应"), 2);
        domain.setSelectedId(1, juce::dontSendNotification); domain.setEnabled(source != nullptr);
        domain.setTooltip(juce::String::fromUTF8("频率视图使用全部原始系数、源采样率的 FFT；512个对数频点取最近FFT bin。不加窗、不归一化；不包含Mix、重采样、其他插件或实测扬声器声学响应。"));
        domain.onChange = [this]
        {
            if (domain.getSelectedId() == 2 && !spectrumAttempted) { spectrumAttempted = true; spectrum.build(asset); }
            range.setEnabled(asset.sourceRate != 0 && domain.getSelectedId() != 2); repaint();
        };
        addAndMakeVisible(domain);
        rebuildEnvelope(); setSize(880, 770);
    }
    ~IrResponseView() override { details.setLookAndFeel(nullptr); }
    void setReplacementAction(std::function<void()> replace, const juce::String& title = {}, const juce::String& tooltip = {})
    {
        button.onClick = std::move(replace);
        if (title.isNotEmpty()) button.setButtonText(title);
        if (tooltip.isNotEmpty()) button.setTooltip(tooltip);
        button.setVisible(bool(button.onClick)); button.setEnabled(bool(button.onClick));
        replacementInHeader = bool(button.onClick);
        resized();
        repaint();
    }
    void resized() override
    {
        range.setBounds(getWidth() - 220, 150, 172, 30);
        domain.setBounds(getWidth() - 414, 150, 180, 30);
        details.setBounds(48, 536, getWidth() - 96, getHeight() - 630);
        button.setBounds(getWidth() - 308, replacementInHeader ? 20 : getHeight() - 66, 260, 34);
    }
    void paint(juce::Graphics& g) override
    {
        g.fillAll(hifi::base); hifi::chassis(g, getLocalBounds().reduced(10));
        hifi::label(g, "YourRack / SPATIAL RESPONSE", {32, 26, 450, 18}, 10, hifi::accent);
        hifi::label(g, asset.sourceRate ? juce::String(asset.metadata.title) : juce::String::fromUTF8("响应资产待修复"),
            {32, 54, getWidth() - 64, 36}, 25);
        hifi::inset(g, {32, 104, getWidth() - 64, 82});
        hifi::screenLabel(g, "ORIGINAL / EMBEDDED", {48, 116, 260, 18}, 10, hifi::accent);
        hifi::screenLabel(g, processingSummary, {getWidth() / 2 + 12, 116, getWidth() / 2 - 60, 20}, 12, hifi::muted);
        const auto count = asset.matrix[0].size();
        hifi::screenLabel(g, asset.sourceRate ? juce::String(asset.sourceRate) + " Hz / " + juce::String(int64_t(count))
            + juce::String::fromUTF8(" 系数/路径") : juce::String::fromUTF8("原状态保留 · 选择有效响应进行修复"), {48, 143, 400, 23}, 15);
        const bool frequency = domain.getSelectedId() == 2;
        hifi::label(g, frequency ? juce::String::fromUTF8("全部原始系数的路径传递幅度 · 源采样率 FFT · 不含 Mix / 重采样 / 声学测量")
            : juce::String::fromUTF8("时间轴：原始响应 / 幅度：每显示区间的绝对峰值"), {48, 194, getWidth() - 96, 18}, 10, hifi::muted);
        const int w = (getWidth() - 80) / 2;
        constexpr const char* names[]{"LL / LEFT > LEFT", "LR / RIGHT > LEFT", "RL / LEFT > RIGHT", "RR / RIGHT > RIGHT"};
        for (int path = 0; path < 4; ++path)
        {
            const juce::Rectangle<int> box(32 + (path % 2) * (w + 16), 224 + (path / 2) * 146, w, 134);
            hifi::inset(g, box);
            const auto colour = path == 0 || path == 3 ? hifi::accent : juce::Colour(0xff91b3ab);
            hifi::screenLabel(g, names[path], box.withX(box.getX() + 14).withY(box.getY() + 9).withHeight(18), 10, colour);
            auto plot = box.reduced(16, 32).toFloat(); plot.removeFromLeft(27); plot.removeFromBottom(2);
            const float topDb = frequency ? float(spectrum.upperDb) : upperDb;
            const std::array<float, 4> grid{topDb, topDb > 0 ? 0.0f : -20.0f, -40.0f, -80.0f};
            for (float db : grid)
            {
                const float y = plot.getY() + plot.getHeight() * (topDb - db) / (topDb + 100);
                hifi::screenLine(g, plot.getX(), float(int(y)), plot.getRight(), float(int(y)), hifi::muted.withAlpha(.16f));
                hifi::screenLabel(g, juce::String(db, 0), {box.getX() + 12, int(y) - 6, 29, 13}, 8, hifi::muted);
            }
            if (frequency && spectrum.available)
            {
                juce::Path curve;
                for (size_t n = 0; n < IrSpectrumSnapshot::points; ++n)
                {
                    const float magnitude = spectrum.magnitudes[size_t(path)][n];
                    const float db = magnitude > 0 ? juce::jlimit(-100.0f, topDb, 20 * std::log10(magnitude)) : -100.0f;
                    const float x = plot.getX() + plot.getWidth() * float(std::clamp(std::log(spectrum.frequencies[n] / 20) / std::log(spectrum.maximumHz / 20), 0.0, 1.0));
                    const float y = plot.getY() + plot.getHeight() * (topDb - db) / (topDb + 100);
                    if (n == 0) curve.startNewSubPath(x, y); else curve.lineTo(x, y);
                }
                hifi::screenPath(g, curve, colour, 1.6f);
                for (double hz : {20.0, 100.0, 1000.0, 10000.0, 20000.0})
                {
                    if (hz > spectrum.maximumHz) continue;
                    const float x = plot.getX() + plot.getWidth() * float(std::log(hz / 20) / std::log(spectrum.maximumHz / 20));
                    hifi::screenLine(g, float(int(x)), plot.getY(), float(int(x)), plot.getBottom(), hifi::muted.withAlpha(.16f));
                    hifi::screenLabel(g, hz >= 1000 ? juce::String(hz / 1000, 0) + "k" : juce::String(hz, 0),
                        {int(x) - 17, box.getBottom() - 23, 34, 14}, 8, hifi::muted);
                }
            }
            else if (frequency) hifi::screenLabel(g, juce::String::fromUTF8("无法计算有限频率响应"), plot.toNearestInt(), 11, hifi::muted);
            else if (asset.sourceRate)
            {
                for (size_t n = 0; n < bins[size_t(path)].size(); ++n)
                {
                    const float peak = bins[size_t(path)][n]; if (peak <= 1e-5f) continue;
                    const float db = juce::jlimit(-100.0f, upperDb, 20 * std::log10(peak));
                    const float x = plot.getX() + plot.getWidth() * float(n) / 512;
                    const float y = plot.getY() + plot.getHeight() * (upperDb - db) / (upperDb + 100);
                    hifi::screenLine(g, x, plot.getBottom(), x, y, colour.withAlpha(.85f));
                }
                hifi::screenLabel(g, "0 ms", {int(plot.getX()), box.getBottom() - 23, 70, 14}, 8, hifi::muted);
                hifi::screenLabel(g, juce::String(displayMs, 2) + " ms", {int(plot.getRight()) - 78, box.getBottom() - 23, 78, 14}, 8, hifi::muted);
            }
            else hifi::screenLabel(g, juce::String::fromUTF8("无有效响应 · 不绘制波形"), plot.toNearestInt(), 11, hifi::muted);
        }
        hifi::label(g, frequency ? "FIR TRANSFER / dB re 1 / DISPLAY FLOOR -100 dB / FFT BIN " + juce::String(spectrum.binHz, 3) + " Hz"
            : "COEFFICIENT MAGNITUDE / dB re 1 / -100 to " + juce::String(upperDb, 0) + " dB", {32, 516, getWidth() - 64, 16}, 9, hifi::muted);
        hifi::label(g, juce::String::fromUTF8(button.onClick ? "原始响应与处理延迟分开显示 · 不归一化、不裁剪资产" : "打开时只读快照 · 不归一化、不裁剪资产 · 在停止后的图编辑中替换响应"), {32, getHeight() - 65, getWidth() - (button.onClick ? 356 : 64), 34}, 10, hifi::muted);
    }
private:
    void rebuildEnvelope()
    {
        for (auto& path : bins) path.fill(0);
        if (!asset.sourceRate || asset.matrix[0].empty()) { displayMs = 0; return; }
        const size_t count = range.getSelectedId() == 1
            ? std::min(asset.matrix[0].size(), size_t(std::ceil(asset.sourceRate * .04))) : asset.matrix[0].size();
        displayMs = 1000.0 * double(count) / asset.sourceRate;
        for (size_t path = 0; path < 4; ++path)
            for (size_t n = 0; n < count; ++n)
            {
                const auto bin = std::min(size_t(511), n * 512 / count);
                bins[path][bin] = std::max(bins[path][bin], std::abs(asset.matrix[path][n]));
            }
    }
    juce::String processingSummary;
    IrAsset asset;
    std::array<std::array<float, 512>, 4> bins{};
    double displayMs = 0;
    float upperDb = 0;
    IrSpectrumSnapshot spectrum;
    bool spectrumAttempted = false, replacementInHeader = false;
    hifi::LookAndFeel metadataTheme;
    juce::TextEditor details; juce::TextButton button; juce::ComboBox range, domain;
};
}
