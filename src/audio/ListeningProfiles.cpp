#include "ListeningProfiles.h"
#include "GraphicEqProcessor.h"
#include "GraphicEqText.h"
#include "PluginLibrary.h"
#include "YourRackListeningCurves.h"
#include <cstring>

namespace aura
{
const std::array<ListeningProfile, 2>& listeningProfiles()
{
    static const std::array<ListeningProfile, 2> profiles{{
        {"listening-profile:low-volume-light", "小音量补偿 · 轻度参考",
         "相对增加低频比例；固定前级−8.40dB。70→60phon人群纯音模型，非实测声压或个人校准。默认最小相位，曲线可编辑。",
         "low-volume-light.txt", 70, 60},
        {"listening-profile:low-volume-medium", "小音量补偿 · 中度参考",
         "更明显的低频比例补偿；固定前级−14.21dB。80→60phon人群纯音模型，非实测声压或个人校准。默认最小相位，曲线可编辑。",
         "low-volume-medium.txt", 80, 60}
    }};
    return profiles;
}
const ListeningProfile* findListeningProfile(const juce::String& choice)
{
    for (const auto& profile : listeningProfiles()) if (choice == profile.choiceId) return &profile;
    return nullptr;
}
std::string listeningProfileSource(const ListeningProfile& selected)
{
    const auto* profile = findListeningProfile(selected.choiceId);
    if (!profile) return {};
    // Match original names rather than depending on generated C++ identifiers.
    for (int i = 0; i < YourRackListeningCurves::namedResourceListSize; ++i)
    {
        const auto* name = YourRackListeningCurves::namedResourceList[i];
        const auto* filename = YourRackListeningCurves::getNamedResourceOriginalFilename(name);
        if (filename && std::strcmp(filename, profile->filename) == 0)
        {
            int size = 0;
            const auto* bytes = YourRackListeningCurves::getNamedResource(name, size);
            if (bytes && size > 0) return {bytes, std::size_t(size)};
        }
    }
    return {};
}
std::unique_ptr<Slot> makeListeningProfile(PluginLibrary& library, const juce::String& choice)
{
    const auto* profile = findListeningProfile(choice);
    if (!profile) return {};
    const auto source = listeningProfileSource(*profile);
    GraphicEqCurve curve; std::string error;
    if (!GraphicEqText::parse(source, curve, error)) return {};
    auto slot = library.builtin("graphic-eq");
    auto* processor = slot ? dynamic_cast<GraphicEqProcessor*>(slot->processor.get()) : nullptr;
    const auto title = juce::String::fromUTF8(profile->title);
    if (!processor || !processor->setCurve(curve, error, source, title.toStdString())) return {};
    if (!slot->sessionRecord.isObject()) slot->sessionRecord = new juce::DynamicObject;
    slot->sessionRecord.getDynamicObject()->setProperty("displayName", title);
    auto* reference = new juce::DynamicObject;
    reference->setProperty("id", profile->choiceId);
    reference->setProperty("model", "ISO226:2003 contour difference");
    reference->setProperty("referencePhon", profile->referencePhon);
    reference->setProperty("listeningPhon", profile->listeningPhon);
    reference->setProperty("initialReferenceOnly", true);
    reference->setProperty("measuredListeningSpl", false);
    slot->sessionRecord.getDynamicObject()->setProperty("listeningReference", juce::var(reference));
    return slot;
}
}
