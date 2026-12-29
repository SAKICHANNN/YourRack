#pragma once
#include "audio/DynamicEqProcessor.h"
#include "audio/PluginLibrary.h"
#include "audio/ProcessGraph.h"
#include "ui/DynamicEqEditor.h"
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#if defined(_MSC_VER)
 #define AURA_DEQ_TEST_NOINLINE __declspec(noinline)
#else
 #define AURA_DEQ_TEST_NOINLINE __attribute__((noinline))
#endif
namespace aura {
template<typename Check,typename Find>
AURA_DEQ_TEST_NOINLINE void runDynamicEqDetectorChecks(Check&& check,Find&& findControl,const juce::File& directory)
{
    auto effectStorage=std::make_unique<DynamicEqProcessor>();auto& effect=*effectStorage;effect.setParameterPlain("frequencyHz",80);effect.setParameterPlain("rangeDb",12);
    const auto encode=[](const char* magic,std::initializer_list<float> values)
    {
        juce::MemoryBlock result(4+4*values.size(),true);auto* bytes=static_cast<std::uint8_t*>(result.getData());
        std::memcpy(bytes,magic,4);std::size_t offset=4;
        for(float value:values){const auto bits=std::bit_cast<std::uint32_t>(value);
            for(unsigned n=0;n<4;++n)bytes[offset++]=std::uint8_t(bits>>(8*n));}
        return result;
    };
    juce::MemoryBlock legacy,trimmed,state;effect.getStateInformation(legacy);
    check("single detector export retains exact DEQ1 bytes",legacy==encode("DEQ1",{80,1,-24,4,12,10,100}));
    effect.setParameterPlain("outputTrimDb",-3);effect.getStateInformation(trimmed);
    check("single detector with headroom retains exact DEQ2 bytes",trimmed==encode("DEQ2",{80,1,-24,4,12,10,100,-3}));
    const auto old=effect.settings();
    check("detector plain control refuses fractional mode without changing targets",!effect.setParameterPlain("detectorMode",.5f)&&effect.settings()==old);
    auto* modeParameter=effect.getParameters().size()==9?dynamic_cast<juce::RangedAudioParameter*>(effect.getParameters()[8]):nullptr;
    check("dual detector mode appends a real ninth parameter",effect.setParameterPlain("detectorMode",1)&&modeParameter
        &&modeParameter->getParameterID()=="detectorMode");
    effect.getStateInformation(state);
    check("dual detector exports explicit DEQ3 rather than silently downgrading",state==encode("DEQ3",{80,1,-24,4,12,10,100,-3,1})
        &&state.getSize()==DynamicEqProcessor::detectorStateSize&&effect.stateSaveSucceeded());
    auto recalledStorage=std::make_unique<DynamicEqProcessor>();auto& recalled=*recalledStorage;recalled.setStateInformation(state.getData(),int(state.getSize()));
    check("DEQ3 round trip restores all targets and fresh unprepared mode",recalled.stateWasAccepted()&&recalled.settings()==effect.settings()&&!recalled.isPrepared());
    const auto target=recalled.settings();bool atomic=true;
    for(float badMode:{.5f,2.f,std::numeric_limits<float>::quiet_NaN()})
    {
        auto bad=state;auto* bytes=static_cast<unsigned char*>(bad.getData());const float changedFrequency=400;
        std::memcpy(bytes+4,&changedFrequency,4);std::memcpy(bytes+36,&badMode,4);
        recalled.setStateInformation(bad.getData(),int(bad.getSize()));atomic&=!recalled.stateWasAccepted()&&recalled.settings()==target;
    }
    check("malformed detector states reject before any older parameter can change",atomic);
    auto badMagic=state;static_cast<unsigned char*>(badMagic.getData())[3]='2';
    recalled.setStateInformation(badMagic.getData(),int(badMagic.getSize()));
    check("DEQ3 size with old magic rejects atomically",!recalled.stateWasAccepted()&&recalled.settings()==target);
    recalled.setStateInformation(state.getData(),int(state.getSize())-1);
    check("truncated detector state cannot partly apply",!recalled.stateWasAccepted()&&recalled.settings()==target);
    recalled.setStateInformation(trimmed.getData(),int(trimmed.getSize()));
    check("DEQ2 loading explicitly clears a previously selected dual mode",recalled.stateWasAccepted()&&recalled.settings().detectorMode==0&&recalled.settings().outputTrimDb==-3);
    recalled.setParameterPlain("detectorMode",1);recalled.setStateInformation(legacy.getData(),int(legacy.getSize()));
    check("DEQ1 loading clears newer detector and output targets",recalled.stateWasAccepted()&&recalled.settings().detectorMode==0&&recalled.settings().outputTrimDb==0);
    for (const double rate : {44100., 96000., 192000.})
    {
        DynamicEqProcessor base, trimmedOutput;
        for (auto* processor : {&base, &trimmedOutput})
        {
            processor->setParameterPlain("rangeDb", 12);
            processor->setParameterPlain("detectorMode", 1);
        }
        trimmedOutput.setParameterPlain("outputTrimDb", -3);
        base.prepareToPlay(rate, 1024);
        trimmedOutput.prepareToPlay(rate, 1024);
        juce::SmoothedValue<double> reference;
        reference.reset(rate, .02);
        reference.setCurrentAndTargetValue(trimmedOutput.settings().outputTrimDb);
        juce::MidiBuffer midi;
        bool exact = base.isPrepared() && trimmedOutput.isPrepared();
        int position = 0;
        for (int block = 0; block < 42; ++block)
        {
            if (block == 3) exact &= trimmedOutput.setParameterPlain("outputTrimDb", -18);
            if (block == 6) exact &= trimmedOutput.setParameterPlain("outputTrimDb", -7.25f);
            if (block == 20) exact &= trimmedOutput.setParameterPlain("outputTrimDb", 0);
            reference.setTargetValue(trimmedOutput.settings().outputTrimDb);
            const int frames = (block * 179) % 1024 + 1;
            juce::AudioBuffer<float> untreated(2, frames), actual(2, frames);
            for (int n = 0; n < frames; ++n)
            {
                untreated.setSample(0, n, float(.66 * std::sin((position + n) * .117)));
                untreated.setSample(1, n, n % 32 ? float(.21 * std::cos((position + n) * .134)) : -0.f);
            }
            actual.makeCopyOf(untreated);
            base.processBlock(untreated, midi);
            trimmedOutput.processBlock(actual, midi);
            for (int n = 0; n < frames; ++n)
            {
                const double gain = std::pow(10., reference.getNextValue() / 20);
                for (int ch = 0; ch < 2; ++ch)
                    exact &= std::bit_cast<std::uint32_t>(actual.getSample(ch, n))
                        == std::bit_cast<std::uint32_t>(float(double(untreated.getSample(ch, n)) * gain));
            }
            exact &= !base.processingFailed() && !trimmedOutput.processingFailed()
                && trimmedOutput.appliedOutputTrimDb() == float(reference.getCurrentValue())
                && trimmedOutput.destinationReductionDb() == base.destinationReductionDb();
            position += frames;
        }
        check("Dynamic EQ output trim matches per-sample gain during ramps and at rest at " + std::to_string(int(rate)), exact);
    }
    std::unique_ptr<juce::AudioProcessorEditor> editor(effect.createEditorAndMakeActive());auto* native=dynamic_cast<DynamicEqEditor*>(editor.get());
    auto* selector=native?dynamic_cast<juce::Button*>(findControl(*native,"dynamicEqDetectorMode")):nullptr;
    auto* outputControl=native?findControl(*native,"outputTrimDb"):nullptr;
    check("detector selector is an accessible first-view hardware display",selector&&selector->getWantsKeyboardFocus()
        &&selector->getButtonText().contains(juce::String::fromUTF8("双级平滑"))&&native->getLocalBounds().contains(selector->getBounds())
        &&outputControl&&!selector->getBounds().intersects(outputControl->getBounds()));
    if(selector)
    {
        selector->onClick();
        check("detector selector applies its actual host parameter immediately",effect.settings().detectorMode==0&&selector->getButtonText().contains(juce::String::fromUTF8("单级")));
        selector->onClick();check("detector selector returns to the optional warm mode",effect.settings().detectorMode==1);
        check("dual detector hardware selector renders with unchanged eight knobs",native->screenshot(directory.getChildFile("dynamic-eq-dual-detector.png")).isEmpty());
        auto* reset=dynamic_cast<juce::Button*>(findControl(*native,"dynamicEqReset"));if(reset)reset->onClick();
        check("processing RESET restores original detector while preserving output headroom",reset&&effect.settings().detectorMode==0
            &&effect.settings().rangeDb==0&&effect.settings().outputTrimDb==-3);
    }
    if(editor)effect.editorBeingDeleted(editor.get());
    PluginLibrary library;auto graphStorage=std::make_unique<ProcessGraph>();auto& graph=*graphStorage;graph.protection=false;auto slot=library.builtin("dynamic-eq");
    auto* actual=slot?dynamic_cast<DynamicEqProcessor*>(slot->processor.get()):nullptr;
    if(actual)actual->setStateInformation(state.getData(),int(state.getSize()));
    if(slot)graph.lanes[0]->slots.push_back(std::move(slot));
    juce::String error;const auto document=graph.session(&error);auto loadedStorage=std::make_unique<ProcessGraph>();auto& loaded=*loadedStorage;
    const auto loadError=loaded.loadSession(document,library);
    auto* restored=!loaded.lanes.empty()&&!loaded.lanes[0]->slots.empty()?dynamic_cast<DynamicEqProcessor*>(loaded.lanes[0]->slots[0]->processor.get()):nullptr;
    check("actual graph capture and reload accepts forty-byte detector state",actual&&error.isEmpty()&&loadError.isEmpty()&&!loaded.hasMissing()
        &&restored&&restored->settings()==target&&loaded.prepare(48000,256).isEmpty());
    loaded.release();
}
}
#undef AURA_DEQ_TEST_NOINLINE
