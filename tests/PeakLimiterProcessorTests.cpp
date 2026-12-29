#include "audio/PeakLimiterProcessor.h"
#include "audio/PluginLibrary.h"
#include <cmath>

namespace aura
{
juce::var runPeakLimiterProcessorTests()
{
    juce::Array<juce::var> cases; int failed = 0;
    auto check = [&](const juce::String& name, bool passed)
    { auto* item = new juce::DynamicObject(); item->setProperty("name", name); item->setProperty("passed", passed); cases.add(juce::var(item)); failed += !passed; };
    PluginLibrary library;
    // Exercise actual native-provider PDC and sample-peak PCM at 4x internal rates.
    for (double rate : {44100.,48000.,88200.,96000.,176400.,192000.,352800.,384000.})
    {
        ProcessGraph graph; graph.protection = false;
        auto slot = library.builtin("peak-limiter");
        auto* limiter = slot ? dynamic_cast<PeakLimiterProcessor*>(slot->processor.get()) : nullptr;
        check("registry creates actual limiter " + juce::String(rate), limiter != nullptr);
        graph.master.slots.push_back(std::move(slot));
        juce::String error; const auto initial = graph.session(&error);
        const auto latency = int(std::ceil(rate * .003));
        check("limiter prepares and contributes actual graph PDC " + juce::String(rate), error.isEmpty() && graph.prepare(rate,256).isEmpty()
            && limiter && limiter->isPrepared() && graph.pdcLatency == latency);
        std::array<float,256> left{},right{},outLeft{},outRight{};
        const float* inputs[]{left.data(),right.data()}; float* outputs[]{outLeft.data(),outRight.data()};
        left.fill(2); right.fill(-1); bool pcm = true; double maximum = 0;
        for (int block = 0; block < 32; ++block)
        {
            graph.process(inputs,2,outputs,2,256);
            for (int frame = 0; frame < 256; ++frame)
            {
                const int age = block*256+frame;
                pcm &= std::isfinite(outLeft[frame]) && std::isfinite(outRight[frame])
                    && std::abs(outLeft[frame]) <= std::pow(10.,-1./20.)+1e-6
                    && std::abs(outLeft[frame]+2*outRight[frame]) <= 1e-6;
                if(age<latency) pcm &= outLeft[frame]==0 && outRight[frame]==0;
                else maximum=std::max(maximum,std::abs(double(outLeft[frame])));
            }
        }
        check("real graph hot stereo is linked, delayed and sample bounded " + juce::String(rate),pcm && maximum>.1);
        graph.stop(); const auto saved = graph.session(&error);
        check("limiter state is stable across processing " + juce::String(rate),error.isEmpty()
            && saved["master"]["slots"][0]["state"] == initial["master"]["slots"][0]["state"]);
        ProcessGraph recalled;
        check("saved limiter reloads as native provider " + juce::String(rate),recalled.loadSession(saved,library).isEmpty()
            && dynamic_cast<PeakLimiterProcessor*>(recalled.master.slots[0]->processor.get()) != nullptr);
        auto bad = saved.clone(); bad["master"]["slots"][0].getDynamicObject()->setProperty("state", juce::MemoryBlock{}.toBase64Encoding());
        ProcessGraph missing;
        check("empty limiter state is retained as missing, never silently defaulted " + juce::String(rate),missing.loadSession(bad,library).isEmpty()
            && !missing.master.slots[0]->processor && missing.master.slots[0]->error.contains("state restore failed"));
    }
    auto* report = new juce::DynamicObject();report->setProperty("count",cases.size());report->setProperty("failed",failed);report->setProperty("cases",juce::var(cases));return juce::var(report);
}
}
