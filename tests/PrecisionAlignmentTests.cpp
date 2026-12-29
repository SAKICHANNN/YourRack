#include "audio/ChannelAlignmentProcessor.h"
#include "audio/PluginLibrary.h"
#include <complex>
#include <cstring>

namespace aura
{
juce::var runPrecisionAlignmentProcessorTests()
{
    juce::Array<juce::var> cases;int failed=0;
    const auto check=[&](const juce::String& name,bool passed)
    {
        auto* row=new juce::DynamicObject();row->setProperty("name",name);row->setProperty("passed",passed);
        cases.add(juce::var(row));failed+=!passed;
    };
    PluginLibrary library;
    const auto* descriptor=library.findBuiltin("precision-alignment");
    check("precision alignment has a distinct discoverable identity and exact rate gate",descriptor
        && descriptor->sampleRates.eligibility(44100)==PluginLibrary::SampleRateEligibility::allowed
        && descriptor->sampleRates.eligibility(48000.5)==PluginLibrary::SampleRateEligibility::rejected);
    auto effect=std::make_unique<ChannelAlignmentProcessor>(true);
    effect->setParameterPlain("leftDelayMs",.010f);effect->setParameterPlain("rightDelayMs",1.137f);
    effect->setParameterPlain("leftGainDb",-3);effect->setParameterPlain("rightInvert",1);
    juce::MemoryBlock state;effect->getStateInformation(state);
    check("precision state is exact bounded FAL1 and retains canonical controls",effect->stateSaveSucceeded()
        && state.getSize()==32 && std::memcmp(state.getData(),"FAL1",4)==0);
    auto legacy=std::make_unique<ChannelAlignmentProcessor>();juce::MemoryBlock legacyState;legacy->getStateInformation(legacyState);
    legacy->setStateInformation(state.getData(),int(state.getSize()));
    check("legacy alignment refuses precision state without changing settings",!legacy->stateWasAccepted()
        && legacy->settings()==ChannelAlignmentSettings{});
    const auto before=effect->settings();effect->setStateInformation(legacyState.getData(),int(legacyState.getSize()));
    check("precision alignment refuses CHN1 without silently rounding or changing controls",!effect->stateWasAccepted()
        && effect->settings()==before);
    effect->setStateInformation(state.getData(),int(state.getSize()));
    for(const double rate:internalProcessingSampleRates)
    {
        auto restored=std::make_unique<ChannelAlignmentProcessor>(true);
        restored->setStateInformation(state.getData(),int(state.getSize()));
        effect->prepareToPlay(rate,256);restored->prepareToPlay(rate,256);
        check("precision state prepares with common64 and complete FIR history at "+juce::String(rate),restored->stateWasAccepted()
            && restored->settings()==before && restored->isPrepared() && restored->getLatencySamples()==64
            && restored->preparedInputHistorySamples()==std::size_t(std::ceil(rate*.02))+128);
        juce::AudioBuffer<float> a(2,12000),b(2,12000);a.clear();
        a.setSample(0,0,.125f);a.setSample(1,17,-.0625f);b.makeCopyOf(a);
        juce::MidiBuffer midi;
        for(int at=0;at<a.getNumSamples();)
        {
            const int n=std::min(256,a.getNumSamples()-at);
            juce::AudioBuffer<float> av(a.getArrayOfWritePointers(),2,at,n),bv(b.getArrayOfWritePointers(),2,at,n);
            effect->processBlock(av,midi);restored->processBlock(bv,midi);at+=n;
        }
        bool equal=true;for(int c=0;c<2;++c)equal &= std::memcmp(a.getReadPointer(c),b.getReadPointer(c),12000*sizeof(float))==0;
        check("FAL1 restored precision processor reproduces complete delayed PCM at "+juce::String(rate),equal);
        effect->releaseResources();restored->releaseResources();
    }
    for(const int factor:{1,2,4,8})
    {
        auto graph=std::make_unique<ProcessGraph>();graph->protection=false;
        graph->lanes[0]->slots.push_back(library.builtin("precision-alignment"));
        auto* precision=dynamic_cast<ChannelAlignmentProcessor*>(graph->lanes[0]->slots[0]->processor.get());
        precision->setParameterPlain("leftDelayMs",.010f);
        bool good=graph->setOversamplingFactor(factor).isEmpty() && graph->prepare(48000,256).isEmpty();
        good &= graph->internalGraphLatencySamples()==64 && graph->preparedInputHistory().kind==PreparedInputHistory::Kind::finite
            && graph->preparedInputHistory().warmupCoverageSamples>=std::uint64_t(std::ceil((48000.*factor*.02+128)/factor));
        check("compiled graph retains relative fractional target and compensates only common64 at OS"+juce::String(factor),good
            && precision->settings().leftDelayMs==.010f && precision->getLatencySamples()==64);
        graph->release();juce::String error;const auto session=graph->session(&error);
        auto loaded=std::make_unique<ProcessGraph>();const auto loadError=loaded->loadSession(session,library);
        auto* copy=loadError.isEmpty() && !loaded->lanes[0]->slots.empty()
            ? dynamic_cast<ChannelAlignmentProcessor*>(loaded->lanes[0]->slots[0]->processor.get()):nullptr;
        check("precision builtin and FAL1 survive actual graph save/reopen at OS"+juce::String(factor),error.isEmpty()
            && loadError.isEmpty() && copy && copy->isPrecisionAlignment() && copy->settings().leftDelayMs==.010f);
    }
    auto graph=std::make_unique<ProcessGraph>();graph->protection=false;
    graph->lanes[0]->slots.push_back(library.builtin("precision-alignment"));
    auto parallel=std::make_unique<Lane>("Parallel");parallel->gainDb=0;
    auto trim=library.builtin("Trim");parallel->slots.push_back(std::move(trim));graph->lanes.push_back(std::move(parallel));
    const bool prepared=graph->prepare(48000,256).isEmpty();
    juce::AudioBuffer<float> in(2,256),out(2,256);in.clear();in.setSample(0,0,.125f);in.setSample(1,0,-.125f);
    if(prepared)graph->process(in.getArrayOfReadPointers(),2,out.getArrayOfWritePointers(),2,256);
    bool exact=prepared && graph->pdcLatency==64;
    for(int c=0;c<2;++c)for(int n=0;n<256;++n)
        exact &= out.getSample(c,n)==(n==64 ? (c==0?.25f:-.25f):0.f);
    check("parallel dry path aligns to common64 instead of doubling at different times",exact);
    graph->stop();
    auto* result=new juce::DynamicObject();result->setProperty("cases",cases);result->setProperty("failed",failed);
    return juce::var(result);
}
}
