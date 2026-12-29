#include "AsioRenderedPcmCapture.h"
#include "transport/WasapiBackend.h"
#include "transport/WorkerProcess.h"
#include <objbase.h>
#include <filesystem>
#include <iostream>
#include <sstream>

namespace
{
DWORD saveNew(const std::filesystem::path& path,const std::string& text)
{
    HANDLE file=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (file==INVALID_HANDLE_VALUE) return GetLastError();
    DWORD written=0,error=ERROR_SUCCESS;
    if (!WriteFile(file,text.data(),DWORD(text.size()),&written,nullptr)) error=GetLastError();
    else if (written!=text.size()) error=ERROR_WRITE_FAULT;
    else if (!FlushFileBuffers(file)) error=GetLastError();
    CloseHandle(file); return error;
}
uint64_t creation(HANDLE process)
{
    FILETIME born{},end{},kernel{},user{};
    return GetProcessTimes(process,&born,&end,&kernel,&user)
        ? (uint64_t(born.dwHighDateTime)<<32)|born.dwLowDateTime : 0;
}
}

// Explicit real-output diagnostic. Never registered in CTest or a normal build.
// No default-device writes, player, driver installation or UI automation.
int wmain(int argc, wchar_t** argv)
{
    using aura::WasapiBackend;
    using aura::transport::WorkerProcess;
    if (argc != 6 || std::wstring(argv[1]) != L"--arm-rendered-48k-512-input45-output01-32s")
    {
        std::cerr << "Requires explicit arm token, registered driver CLSID, absolute worker exe, absolute scene, new absolute evidence directory. Plays actual DSP output.\n";
        return 2;
    }
    try
    {
        const std::filesystem::path executable(argv[3]), scene(argv[4]), directory(argv[5]);
        if (!executable.is_absolute() || !scene.is_absolute() || !directory.is_absolute()
            || !std::filesystem::is_regular_file(executable) || !std::filesystem::is_regular_file(scene)
            || !std::filesystem::create_directory(directory)) return 2;
        struct Apartment
        {
            HRESULT hr = CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
            ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
        } apartment;
        if (FAILED(apartment.hr)) return 3;
        aura::test::AsioRenderedPcmCapture capture(48000,512,32,18,18);
        if (!capture.available()) throw std::runtime_error(capture.issue());
        WorkerProcess worker;
        if (!worker.launch(executable.wstring(),scene.wstring(),WorkerProcess::Kind::graph,10000,
            (directory/L"stopped-session.aura").wstring(),48000)) return 3;
        const auto waitingAt=GetTickCount64();
        while (worker.poll().phase==WorkerProcess::Phase::starting && GetTickCount64()-waitingAt<11000) Sleep(10);
        if (worker.snapshot().phase!=WorkerProcess::Phase::ready || !worker.channel()) return 3;
        WasapiBackend backend;
        if (!capture.bind()) return 3;
        // The guard stops/joins the callback owner before unbinding on every exit.
        struct Quiesce
        {
            WasapiBackend& backend; aura::test::AsioRenderedPcmCapture& capture;
            ~Quiesce() { backend.stop(); capture.unbind(); }
        } quiesce{backend,capture};
        WasapiBackend::Config config;
        config.outputBackend=WasapiBackend::OutputBackend::asio;
        config.asioDriverId=argv[2]; config.asioCaptureInput=true;
        config.asioInputLeftChannel=4; config.asioInputRightChannel=5;
        config.asioLeftChannel=0; config.asioRightChannel=1;
        config.outputRate=48000; config.outputPeriodFrames=512;
        config.workerQuanta=12; config.targetInputFrames=0; config.integerDither=false;
        const bool armed=backend.start(config,*worker.channel(),worker.inputReadyEvent());
        const auto startedAt=GetTickCount64();
        bool peakGate=false, workerLost=false, timedOut=false;
        bool readyPublished=false;
        DWORD readyError=ERROR_SUCCESS;
        if (armed)
        {
            for (;;)
            {
                const auto d=backend.diagnostics();
                workerLost=worker.poll().phase!=WorkerProcess::Phase::ready;
                peakGate=(d.renderPeakObserved && d.renderPeakValid && d.renderSamplePeak>.001f)
                    || d.captureSignalEnergy>1.27771;
                timedOut=GetTickCount64()-startedAt>=32000;
                if (peakGate || workerLost || timedOut || FAILED(d.captureError) || FAILED(d.renderError)) break;
                if (!readyPublished && !workerLost && d.captureStarted && d.renderStarted && capture.nativeGeometryObserved())
                {
                    const auto prepared=worker.snapshot();
                    if (!capture.nativeGeometryMatches() || prepared.sampleRate!=48000 || prepared.latencyFrames!=4354
                        || d.inputRate!=48000 || d.outputClientRate!=48000 || d.actualPeriodFrames!=512
                        || FAILED(d.captureError) || FAILED(d.renderError))
                    { readyError=ERROR_INVALID_DATA; break; }
                    HANDLE child=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,prepared.processId);
                    bool member=false;
                    const auto childCreated=child ? creation(child) : 0;
                    const auto ownerCreated=creation(GetCurrentProcess());
                    const bool owned=child && childCreated && ownerCreated
                        && worker.queryJobMembership(child,member)==ERROR_SUCCESS && member
                        && WaitForSingleObject(child,0)==WAIT_TIMEOUT;
                    if (child) CloseHandle(child);
                    if (!owned) { readyError=ERROR_INVALID_OWNER; break; }
                    const auto readyAt=GetTickCount64();
                    std::ostringstream ready;
                    ready<<"{\"probePid\":"<<GetCurrentProcessId()<<",\"probeCreated\":\""<<ownerCreated
                        <<"\",\"workerPid\":"<<prepared.processId<<",\"workerCreated\":\""<<childCreated
                        <<"\",\"workerJobMember\":true,\"sampleRate\":48000,\"frames\":512,\"nativeInputType\":18,\"nativeOutputType\":18"
                        <<",\"preparedLatencyFrames\":"<<prepared.latencyFrames<<",\"startedTick\":"<<startedAt<<",\"readyTick\":"<<readyAt
                        <<",\"remainingMonitorMs\":"<<(readyAt-startedAt<32000 ? 32000-(readyAt-startedAt) : 0)<<"}\n";
                    readyError=saveNew(directory/L"ready.json",ready.str());
                    if (readyError) break;
                    readyPublished=true;
                }
                Sleep(10); // Control owner only. Backend owns its STA/native pump.
            }
            backend.requestDrain();
            const auto drainAt=GetTickCount64();
            while (!backend.diagnostics().faultDrainCompleted && GetTickCount64()-drainAt<2000) Sleep(10);
        }
        backend.stop(); capture.unbind();
        const auto final=backend.diagnostics();
        const bool stopped=worker.stop(10000);
        const auto terminal=worker.snapshot();
        const auto exported=capture.exportFiles(directory);
        const bool completedHealthyAttempt=armed && readyPublished && !readyError && timedOut && !peakGate && !workerLost
            && !FAILED(final.captureError) && !FAILED(final.renderError) && final.captureStarted && final.renderStarted
            && final.asioAcceptedInputFrames>=31ull*48000 && final.submittedDspFrames>0 && final.renderSignalEnergy>0
            && !capture.overflowed() && !capture.pairingFailed() && !capture.geometryFailed()
            && !capture.pointersFailed() && !capture.timingFailed() && final.faultDrainCompleted
            && capture.observedBlocks()>0 && capture.finishedBlocks()==capture.observedBlocks()
            && capture.submittedBlocks()==capture.observedBlocks() && capture.failedSubmissions()==0
            && stopped && terminal.cleanupComplete && terminal.retainedProcessesExited && terminal.jobSnapshotsComplete
            && !terminal.forced && terminal.exitCodeValid && terminal.exitCode==0;
        std::ostringstream report;
        report << std::boolalpha << "{\"armed\":" << armed << ",\"timeLimitReached\":" << timedOut
            << ",\"readyPublished\":" << readyPublished << ",\"readyError\":" << readyError
            << ",\"completedHealthyAttempt\":" << completedHealthyAttempt << ",\"peakGate\":" << peakGate << ",\"workerLost\":" << workerLost
            << ",\"drainCompleted\":" << final.faultDrainCompleted
            << ",\"observedBlocks\":" << capture.observedBlocks() << ",\"submittedBlocks\":" << capture.submittedBlocks()
            << ",\"failedSubmissions\":" << capture.failedSubmissions() << ",\"captureError\":" << final.captureError << ",\"renderError\":" << final.renderError
            << ",\"captureEnergy\":" << final.captureSignalEnergy << ",\"renderEnergy\":" << final.renderSignalEnergy
            << ",\"acceptedInputFrames\":" << final.asioAcceptedInputFrames << ",\"submittedDspFrames\":" << final.submittedDspFrames
            << ",\"workerStopped\":" << stopped << ",\"cleanupComplete\":" << terminal.cleanupComplete
            << ",\"forced\":" << terminal.forced << ",\"exitValid\":" << terminal.exitCodeValid << ",\"exit\":" << terminal.exitCode
            << ",\"exportError\":" << exported << ",\"claimLimit\":\"Rendered-route evidence only; inspect completeness and native planes independently. No automatic anomaly clearance or physical-output proof.\"}\n";
        // Directory is fresh and owned; collector uses CREATE_NEW for its files.
        const auto result=directory/L"route-result.json";
        HANDLE file=CreateFileW(result.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (file==INVALID_HANDLE_VALUE) return 3;
        const auto text=report.str(); DWORD written=0;
        const bool saved=WriteFile(file,text.data(),DWORD(text.size()),&written,nullptr) && written==text.size() && FlushFileBuffers(file);
        CloseHandle(file); std::cout<<text;
        return saved && !exported && completedHealthyAttempt ? 0 : 1;
    }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 3; }
}
