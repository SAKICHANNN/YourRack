#include "audio/ClapPlugin.h"
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace aura
{
juce::var runClapSteppedParameterTests(const juce::File& fixture)
{
    juce::Array<juce::var> cases, actualSelections; int failed = 0;
    auto check = [&](const juce::String& name, bool pass)
    {
        auto* row = new juce::DynamicObject(); row->setProperty("name", name); row->setProperty("passed", pass);
        cases.add(juce::var(row)); failed += !pass;
    };
    juce::DynamicLibrary module; juce::String error;
    const bool opened = module.open(fixture.getFullPathName());
    auto mode = reinterpret_cast<bool (*)(int,double,double,double)>(module.getFunction("AuraClapParameterRangeMode"));
    auto longText = reinterpret_cast<void (*)(int)>(module.getFunction("AuraClapLongParameterTextMode"));
    auto last = reinterpret_cast<double (*)()>(module.getFunction("AuraClapLastParameterEventValue"));
    auto count = reinterpret_cast<uint64_t (*)()>(module.getFunction("AuraClapParameterEventCount"));
    auto edit = reinterpret_cast<void (*)(int,double)>(module.getFunction("AuraClapNativeEdit"));
    auto readOnly = reinterpret_cast<void (*)(int)>(module.getFunction("AuraClapReadOnlyParameter"));
    check("actual fixture parameter controls available", opened && mode && last && count && edit && readOnly);
    juce::StringArray ids;
    const auto descriptions = ClapPlugin::scan(fixture, &error, &ids);
    const int stereoIndex = ids.indexOf("org.aura.fixture.stereo");
    check("fixture retains original default native identities", descriptions.size() == 2 && ids.size() == 2
        && ids.contains("org.aura.fixture.stereo") && ids.contains("org.aura.fixture.mono"));
    if (mode && last && count && edit && readOnly && stereoIndex >= 0)
    {
        struct Restore { decltype(mode) f; decltype(readOnly) r; ~Restore() { r(0); f(0,0,0,0); } } restore{mode,readOnly};
        auto create = [&] { return ClapPlugin::create(descriptions[stereoIndex], error, ids[stereoIndex]); };
        auto saved = [](ClapPlugin& p, juce::MemoryBlock& state)
        {
            p.getStateInformation(state); double value = std::numeric_limits<double>::quiet_NaN();
            if (state.getSize() == sizeof(value)) std::memcpy(&value,state.getData(),sizeof(value));
            return value;
        };
        auto process = [](ClapPlugin& p, double gain)
        {
            juce::AudioBuffer<float> pcm(2, 64); juce::MidiBuffer midi;
            for (int n=0;n<64;++n) { pcm.setSample(0,n,.125f); pcm.setSample(1,n,-.25f); }
            p.processBlock(pcm,midi);
            bool okay = !p.activationFailed();
            for (int n=0;n<64;++n)
                okay &= pcm.getSample(0,n) == .125f*float(gain) && pcm.getSample(1,n) == -.25f*float(gain);
            return okay;
        };
        for (const auto range : {std::array<int,3>{0,10,7}, {0,31,9}, {-10,10,-7}, {10,20,17}, {0,1,1}})
        {
            const auto label = juce::String(range[0])+".."+juce::String(range[1])+" / ";
            check(label+"opt-in stepped fixture accepts range", mode(1,range[0],range[1],range[2]));
            auto plugin = create(); check(label+"production adapter loads instance", plugin && plugin->getParameters().size()==1);
            if (!plugin || plugin->getParameters().size()!=1) continue;
            auto& parameter = *plugin->getParameters()[0];
            check(label+"step and boolean metadata", parameter.isDiscrete() && parameter.getNumSteps()==range[1]-range[0]+1
                && parameter.isBoolean()==(range[0]==0 && range[1]==1));
            check(label+"default readout retains exact native integer", parameter.getText(parameter.getDefaultValue(),128).getDoubleValue()==range[2]);
            juce::MemoryBlock state;
            for (int value=range[0];value<=range[1];++value)
            {
                const auto before = count();
                parameter.setValueNotifyingHost(parameter.getValueForText(juce::String(value)));
                const double actual = saved(*plugin,state);
                auto* selection=new juce::DynamicObject();selection->setProperty("range",label);
                selection->setProperty("requested",value);selection->setProperty("actualEvent",last());
                selection->setProperty("actualSavedState",actual);selection->setProperty("hostNormalised",parameter.getValue());
                actualSelections.add(juce::var(selection));
                check(label+"text to real inactive flush "+juce::String(value), count()==before+1 && last()==value && actual==value
                    && parameter.getText(parameter.getValue(),128).getDoubleValue()==value);
                // Reload the independently requested native value, not a possibly
                // already-wrong state saved by the old host.
                const double requested=value; plugin->setStateInformation(&requested,sizeof(requested));
                const auto eventsBefore = count();
                check(label+"native state restore and readback "+juce::String(value), saved(*plugin,state)==requested
                    && count()==eventsBefore && parameter.getText(parameter.getValue(),128).getDoubleValue()==requested);
            }
            plugin->prepareToPlay(48000,256); check(label+"offline processing prepares", !plugin->activationFailed());
            for (int value=range[0];value<=range[1];++value)
            {
                const auto before=count();
                const float normalised=float(double(value-range[0])/double(range[1]-range[0]));
                parameter.setValueNotifyingHost(normalised);
                const bool pcm=process(*plugin,value);
                check(label+"normalised slider to actual process event and PCM "+juce::String(value), pcm && count()==before+1 && last()==value
                    && parameter.getText(parameter.getValue(),128).getDoubleValue()==value);
            }
            const auto before=count(); edit(1,range[2]);
            const bool pcm=process(*plugin,range[2]);
            check(label+"native output event readout does not echo to plugin", pcm && count()==before
                && parameter.getText(parameter.getValue(),128).getDoubleValue()==range[2]);
            parameter.setValueNotifyingHost(0); parameter.setValueNotifyingHost(1);
            check(label+"latest pending selection coalesces to one event", process(*plugin,range[1]) && count()==before+1 && last()==range[1]);
            plugin->releaseResources();
        }
        check("continuous control enabled",mode(2,0,1,.5));
        {
            auto plugin=create();check("continuous control loads",bool(plugin));
            if(plugin)
            {
                auto& parameter=*plugin->getParameters()[0];juce::MemoryBlock state;
                check("continuous metadata unchanged",!parameter.isDiscrete()&&!parameter.isBoolean()
                    && parameter.getNumSteps()==juce::AudioProcessor::getDefaultNumParameterSteps());
                for(float value:{.125f,.2f,.7f,1.f})
                {
                    parameter.setValueNotifyingHost(value);const double actual=saved(*plugin,state);
                    check("continuous actual event preserves float value "+juce::String(value),last()==double(value)&&actual==double(value));
                }
            }
        }
        mode(1,0,10,7);readOnly(1);
        {
            auto plugin=create();check("readonly stepped control loads",bool(plugin));
            if(plugin)
            {
                juce::MemoryBlock state;plugin->getParameters()[0]->setValueNotifyingHost(1);
                check("readonly step refuses host changes",saved(*plugin,state)==7&&count()==0);
            }
        }
        readOnly(0);mode(0,0,0,0);
        {
            auto plugin=create();check("legacy fixture still loads",bool(plugin));
            if(plugin)
            {
                juce::MemoryBlock state;check("legacy fixture range and gain unchanged",saved(*plugin,state)==.5&&!plugin->getParameters()[0]->isDiscrete());
                plugin->prepareToPlay(48000,256);check("legacy stereo PCM unchanged",process(*plugin,.5));plugin->releaseResources();
            }
        }
        // Additional safety cases, appended after the unchanged 280-check
        // reproducer so its fixed before/after denominator stays identifiable.
        check("single-integer fractional endpoints accepted",mode(1,.2,1.2,1));
        {
            auto plugin=create();check("single-integer range loads",bool(plugin));
            if(plugin)
            {
                auto& p=*plugin->getParameters()[0];const auto labels=p.getAllValueStrings();juce::MemoryBlock state;
                check("single-integer step metadata and label avoid divide by zero",p.isDiscrete()&&p.getNumSteps()==1
                    &&p.getDefaultValue()==0&&labels.size()==1&&labels[0].getDoubleValue()==1);
                p.setValueNotifyingHost(.9f);
                check("single-integer host request remains its only actual choice",saved(*plugin,state)==1&&last()==1&&p.getValue()==0);
            }
        }
        for(const auto range:{std::array<double,3>{-1e308,1e308,0}, {0,1e12,0}})
        {
            const auto label=range[0]<0?juce::String("overflowing finite span / "):juce::String("large finite span / ");
            check(label+"fixture accepts range",mode(1,range[0],range[1],range[2]));
            auto plugin=create();check(label+"adapter loads",bool(plugin));
            if(!plugin)continue;
            auto& p=*plugin->getParameters()[0];juce::MemoryBlock state;
            check(label+"step count and listing stay bounded",p.isDiscrete()&&p.getNumSteps()==juce::AudioProcessor::getDefaultNumParameterSteps()
                &&p.getAllValueStrings().isEmpty());
            for(float target:{0.f,.5f,1.f})
            {
                p.setValueNotifyingHost(target);const double actual=saved(*plugin,state);
                const double wanted=target==0?range[0]:target==1?range[1]:range[0]*.5+range[1]*.5;
                check(label+"actual endpoint/middle remains finite "+juce::String(target),std::isfinite(actual)&&actual==wanted&&last()==wanted);
            }
        }
        check("fractional input fixture enabled",mode(1,-10,10,-7));
        {
            auto plugin=create();check("fractional input instance loads",bool(plugin));
            if(plugin)
            {
                auto& p=*plugin->getParameters()[0];juce::MemoryBlock state;
                for(double value:{-7.9,7.9})
                {
                    p.setValueNotifyingHost(p.getValueForText(juce::String(value,1)));
                    check("native plain text obeys truncation "+juce::String(value,1),saved(*plugin,state)==std::trunc(value)&&last()==std::trunc(value));
                }
            }
        }
        check("fixture refuses stepped range without integer",!mode(1,.2,.8,.5));
        check("long-label fixture control available",longText != nullptr);
        if (longText)
        {
            check("long-label stepped range enabled",mode(1,0,10,3));longText(1);
            auto plugin=create();check("long-label instance loads",bool(plugin));
            if(plugin)
            {
                auto& p=*plugin->getParameters()[0];const auto labels=p.getAllValueStrings();
                check("choice menu retains complete native label",labels.size()==11 && labels[7].length()>128
                    && labels[7]==p.getText(.7f,1024) && labels[3]==p.getCurrentValueAsText());
                if(labels.size()==11)
                {
                    juce::MemoryBlock state;const auto before=count();
                    p.setValueNotifyingHost(p.getValueForText(labels[7]));
                    check("long menu selection reaches real native event and state",saved(*plugin,state)==7
                        && count()==before+1 && last()==7 && p.getCurrentValueAsText()==labels[7]);
                }
            }
            longText(0);
        }
    }
    auto* result=new juce::DynamicObject();result->setProperty("cases",cases);result->setProperty("failed",failed);
    result->setProperty("actualSelections",actualSelections);
    juce::Array<juce::var> scanned;for(const auto& id:ids)scanned.add(id);result->setProperty("scannedNativeIds",scanned);
    result->setProperty("audioStreamsStarted",false);
    result->setProperty("scope","Production CLAP adapter with actual module flush/process/native events and native double state; offline PCM only, not hardware or all plugins.");
    return juce::var(result);
}
}
