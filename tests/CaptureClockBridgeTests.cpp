#include "transport/CaptureClockBridge.h"
#include "transport/CaptureRetention.h"
#include <array>
#include <cmath>
#include <iostream>
#include <numbers>

int main()
{
    int failed=0, count=0;
    auto check=[&](const char* name,bool ok){++count;failed+=!ok;std::cout<<(ok?"PASS ":"FAIL ")<<name<<'\n';};
    aura::CaptureClockBridge adapted;
    aura::ClockBridge original;
    check("default prepares original recovery contract", adapted.prepare(48000,48000,8192,2048,true,true)
        && original.prepare(48000,48000,8192,2048,true,true)
        && !adapted.metadata().fixedSrcActive && adapted.metadata().clockInputRate==48000
        && adapted.diagnostics().recoveryBudgetOutputFrames==original.diagnostics().recoveryBudgetOutputFrames);
    std::array<float,8192> left{},right{};left.fill(.125f);right.fill(-.25f);
    const float* input[2]{left.data(),right.data()};
    std::array<float,256> outL{},outR{},refL{},refR{};
    float* output[2]{outL.data(),outR.data()};float* expected[2]{refL.data(),refR.data()};
    bool same=adapted.pushCapturePacket(input,2048) && original.pushCapturePacket(input,2048);
    for(int block=0;block<6;++block)
    {
        aura::ClockBridge::SourceObservation actual,reference;
        same &= adapted.render(output,256,&actual) && original.render(expected,256,&reference);
        same &= outL==refL && outR==refR && actual.acquiredHead==reference.acquiredHead
            && actual.cursorAfter==reference.cursorAfter && actual.fractionAfter==reference.fractionAfter;
    }
    check("default facade preserves exact original PCM and source cursor",same);
    check("unsupported48k candidate is refused without fallback",!adapted.prepare(48000,44100,8192,16384,true,false,false,false,true)
        && adapted.diagnostics().status==aura::ClockBridge::Status::unprepared
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::unsupportedFormat);
    check("48k input remains excluded from precise48k output",!adapted.prepare(48000,48000,8192,16384,true,false,false,false,true)
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::unsupportedFormat);
    check("fixed conversion refuses a mismatched 44.1k family rate",!adapted.prepare(192000,88200,8192,16384,true,false,false,false,true)
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::unsupportedFormat);
    check("legacy reserve cannot silently enter fixed mode",!adapted.prepare(192000,44100,8192,16384,true,false,true,false,true));
    check("old recovery cannot silently grant larger fixed budget",!adapted.prepare(192000,44100,8192,16384,true,true,false,false,true));
    check("old short target cannot silently grow",!adapted.prepare(192000,44100,8192,2048,true,false,false,false,true)
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::bufferBudget);
    check("existing user16384 budget prepares genuine fixed converter",adapted.prepare(192000,44100,8192,16384,true,false,false,false,true)
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::none);
    for (uint32_t outputRate : {44100u,48000u})
      for (uint32_t hz : {88200u,96000u,176400u,192000u})
        for (uint32_t burst : {256u,1056u})
        {
            const auto budget=aura::CaptureClockBridge::requiredFixedPrefill(hz,outputRate,burst);
            aura::CaptureClockBridge planned;
            check("planned minimum admits complete production burst",budget>0
                && planned.prepare(hz,outputRate,8192,budget,true,false,false,false,true)
                && planned.metadata().clockInputRate==outputRate
                && planned.supportsOutputBurst(burst));
            check("one raw frame below minimum cannot admit this burst",budget>0
                && (!planned.prepare(hz,outputRate,8192,budget-1,true,false,false,false,true)
                    || !planned.supportsOutputBurst(burst)));
        }
    check("planner rejects excluded rates and invalid bursts",!aura::CaptureClockBridge::requiredFixedPrefill(48000,44100,256)
        && !aura::CaptureClockBridge::requiredFixedPrefill(48000,48000,256)
        && !aura::CaptureClockBridge::requiredFixedPrefill(96000,96000,256)
        && !aura::CaptureClockBridge::requiredFixedPrefill(192000,44100,0)
        && !aura::CaptureClockBridge::requiredFixedPrefill(192000,44100,8193)
        && !aura::CaptureClockBridge::requiredFixedPrefill(192000,48000,0)
        && !aura::CaptureClockBridge::requiredFixedPrefill(192000,48000,8193));
    const auto m=adapted.metadata();
    check("ready prefix and packet reserve fit selected raw budget",m.fixedSrcActive && m.rawInputRate==192000
        && m.clockInputRate==44100 && m.firstOutputRequiredRawFrames==6696
        && m.rawPacketReserveFrames==1920 && m.requiredRawTargetFrames==m.readyPrefixRawFrames+1920
        && m.requiredRawTargetFrames<=16384 && m.normalizedTargetFrames==1536);
    check("requested and actual1056 buffer both fit complete output quanta",adapted.supportsOutputBurst(480)
        && adapted.supportsOutputBurst(1056) && !adapted.supportsOutputBurst(2048) && !adapted.supportsOutputBurst(0));
    check("native source capacity remains original-rate and conservative",aura::transport::nativeCaptureDuration100ns(
        192000,16384,m.rawCapacityFrames,m.rawFilterLookaheadFrames)>0 && m.rawFilterLookaheadFrames==558);
    bool fed=adapted.push(input,8192) && adapted.push(input,8192);
    aura::ClockBridge::SourceObservation o;
    check("actual normalized SRC output is source backed",fed && adapted.render(output,256,&o)
        && o.sourceBacked && o.nominalRatio==1 && adapted.diagnostics().recoveryBudgetOutputFrames==0);
    aura::CaptureClockBridge precise48;
    check("same explicit raw budget prepares precise48k output",precise48.prepare(192000,48000,8192,16384,true,false,false,false,true));
    const auto m48=precise48.metadata();
    check("48k metadata uses real output domain and raw budget",m48.fixedSrcActive && m48.rawInputRate==192000
        && m48.clockInputRate==48000 && m48.rawPacketReserveFrames==1920
        && m48.requiredRawTargetFrames==m48.readyPrefixRawFrames+1920 && m48.requiredRawTargetFrames<=16384
        && m48.normalizedTargetFrames>=512 && m48.normalizedTargetFrames%256==0 && m48.rawFilterLookaheadFrames==512);
    check("48k requested and actual burst use complete output support",precise48.supportsOutputBurst(480)
        && precise48.supportsOutputBurst(1056) && !precise48.supportsOutputBurst(0));
    check("48k low target and legacy flags remain refused",!adapted.prepare(192000,48000,8192,2048,true,false,false,false,true)
        && adapted.preparationFailure()==aura::CaptureClockBridge::PreparationFailure::bufferBudget
        && !adapted.prepare(192000,48000,8192,16384,true,true,false,false,true)
        && !adapted.prepare(192000,48000,8192,16384,true,false,true,false,true)
        && !adapted.prepare(192000,48000,8192,16384,true,false,false,true,true));
    fed=precise48.push(input,8192) && precise48.push(input,8192);
    check("48k actual converter publishes source-backed normalized PCM",fed && precise48.render(output,256,&o)
        && o.sourceBacked && o.nominalRatio==1 && precise48.diagnostics().clockRatePath==3
        && precise48.diagnostics().recoveryBudgetOutputFrames==0);
    for (const uint32_t burst : {256u, 1056u, 8192u})
    {
        const auto budget = aura::CaptureClockBridge::requiredFixedPrefill(192000, 96000, burst);
        aura::CaptureClockBridge precise96, shortBudget;
        check("192-to-96 precision path includes the entire negotiated render burst in its budget", budget > 0
            && precise96.prepare(192000, 96000, 8192, budget, true, false, false, false, true)
            && precise96.metadata().clockInputRate == 96000 && precise96.supportsOutputBurst(burst)
            && (!shortBudget.prepare(192000, 96000, 8192, budget - 1, true, false, false, false, true)
                || !shortBudget.supportsOutputBurst(burst)));
    }
    aura::CaptureClockBridge precise96;
    check("192-to-96 precise filter emits source-backed audio without conceding its mode",
        precise96.prepare(192000, 96000, 8192, 16384, true, false, false, false, true)
        && precise96.push(input, 8192) && precise96.push(input, 8192) && precise96.render(output, 256, &o)
        && o.sourceBacked && o.nominalRatio == 1 && precise96.diagnostics().recoveryBudgetOutputFrames == 0);
    for (uint32_t targetRate : {88200u, 96000u})
    {
        aura::CaptureClockBridge filter;
        const auto sourceRate=2*targetRate;
        const double passHz=13.0*targetRate/32;
        const double stopHz=11.0*targetRate/16;
        bool clean=filter.prepare(sourceRate,targetRate,8192,16384,false,false,false,false,true);
        uint64_t frame=0;
        const auto feed=[&](uint32_t count)
        {
            for (uint32_t n=0;n<count;++n,++frame)
            {
                const double t=double(frame)/sourceRate;
                left[n]=float(.125*std::sin(2*std::numbers::pi*passHz*t));
                right[n]=float(.125*std::sin(2*std::numbers::pi*stopHz*t));
            }
            return filter.push(input,count);
        };
        clean=clean && feed(8192) && feed(8192);
        double passEnergy=0, foldedEnergy=0;
        for (int block=0;clean && block<192;++block)
        {
            clean=filter.render(output,256,&o) && o.sourceBacked && feed(512);
            if (block<64) continue;
            for (size_t n=0;n<outL.size();++n)
            {
                passEnergy+=double(outL[n])*outL[n];
                foldedEnergy+=double(outR[n])*outR[n];
            }
        }
        constexpr double referenceEnergy=128*256*.125*.125/2;
        const double passDb=10*std::log10(passEnergy/referenceEnergy);
        const double foldedDb=10*std::log10(foldedEnergy/referenceEnergy);
        std::cout<<sourceRate<<" to "<<targetRate<<": "<<passHz<<" Hz "<<passDb
            <<" dB; "<<stopHz<<" Hz residual "<<foldedDb<<" dB relative to input\n";
        check("half-rate precision converter preserves the high-frequency passband and suppresses the stopband alias",
            clean && std::abs(passDb)<.05 && foldedDb<-100);
        left.fill(.125f);right.fill(-.25f);
    }
    const auto budget882 = aura::CaptureClockBridge::requiredFixedPrefill(176400,88200,1056);
    aura::CaptureClockBridge precise882;
    check("176.4-to-88.2 planner admits the whole output burst and keeps the 44.1k family",
        budget882 > 0 && precise882.prepare(176400,88200,8192,budget882,true,false,false,false,true)
        && precise882.supportsOutputBurst(1056) && precise882.metadata().clockInputRate==88200
        && !aura::CaptureClockBridge::requiredFixedPrefill(192000,88200,1056));
    // Actual fixed converter and facade, with independent known device records.
    // Large absolute raw positions must be subtracted BEFORE conversion; their
    // fractional normalized position is not rounded into an invented PCM head.
    constexpr uint64_t captureOrigin=(uint64_t(1)<<53)+117;
    constexpr uint64_t renderOrigin=(uint64_t(1)<<53)+331;
    constexpr uint64_t qpcOrigin=1000000000;
    for (uint32_t outRate : {44100u,48000u})
      for (uint32_t inRate : {88200u,96000u,176400u,192000u})
        for (double ppm : {-100.0,0.0,100.0})
        {
            aura::CaptureClockBridge tracked;
            bool prepared=tracked.prepare(inRate,outRate,8192,16384,true,false,false,false,true)
                && tracked.push(input,8192) && tracked.push(input,8192);
            uint64_t lastCapture=0;
            for (uint64_t n=0;n<=1650;++n)
            {
                lastCapture=captureOrigin+uint64_t(std::llround(double(n)*double(inRate)/100*(1+ppm*1e-6)));
                tracked.observeCaptureClock(lastCapture,qpcOrigin+n*100000);
                tracked.observeRenderClock(renderOrigin+n*3840,384000,qpcOrigin+n*100000);
            }
            const bool rendered=prepared && tracked.render(output,256,&o);
            auto d=tracked.diagnostics();
            check("fixed facade fits original device coordinates in normalized grid",rendered && o.sourceBacked
                && d.clockRatePath==4 && d.clockRateReadinessFailure==0
                && std::abs(d.clockObservedCapturePpm-ppm)<.1 && std::abs(d.clockObservedRenderPpm)<1e-6
                && std::abs(o.correctionPpmAfter-o.correctionPpmBefore)<=50*256.0/outRate+1e-8);
            // One RAW frame backward is significant even when floor(frame*ratio)
            // would equal its predecessor on a downsampled coordinate grid.
            tracked.observeCaptureClock(lastCapture-1,qpcOrigin+1651*uint64_t(100000));
            tracked.observeRenderClock(renderOrigin+1651*uint64_t(3840),384000,qpcOrigin+1651*uint64_t(100000));
            const bool afterReset=tracked.render(output,256,&o);d=tracked.diagnostics();
            check("single raw frame regression revokes fresh and retained fixed authority",afterReset && d.clockRatePath!=4 && d.clockRatePath!=6);
        }
    aura::CaptureClockBridge invalidated;
    bool ready=invalidated.prepare(192000,44100,8192,16384,true,false,false,false,true)
        && invalidated.push(input,8192) && invalidated.push(input,8192);
    for(uint64_t n=0;n<=1650;++n)
    {
        invalidated.observeCaptureClock(captureOrigin+n*1920,qpcOrigin+n*100000);
        invalidated.observeRenderClock(renderOrigin+n*3840,384000,qpcOrigin+n*100000);
    }
    ready=ready && invalidated.render(output,256,&o) && invalidated.diagnostics().clockRatePath==4;
    invalidated.invalidateCaptureClock();
    const bool afterInvalidation=invalidated.render(output,256,&o);
    check("fixed timestamp invalidation cannot advertise fresh authority",ready && afterInvalidation
        && invalidated.diagnostics().clockRatePath!=4);
    aura::CaptureClockBridge dirty;
    ready=dirty.prepare(176400,44100,8192,16384,true,false,false,false,true)
        && dirty.push(input,8192) && dirty.push(input,8192);
    for(uint64_t n=0;n<=1650;++n)
    {
        dirty.observeCaptureClock(captureOrigin+n*1764,qpcOrigin+n*100000);
        dirty.observeRenderClock(renderOrigin+n*3840,384000,qpcOrigin+n*100000);
    }
    ready=ready && dirty.render(output,256,&o) && dirty.diagnostics().clockRatePath==4;
    const bool publishedDirty=dirty.pushCapturePacket(input,1764,false);
    const bool renderedDirty=dirty.render(output,256,&o);
    check("dirty raw packet revokes fresh and retained authority before converted publication",ready && publishedDirty
        && renderedDirty && dirty.diagnostics().clockRatePath!=4 && dirty.diagnostics().clockRatePath!=6);
    std::cout<<"METADATA precise192kto48k firstRaw="<<m48.firstOutputRequiredRawFrames
        <<" readyRaw="<<m48.readyPrefixRawFrames<<" reserveRaw="<<m48.rawPacketReserveFrames
        <<" requiredRaw="<<m48.requiredRawTargetFrames<<" normalizedTarget="<<m48.normalizedTargetFrames
        <<" rawCapacity="<<m48.rawCapacityFrames<<" rawSecondaryLookahead="<<m48.rawFilterLookaheadFrames<<'\n';
    std::cout<<count<<" checks, "<<failed<<" failed\n";
    return failed?1:0;
}
