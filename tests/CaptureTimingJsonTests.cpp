#include "transport/CaptureTimingJson.h"
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
using namespace aura::transport;
int main()
{
    CaptureTimingTail::Record record;
    record.stage=CaptureTimingTail::Stage::sourceFeed;
    record.begin=record.end=std::numeric_limits<int64_t>::max();
    record.deviceFrame=record.deviceQpc100ns=std::numeric_limits<uint64_t>::max();
    record.frames=record.flags=std::numeric_limits<uint32_t>::max();
    record.result=std::numeric_limits<int32_t>::min();
    auto& s=record.sourceCalls;
    s.capacity=s.paddingFrames=s.requestedFrames=s.submittedFrames=std::numeric_limits<uint32_t>::max();
    s.paddingKnown=true;
    s.padding=s.getBuffer=s.releaseBuffer={std::numeric_limits<int64_t>::max(),std::numeric_limits<int64_t>::max(),std::numeric_limits<int64_t>::max(),true};
    std::ostringstream source;writeCaptureTimingRecord(source,record);
    const auto worstSource=source.str();
    record.stage=CaptureTimingTail::Stage::wait;record.serviceTimerArmed=true;
    record.waitCalls.arm=record.waitCalls.nativeWait=s.padding;
    record.waitCalls.timeoutMs=record.waitCalls.armError=std::numeric_limits<uint32_t>::max();
    std::ostringstream wait;writeCaptureTimingRecord(wait,record);
    const auto worstWait=wait.str();
    CaptureTimingTail::Record plain;plain.stage=CaptureTimingTail::Stage::getBuffer;
    std::ostringstream old;writeCaptureTimingRecord(old,plain);
    const bool legacy=old.str()=="{\"stage\":\"getBuffer\",\"beginQpc\":\"0\",\"endQpc\":\"0\",\"deviceFrame\":\"0\",\"deviceQpc100ns\":\"0\",\"frames\":0,\"flags\":0,\"result\":0}";
    plain.stage=CaptureTimingTail::Stage::sourceFeed;
    plain.sourceCalls.padding={10,20,0,true};plain.sourceCalls.paddingFrames=9999;plain.sourceCalls.paddingKnown=false;
    std::ostringstream invalidPadding;writeCaptureTimingRecord(invalidPadding,plain);
    const bool retainedRejected=invalidPadding.str().find("\"paddingFrames\":9999")!=std::string::npos
        && invalidPadding.str().find("\"getBuffer\":{\"called\":false}")!=std::string::npos;
    CaptureTimingTail tail;tail.enabled=true;tail.append(record);tail.markRecovery(1,1,0,256,1,true,true);
    record.waitCalls.nativeWait.begin=123;tail.append(record);
    const bool copied=tail.firstRecovery.records[0].waitCalls.nativeWait.begin==std::numeric_limits<int64_t>::max()
        && tail.firstRecovery.records[1].waitCalls.nativeWait.begin==123;
    const bool bounded=worstSource.size()<1024 && worstWait.size()<1024
        && 64*1024+2*CaptureTimingTail::capacity*1024<=deadlineDiagnosticJsonLimit
        && 24*1024+CaptureTimingTail::SourceStarvationWindow::capacity*1024<=sourceDiagnosticJsonLimit;
    const bool passed=legacy && retainedRejected && copied && bounded;
    std::cout<<"{\"passed\":"<<(passed?"true":"false")<<",\"legacyExact\":"<<(legacy?"true":"false")
        <<",\"rejectedPaddingRetained\":"<<(retainedRejected?"true":"false")<<",\"firstRecoveryCopiesExact\":"<<(copied?"true":"false")
        <<",\"worstSourceBytes\":"<<worstSource.size()<<",\"worstWaitBytes\":"<<worstWait.size()
        <<",\"source\":"<<worstSource<<",\"wait\":"<<worstWait<<",\"absent\":"<<invalidPadding.str()<<"}\n";
    return passed?0:1;
}
