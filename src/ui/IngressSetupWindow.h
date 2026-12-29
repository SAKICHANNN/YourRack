#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>

namespace aura {
enum class IngressWiringHandoff { opened, launching, unavailable };
std::unique_ptr<juce::DocumentWindow> createIngressSetupWindow(
    const juce::File&, const juce::String& manifestSha256,
    const juce::String& scriptsDigest, std::function<void()> onClosed,
    std::function<IngressWiringHandoff()> onOpenWiring);
juce::var runIngressSetupUiChecks(const juce::File&, const juce::String&,
                                 const juce::String&, const juce::File& evidenceDirectory);
}
