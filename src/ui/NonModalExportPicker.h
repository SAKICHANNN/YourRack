#pragma once
#include "HifiLookAndFeel.h"
#include <functional>
#include <utility>

namespace aura
{
// A normal window: choosing a file must not put Stop/MUTE behind a modal loop.
// The caller captures its payload and owns destination/write validation.
class NonModalExportPicker : public juce::DocumentWindow
{
public:
    struct Description { juce::String title, extension, fileType, help; };
private:
    class Hint final : public juce::Component
    {
    public:
        explicit Hint(const juce::String& text) { lines.addLines(text); setTitle(text); }
        void paint(juce::Graphics& g) override
        {
            for (int i = 0; i < juce::jmin(2, lines.size()); ++i)
                hifi::label(g, lines[i], {0, i * 20, getWidth(), 19}, 14, hifi::ink);
        }
    private:
        juce::StringArray lines;
    };
    class Browser final : public juce::Component, private juce::FileBrowserListener
    {
    public:
        Browser(const juce::File& initial, const Description& description, std::function<void(const juce::File&)> done)
            : filter("*." + description.extension, "*", description.fileType),
              files(juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles,
                    initial, &filter, nullptr), extension(description.extension), help(description.help), complete(std::move(done))
        {
            addAndMakeVisible(files); addAndMakeVisible(help); addAndMakeVisible(save); addAndMakeVisible(cancel);
            files.setFilenameBoxLabel("FILE"); files.addListener(this);
            save.onClick = [this] { if (files.currentFileIsValid()) complete(files.getSelectedFile(0).withFileExtension(extension)); };
            cancel.onClick = [this] { complete({}); };
            selectionChanged(); setSize(680, 520);
        }
        ~Browser() override { files.removeListener(this); }
        void resized() override
        {
            auto area = getLocalBounds().reduced(16); help.setBounds(area.removeFromTop(42));
            auto buttons = area.removeFromBottom(42); cancel.setBounds(buttons.removeFromRight(100).reduced(4));
            save.setBounds(buttons.removeFromRight(100).reduced(4)); files.setBounds(area);
        }
    private:
        void selectionChanged() override { save.setEnabled(files.currentFileIsValid()); }
        void fileClicked(const juce::File&, const juce::MouseEvent&) override {}
        void fileDoubleClicked(const juce::File&) override { if (save.isEnabled()) save.onClick(); }
        void browserRootChanged(const juce::File&) override { selectionChanged(); }
        juce::WildcardFileFilter filter;
        juce::FileBrowserComponent files;
        juce::String extension;
        Hint help;
        juce::TextButton save{juce::String::fromUTF8("保存")}, cancel{juce::String::fromUTF8("取消")};
        std::function<void(const juce::File&)> complete;
    };
public:
    NonModalExportPicker(juce::Component& owner, const juce::File& initial, Description description,
                         std::function<void(const juce::File&)> done, bool show = true)
        : DocumentWindow(description.title, hifi::base, closeButton), complete(std::move(done))
    {
        setLookAndFeel(&owner.getLookAndFeel()); setUsingNativeTitleBar(true); setResizable(true, false);
        setResizeLimits(680, 550, 1600, 1200);
        setContentOwned(new Browser(initial, description, complete), true);
        centreAroundComponent(&owner, 680, 550); setVisible(show);
    }
    ~NonModalExportPicker() override { clearContentComponent(); setLookAndFeel(nullptr); }
    void closeButtonPressed() override { complete({}); }
private:
    std::function<void(const juce::File&)> complete;
};
}
