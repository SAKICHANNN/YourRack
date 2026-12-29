// Explicit, bounded source-submission probe. Never selects a default endpoint.
#define NOMINMAX
#include <windows.h>
#include "WasapiFormat.h"
#include "AudioThreadPriority.h"
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numbers>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using Microsoft::WRL::ComPtr;
constexpr unsigned defaultFrequencyHz = 997;
constexpr double peakDbfs = -36.0;
constexpr unsigned isolationRightHz = 1901;
constexpr double isolationPeakDbfs = -73.0;
constexpr double fadeSeconds = 0.02;
constexpr DWORD waitLimitMs = 500;

// Fixed quiet low-bit pattern, independent for each channel. Integer arithmetic
// is modulo32; /2^23 is exactly representable in float32. No resampler/decoder.
constexpr int32_t precisionCode(uint64_t frame, uint32_t channel) noexcept
{
    uint32_t value = static_cast<uint32_t>(frame * 2 + channel) + 0x9e3779b9u;
    value = (value ^ (value >> 16)) * 0x85ebca6bu;
    value = (value ^ (value >> 13)) * 0xc2b2ae35u;
    value ^= value >> 16;
    return static_cast<int32_t>(value & 16383u) - 8192;
}

struct Report
{
    struct Submission { uint64_t offset, frames, begin, end; HRESULT result; };
    struct Service {
        uint64_t offset = 0, waitIndex = 0, getBegin = 0, getEnd = 0, releaseBegin = 0, releaseEnd = 0;
        HRESULT getResult = E_PENDING, releaseResult = E_PENDING;
        bool waited = false, getCalled = false, releaseCalled = false;
    };
    struct Wait { uint64_t submittedBefore, begin, end; DWORD result; bool draining; };
    std::wstring endpointId, resolvedEndpointId;
    unsigned seconds = 0;
    unsigned frequencyHz = defaultFrequencyHz;
    bool timingMarkers = false, precisionPattern = false, exclusivePcm24 = false, fileEvent512 = false;
    bool silence = false, delayedSine = false, stereoIsolation = false;
    enum class IsolationChannel { both, left, right } isolationChannel = IsolationChannel::both;
    std::wstring pcmFile;
    std::vector<BYTE> actualSubmittedPcm;
    uint64_t fileVerifiedBytes = 0;
    aura::transport::AudioThreadPriority::Result priority;
    REFERENCE_TIME exclusivePeriod100ns = 0;
    std::wstring streamProcessing = L"legacy";
    bool clientPropertiesApplied = false;
    aura::PcmCodec::Format format{};
    bool formatKnown = false, started = false, drained = false, stopCalled = false;
    HRESULT hr = S_OK, stopHr = S_OK;
    const char* operation = "not_started";
    UINT32 bufferFrames = 0, finalPaddingFrames = 0;
    uint64_t requestedFrames = 0, submittedFrames = 0, submittedNonzeroFrames = 0;
    uint64_t encodedNonzeroFrames = 0, packets = 0, emptyPaddingObservations = 0, waits = 0;
    uint64_t precisionVerifiedSamples = 0, precisionBitMismatches = 0;
    ULONGLONG elapsedMs = 0;
    double submittedPeak = 0, submittedSquaredSum = 0;
    bool submissionTiming = false, timingClockValid = true, timingOverflow = false;
    uint64_t timingFrequency = 0;
    std::vector<Submission> submissions;
    std::vector<Service> services;
    std::vector<Wait> serviceWaits;
};
struct Failure {};

void check(Report& r, HRESULT hr, const char* operation)
{
    r.hr = hr;
    r.operation = operation;
    if (FAILED(hr)) throw Failure{};
}
struct Apartment
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
struct Event
{
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Event() { if (handle) CloseHandle(handle); }
};
struct ReportFile
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~ReportFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
struct MixFormat
{
    WAVEFORMATEX* wave = nullptr;
    ~MixFormat() { CoTaskMemFree(wave); }
};
struct DeviceId
{
    LPWSTR value = nullptr;
    ~DeviceId() { CoTaskMemFree(value); }
};
struct StopOnExit
{
    IAudioClient* client;
    Report& report;
    bool running = false;
    HRESULT stop() noexcept
    {
        running = false;
        report.stopCalled = true;
        report.stopHr = client->Stop();
        return report.stopHr;
    }
    ~StopOnExit()
    {
        if (running)
        {
            const HRESULT result = stop();
            if (FAILED(result) && SUCCEEDED(report.hr))
            {
                report.hr = result;
                report.operation = "Stop_on_failure";
            }
        }
    }
};

std::string utf8(const std::wstring& value)
{
    if (value.empty()) return {};
    const int count = static_cast<int>(value.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), count, nullptr, 0, nullptr, nullptr);
    if (!bytes) throw std::runtime_error("Invalid endpoint Unicode");
    std::string result(static_cast<size_t>(bytes), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), count, result.data(), bytes, nullptr, nullptr))
        throw std::runtime_error("Endpoint UTF-8 conversion failed");
    return result;
}
std::string quoted(const std::string& value)
{
    std::ostringstream out;
    out << '"';
    for (const unsigned char c : value)
    {
        if (c == '"' || c == '\\') out << '\\' << c;
        else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(c) << std::dec;
        else out << c;
    }
    return out.str() + '"';
}
std::string hexHr(HRESULT hr)
{
    std::ostringstream out;
    out << "0x" << std::hex << std::setw(8) << std::setfill('0') << static_cast<uint32_t>(hr);
    return out.str();
}
void writeSubmissionTiming(HANDLE file, const Report& r)
{
    // Host API brackets, not a playback-device clock or presentation timestamp.
    // Serialization is after Stop, including partial data after stream failure.
    std::ostringstream out;
    out << "{\n\"schema\":\"aura-host-calls-v1\",\"kind\":\"render-release\","
        << "\"processId\":" << GetCurrentProcessId() << ",\"endpointId\":" << quoted(utf8(r.resolvedEndpointId))
        << ",\"sampleRate\":" << (r.formatKnown ? r.format.sampleRate : 0) << ','
        << "\"qpcFrequency\":\"" << r.timingFrequency << "\",\"clockValid\":" << std::boolalpha << r.timingClockValid
        << ",\"overflow\":" << r.timingOverflow << ",\"streamSucceeded\":"
        << (SUCCEEDED(r.hr) && r.drained && r.stopCalled && SUCCEEDED(r.stopHr)) << ",\"calls\":[";
    bool first = true;
    for (const auto& call : r.submissions)
    {
        if (!first) out << ',';
        first = false;
        out << "\n{\"offsetFrames\":" << call.offset << ",\"frames\":" << call.frames
            << ",\"begin\":\"" << call.begin << "\",\"end\":\"" << call.end
            << "\",\"hresult\":" << static_cast<int32_t>(call.result) << '}';
    }
    out << ']';
    if (r.fileEvent512)
    {
        out << ",\"waitCalls\":["; first = true;
        for (const auto& wait : r.serviceWaits)
        {
            if (!first) out << ','; first = false;
            out << "\n{\"submittedBefore\":" << wait.submittedBefore << ",\"begin\":\"" << wait.begin
                << "\",\"end\":\"" << wait.end << "\",\"result\":" << wait.result << ",\"draining\":" << wait.draining << '}';
        }
        out << "],\"services\":["; first = true;
        for (const auto& service : r.services)
        {
            if (!first) out << ','; first = false;
            out << "\n{\"offsetFrames\":" << service.offset << ",\"frames\":512,\"waited\":" << service.waited
                << ",\"waitIndex\":" << service.waitIndex << ",\"getCalled\":" << service.getCalled
                << ",\"getBegin\":\"" << service.getBegin << "\",\"getEnd\":\"" << service.getEnd
                << "\",\"getHresult\":" << static_cast<int32_t>(service.getResult) << ",\"releaseCalled\":" << service.releaseCalled
                << ",\"releaseBegin\":\"" << service.releaseBegin << "\",\"releaseEnd\":\"" << service.releaseEnd
                << "\",\"releaseHresult\":" << static_cast<int32_t>(service.releaseResult) << '}';
        }
        out << ']';
    }
    out << "\n}\n";
    const auto bytes = out.str();
    DWORD written = 0;
    if (bytes.size() > (r.fileEvent512 ? 32u : 8u) * 1024u * 1024u || !WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
        || written != bytes.size() || !FlushFileBuffers(file)) throw std::runtime_error("Submission timing write failed");
}
void writeReport(std::ostream& out, const Report& r)
{
    std::ostringstream peakDb;
    if (r.silence || (r.fileEvent512 && r.submittedPeak == 0)) peakDb << "null";
    else peakDb << std::setprecision(12) << (r.fileEvent512 ? 20.0 * std::log10(r.submittedPeak)
        : r.precisionPattern ? -60.2059991328 : r.delayedSine ? -60.0 : r.stereoIsolation ? isolationPeakDbfs : peakDbfs);
    const bool success = SUCCEEDED(r.hr) && r.started && r.drained && r.stopCalled
        && r.submittedFrames == r.requestedFrames && (r.silence ? r.encodedNonzeroFrames == 0 : r.encodedNonzeroFrames > 0)
        && (!r.precisionPattern || (r.precisionBitMismatches == 0 && r.precisionVerifiedSamples == r.submittedFrames * 2));
    out << std::boolalpha << std::setprecision(12)
        << "{\n  \"schema\": \"aura-wasapi-signal-v1\","
        << "\n  \"evidence_scope\": \"source samples submitted to WASAPI only; no acoustic or downstream DSP verification\","
        << "\n  \"process_id\": " << GetCurrentProcessId() << ','
        << "\n  \"success\": " << success
        << ",\n  \"requested_endpoint_id\": " << quoted(utf8(r.endpointId))
        << ",\n  \"resolved_endpoint_id\": " << quoted(utf8(r.resolvedEndpointId))
        << ",\n  \"duration_seconds\": " << (r.fileEvent512 ? double(r.requestedFrames) / 48000.0 : r.seconds)
        << ",\n  \"frequency_hz\": " << (r.silence || r.precisionPattern || r.fileEvent512 ? 0 : r.frequencyHz)
        << ",\n  \"waveform\": " << quoted(r.stereoIsolation ? "stereo_isolation" : r.silence ? "silence" : r.delayedSine ? "delayed_sine" : r.fileEvent512 ? "native_pcm_file" : r.precisionPattern ? "precision_pattern_v1" : r.timingMarkers ? "pilot_and_three_chirps" : "sine")
        << (r.stereoIsolation ? ",\n  \"right_frequency_hz\": " + std::to_string(isolationRightHz) : "")
        << (r.stereoIsolation ? std::string(",\n  \"isolation_channel\": ") + quoted(
            r.isolationChannel == Report::IsolationChannel::left ? "left"
            : r.isolationChannel == Report::IsolationChannel::right ? "right" : "both") : "")
        << ",\n  \"lead_silence_frames\": " << (r.delayedSine ? r.format.sampleRate : 0)
        << ",\n  \"marker_start_seconds\": " << (r.timingMarkers ? "[0.8, 2.3, 3.8]" : "[]")
        << ",\n  \"marker_duration_seconds\": " << (r.timingMarkers ? 0.3 : 0.0)
        << ",\n  \"peak_dbfs\": " << peakDb.str()
        << ",\n  \"file_input_peak_limit_dbfs\": " << (r.fileEvent512 ? "-60.2059991328" : "null")
        << ",\n  \"fade_seconds\": " << (r.silence || r.precisionPattern || r.fileEvent512 ? 0.0 : fadeSeconds)
        << ",\n  \"precision_edge_silence_seconds\": " << (r.precisionPattern ? 0.1 : 0.0)
        << ",\n  \"share_mode\": " << quoted(r.exclusivePcm24 || r.fileEvent512 ? "exclusive" : "shared")
        << ",\n  \"event_driven\": " << !r.exclusivePcm24
        << ",\n  \"exclusive_period_100ns\": " << r.exclusivePeriod100ns
        << ",\n  \"wait_method\": " << quoted(r.exclusivePcm24 ? "padding_poll_5ms" : "event")
        << ",\n  \"stream_processing_request\": " << quoted(utf8(r.streamProcessing))
        << ",\n  \"client_properties_applied\": " << r.clientPropertiesApplied
        << ",\n  \"audio_category\": " << quoted(r.streamProcessing == L"legacy" ? "unspecified" : "Media")
        << ",\n  \"offload_requested\": false"
        << ",\n  \"format_known\": " << r.formatKnown
        << ",\n  \"sample_rate\": " << (r.formatKnown ? r.format.sampleRate : 0)
        << ",\n  \"channels\": " << (r.formatKnown ? r.format.channels : 0)
        << ",\n  \"container_bits\": " << (r.formatKnown ? r.format.containerBits : 0)
        << ",\n  \"valid_bits\": " << (r.formatKnown ? r.format.validBits : 0)
        << ",\n  \"sample_type\": " << quoted(r.formatKnown ? (r.format.type == aura::PcmCodec::Type::float32 ? "float32" : "signed_pcm") : "unknown")
        << ",\n  \"buffer_frames\": " << r.bufferFrames
        << ",\n  \"requested_frames\": " << r.requestedFrames
        << ",\n  \"submitted_frames\": " << r.submittedFrames
        << ",\n  \"submitted_nonzero_source_frames\": " << r.submittedNonzeroFrames
        << ",\n  \"submitted_encoded_nonzero_frames\": " << r.encodedNonzeroFrames
        << ",\n  \"precision_verified_samples\": " << r.precisionVerifiedSamples
        << ",\n  \"precision_bit_mismatches\": " << r.precisionBitMismatches
        << ",\n  \"submitted_source_peak\": " << r.submittedPeak
        << ",\n  \"submitted_source_stereo_energy\": " << r.submittedSquaredSum * 2.0
        << ",\n  \"submitted_source_rms\": " << (r.submittedFrames ? std::sqrt(r.submittedSquaredSum / static_cast<double>(r.submittedFrames)) : 0)
        << ",\n  \"submitted_packets\": " << r.packets
        << ",\n  \"submission_timing_requested\": " << r.submissionTiming
        << ",\n  \"submission_timing_clock_valid\": " << r.timingClockValid
        << ",\n  \"submission_timing_overflow\": " << r.timingOverflow
        << ",\n  \"submission_timing_calls\": " << r.submissions.size()
        << ",\n  \"empty_padding_observations_during_submission\": " << r.emptyPaddingObservations
        << ",\n  \"waits\": " << r.waits
        << ",\n  \"per_wait_limit_ms\": " << waitLimitMs
        << ",\n  \"stream_deadline_ms\": " << r.seconds * 1000 + 5000
        << ",\n  \"elapsed_ms\": " << r.elapsedMs
        << ",\n  \"started\": " << r.started
        << ",\n  \"engine_padding_drained\": " << (!r.fileEvent512 && r.drained)
        << ",\n  \"hardware_clock_drained\": " << (r.fileEvent512 && r.drained)
        << ",\n  \"pcm_file\": " << quoted(utf8(r.pcmFile))
        << ",\n  \"file_verified_bytes\": " << r.fileVerifiedBytes
        << ",\n  \"mmcss_registered\": " << r.priority.registered
        << ",\n  \"mmcss_reverted\": " << r.priority.reverted
        << ",\n  \"final_padding_frames\": " << r.finalPaddingFrames
        << ",\n  \"stop_called\": " << r.stopCalled
        << ",\n  \"stop_hresult\": " << quoted(hexHr(r.stopHr))
        << ",\n  \"hresult\": " << quoted(hexHr(r.hr))
        << ",\n  \"operation\": " << quoted(r.operation) << "\n}\n";
}

void runFileEventStream(Report& r)
{
    // Qualify and preload the immutable source before activating any endpoint.
    ReportFile input;
    input.handle = CreateFileW(r.pcmFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (input.handle == INVALID_HANDLE_VALUE) check(r, HRESULT_FROM_WIN32(GetLastError()), "open_pcm_file");
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(input.handle, &length)) check(r, HRESULT_FROM_WIN32(GetLastError()), "size_pcm_file");
    if (length.QuadPart <= 0 || length.QuadPart > 48000ll * 128 * 8 || length.QuadPart % (512 * 8))
        check(r, E_INVALIDARG, "pcm_file_requires_whole512_and_at_most128seconds");
    std::vector<BYTE> pcm(static_cast<size_t>(length.QuadPart));
    DWORD loaded = 0;
    if (!ReadFile(input.handle, pcm.data(), static_cast<DWORD>(pcm.size()), &loaded, nullptr) || loaded != pcm.size())
        check(r, E_FAIL, "read_complete_pcm_file");
    for (size_t offset = 0; offset < pcm.size(); offset += 4)
    {
        int32_t word = 0; std::memcpy(&word, pcm.data() + offset, 4);
        if ((uint32_t(word) & 255u) || word > 2097152 || word < -2097152)
            check(r, E_INVALIDARG, "pcm_file_requires_quiet_valid24_in32");
    }
    r.actualSubmittedPcm.resize(pcm.size());
    r.requestedFrames = pcm.size() / 8;
    r.seconds = static_cast<unsigned>((r.requestedFrames + 47999) / 48000);
    r.format = {48000, 2, 32, 24, 8, aura::PcmCodec::Type::signedInteger}; r.formatKnown = true;
    Apartment apartment; check(r, apartment.hr, "CoInitializeEx");
    ComPtr<IMMDeviceEnumerator> enumerator;
    check(r, CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "CoCreateInstance");
    ComPtr<IMMDevice> device; check(r, enumerator->GetDevice(r.endpointId.c_str(), &device), "GetDevice_explicit_id");
    DeviceId id; check(r, device->GetId(&id.value), "GetId");
    if (!id.value || r.endpointId != id.value) check(r, E_INVALIDARG, "endpoint_id_exact_match");
    r.resolvedEndpointId = id.value;
    DWORD state = 0; check(r, device->GetState(&state), "GetState");
    if (state != DEVICE_STATE_ACTIVE) check(r, AUDCLNT_E_DEVICE_INVALIDATED, "endpoint_not_active");
    ComPtr<IMMEndpoint> endpoint; check(r, device.As(&endpoint), "QueryInterface_IMMEndpoint");
    EDataFlow flow = eAll; check(r, endpoint->GetDataFlow(&flow), "GetDataFlow");
    if (flow != eRender) check(r, E_INVALIDARG, "endpoint_not_render");
    ComPtr<IAudioClient2> client;
    check(r, device->Activate(__uuidof(IAudioClient2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf())), "Activate_IAudioClient2");
    AudioClientProperties properties{}; properties.cbSize = sizeof(properties); properties.eCategory = AudioCategory_Media;
    check(r, client->SetClientProperties(&properties), "SetClientProperties_standard_media"); r.clientPropertiesApplied = true;
    auto wave = aura::encodeWaveFormat(r.format);
    const auto support = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wave.Format, nullptr);
    check(r, support == S_OK ? S_OK : FAILED(support) ? support : AUDCLNT_E_UNSUPPORTED_FORMAT, "IsFormatSupported_exact_file_event");
    r.exclusivePeriod100ns = 106667;
    check(r, client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        r.exclusivePeriod100ns, r.exclusivePeriod100ns, &wave.Format, nullptr), "Initialize_exact_event512");
    Event event; if (!event.handle) check(r, HRESULT_FROM_WIN32(GetLastError()), "CreateEventW");
    check(r, client->SetEventHandle(event.handle), "SetEventHandle"); check(r, client->GetBufferSize(&r.bufferFrames), "GetBufferSize");
    if (r.bufferFrames != 512) check(r, AUDCLNT_E_BUFFER_SIZE_ERROR, "actual_event_buffer_must_be512");
    ComPtr<IAudioRenderClient> render; check(r, client->GetService(IID_PPV_ARGS(&render)), "GetService_IAudioRenderClient");
    ComPtr<IAudioClock> clock; check(r, client->GetService(IID_PPV_ARGS(&clock)), "GetService_IAudioClock");
    UINT64 clockFrequency = 0; check(r, clock->GetFrequency(&clockFrequency), "GetFrequency");
    if (!clockFrequency) check(r, E_FAIL, "zero_device_frequency");
    LARGE_INTEGER qpc{}; if (!QueryPerformanceFrequency(&qpc) || qpc.QuadPart <= 0) check(r, E_FAIL, "submission_QPC_frequency");
    r.timingFrequency = static_cast<uint64_t>(qpc.QuadPart); r.submissions.reserve(static_cast<size_t>(r.requestedFrames / 512));
    r.services.reserve(static_cast<size_t>(r.requestedFrames / 512));
    r.serviceWaits.reserve(static_cast<size_t>(r.requestedFrames / 512) + 4096);
    aura::transport::AudioThreadPriority priority(&r.priority);
    if (!priority.registered()) check(r, HRESULT_FROM_WIN32(priority.registrationError()), "register_MMCSS");
    StopOnExit stop{client.Get(), r};
    const auto submit = [&](bool waited = false, uint64_t waitIndex = 0)
    {
        Report::Service* service = nullptr;
        if (r.services.size() < r.services.capacity())
        {
            r.services.emplace_back(); service = &r.services.back();
            service->offset = r.submittedFrames; service->waited = waited; service->waitIndex = waitIndex; service->getCalled = true;
        }
        else r.timingOverflow = true;
        LARGE_INTEGER getBegin{}, getEnd{};
        const bool getBeginValid = QueryPerformanceCounter(&getBegin) != FALSE;
        BYTE* data = nullptr; const auto getResult = render->GetBuffer(512, &data);
        const bool getEndValid = QueryPerformanceCounter(&getEnd) != FALSE;
        r.timingClockValid = r.timingClockValid && getBeginValid && getEndValid;
        if (service) { service->getBegin = static_cast<uint64_t>(getBegin.QuadPart); service->getEnd = static_cast<uint64_t>(getEnd.QuadPart); service->getResult = getResult; }
        check(r, getResult, "GetBuffer512");
        const size_t offset = static_cast<size_t>(r.submittedFrames * 8);
        std::memcpy(data, pcm.data() + offset, 4096);
        std::memcpy(r.actualSubmittedPcm.data() + offset, data, 4096);
        const bool exact = std::memcmp(r.actualSubmittedPcm.data() + offset, pcm.data() + offset, 4096) == 0;
        LARGE_INTEGER begin{}, end{}; const bool beginValid = QueryPerformanceCounter(&begin) != FALSE;
        if (service) service->releaseCalled = true;
        const auto hr = render->ReleaseBuffer(512, 0); const bool endValid = QueryPerformanceCounter(&end) != FALSE;
        if (service) { service->releaseBegin = static_cast<uint64_t>(begin.QuadPart); service->releaseEnd = static_cast<uint64_t>(end.QuadPart); service->releaseResult = hr; }
        r.timingClockValid = r.timingClockValid && beginValid && endValid;
        r.submissions.push_back({r.submittedFrames, 512, static_cast<uint64_t>(begin.QuadPart), static_cast<uint64_t>(end.QuadPart), hr});
        check(r, hr, "ReleaseBuffer512"); r.submittedFrames += 512; ++r.packets;
        if (!exact) check(r, E_FAIL, "file_submission_bytes_changed");
        r.fileVerifiedBytes += 4096;
        for (size_t frame = 0; frame < 512; ++frame)
        {
            double energy = 0; bool nonzero = false;
            for (size_t channel = 0; channel < 2; ++channel)
            {
                int32_t word = 0; std::memcpy(&word, r.actualSubmittedPcm.data() + offset + frame * 8 + channel * 4, 4);
                const double value = double(word) / 2147483648.0; nonzero = nonzero || word != 0;
                energy += value * value; r.submittedPeak = std::max(r.submittedPeak, std::abs(value));
            }
            r.submittedSquaredSum += energy * 0.5;
            if (nonzero) { ++r.submittedNonzeroFrames; ++r.encodedNonzeroFrames; }
        }
    };
    submit(); check(r, client->Start(), "Start"); stop.running = true; r.started = true;
    const auto deadline = GetTickCount64() + uint64_t(r.seconds) * 1000 + 5000;
    while (GetTickCount64() < deadline)
    {
        LARGE_INTEGER waitBegin{}, wake{}; const bool waitBeginValid = QueryPerformanceCounter(&waitBegin) != FALSE;
        ++r.waits; const auto wait = WaitForSingleObject(event.handle, waitLimitMs);
        const auto waitError = wait == WAIT_FAILED ? GetLastError() : 0;
        const bool wakeValid = QueryPerformanceCounter(&wake) != FALSE;
        r.timingClockValid = r.timingClockValid && waitBeginValid && wakeValid;
        const auto waitIndex = r.serviceWaits.size();
        if (r.serviceWaits.size() < r.serviceWaits.capacity())
            r.serviceWaits.push_back({r.submittedFrames, static_cast<uint64_t>(waitBegin.QuadPart), static_cast<uint64_t>(wake.QuadPart), wait, r.submittedFrames >= r.requestedFrames});
        else r.timingOverflow = true;
        if (wait != WAIT_OBJECT_0) check(r, wait == WAIT_FAILED ? HRESULT_FROM_WIN32(waitError) : HRESULT_FROM_WIN32(ERROR_TIMEOUT), "event_wait");
        if (r.submittedFrames < r.requestedFrames) { submit(true, waitIndex); continue; }
        UINT64 position = 0; const auto hr = clock->GetPosition(&position, nullptr); check(r, hr, "drain_GetPosition");
        if (hr == S_OK && static_cast<long double>(position) * 48000 >= static_cast<long double>(r.submittedFrames) * clockFrequency)
        { r.drained = true; break; }
    }
    if (!r.drained) check(r, HRESULT_FROM_WIN32(ERROR_TIMEOUT), "file_stream_deadline");
    check(r, stop.stop(), "Stop");
    if (r.timingOverflow) check(r, E_FAIL, "submission_timing_overflow");
    if (!r.timingClockValid) check(r, E_FAIL, "submission_QPC_incomplete");
    check(r, S_OK, "file_event_submission_complete");
}

void runStream(Report& r)
{
    Apartment apartment;
    check(r, apartment.hr, "CoInitializeEx");
    ComPtr<IMMDeviceEnumerator> enumerator;
    check(r, CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "CoCreateInstance");
    ComPtr<IMMDevice> device;
    check(r, enumerator->GetDevice(r.endpointId.c_str(), &device), "GetDevice_explicit_id");
    DeviceId id;
    check(r, device->GetId(&id.value), "GetId");
    if (!id.value) check(r, E_POINTER, "GetId_null");
    r.resolvedEndpointId = id.value;
    if (r.resolvedEndpointId != r.endpointId) check(r, E_INVALIDARG, "endpoint_id_exact_match");
    DWORD state = 0;
    check(r, device->GetState(&state), "GetState");
    if (state != DEVICE_STATE_ACTIVE) check(r, AUDCLNT_E_DEVICE_INVALIDATED, "endpoint_not_active");
    ComPtr<IMMEndpoint> endpoint;
    check(r, device.As(&endpoint), "QueryInterface_IMMEndpoint");
    EDataFlow flow = eAll;
    check(r, endpoint->GetDataFlow(&flow), "GetDataFlow");
    if (flow != eRender) check(r, E_INVALIDARG, "endpoint_not_render");
    ComPtr<IAudioClient> client;
    check(r, device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(client.GetAddressOf())), "Activate_IAudioClient");
    if (r.streamProcessing != L"legacy")
    {
        ComPtr<IAudioClient2> extended;
        check(r, client.As(&extended), "QueryInterface_IAudioClient2");
        AudioClientProperties properties{};
        properties.cbSize = sizeof(properties);
        properties.bIsOffload = FALSE;
        properties.eCategory = AudioCategory_Media;
        properties.Options = r.streamProcessing == L"raw" ? AUDCLNT_STREAMOPTIONS_RAW : AUDCLNT_STREAMOPTIONS_NONE;
        check(r, extended->SetClientProperties(&properties), "SetClientProperties_explicit_processing");
        r.clientPropertiesApplied = true;
    }
    MixFormat mix;
    WAVEFORMATEXTENSIBLE exclusiveWave{};
    if (r.exclusivePcm24)
    {
        r.format = {48000, 2, 24, 24, 6, aura::PcmCodec::Type::signedInteger};
        exclusiveWave = aura::encodeWaveFormat(r.format);
        const HRESULT support = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &exclusiveWave.Format, nullptr);
        check(r, support == S_OK ? S_OK : FAILED(support) ? support : AUDCLNT_E_UNSUPPORTED_FORMAT,
            "IsFormatSupported_exact_exclusive_pcm24");
    }
    else
    {
        check(r, client->GetMixFormat(&mix.wave), "GetMixFormat");
        if (!aura::decodeWaveFormat(mix.wave, r.format)) check(r, AUDCLNT_E_UNSUPPORTED_FORMAT, "validate_stereo_mix_format");
    }
    r.formatKnown = true;
    if (r.precisionPattern && (r.format.sampleRate != 48000
        || (!r.exclusivePcm24 && r.format.type != aura::PcmCodec::Type::float32)))
        check(r, AUDCLNT_E_UNSUPPORTED_FORMAT, "precision_requires_float32_48000_mix");
    if (r.stereoIsolation && (r.format.sampleRate != 48000 || r.format.type != aura::PcmCodec::Type::float32))
        check(r, AUDCLNT_E_UNSUPPORTED_FORMAT, "isolation_requires_float32_48000_mix");
    r.requestedFrames = uint64_t(r.format.sampleRate) * r.seconds;
    if (uint64_t(r.frequencyHz) * 2 >= r.format.sampleRate)
        check(r, E_INVALIDARG, "frequency_not_below_mix_nyquist");
    if (r.timingMarkers && r.format.sampleRate <= 16000)
        check(r, E_INVALIDARG, "marker_not_below_mix_nyquist");
    if (r.exclusivePcm24)
    {
        check(r, client->GetDevicePeriod(&r.exclusivePeriod100ns, nullptr), "GetDevicePeriod");
        if (r.exclusivePeriod100ns <= 0 || r.exclusivePeriod100ns > 1000000)
            check(r, E_INVALIDARG, "exclusive_period_outside_bound");
        // Push-mode exclusive rendering supports padding queries and partial
        // packets. Request ten default periods for scheduler slack; no fallback.
        check(r, client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0,
            r.exclusivePeriod100ns * 10, r.exclusivePeriod100ns, &exclusiveWave.Format, nullptr),
            "Initialize_exclusive_pcm24_push");
    }
    else
    {
        // Shared/event mode requires hnsPeriodicity=0. No format conversion fallback.
        check(r, client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            0, 0, mix.wave, nullptr), "Initialize_shared_event");
    }
    Event event;
    if (!event.handle) check(r, HRESULT_FROM_WIN32(GetLastError()), "CreateEventW");
    if (!r.exclusivePcm24) check(r, client->SetEventHandle(event.handle), "SetEventHandle");
    check(r, client->GetBufferSize(&r.bufferFrames), "GetBufferSize");
    if (!r.bufferFrames || r.bufferFrames > r.format.sampleRate)
        check(r, E_INVALIDARG, "buffer_size_outside_one_second_bound");
    aura::PcmCodec codec;
    if (!r.exclusivePcm24 && !codec.prepare(r.format, aura::PcmCodec::Dither::off, 1, r.bufferFrames))
        check(r, E_INVALIDARG, "PcmCodec_prepare");
    std::vector<float> left(r.bufferFrames), right(r.bufferFrames);
    ComPtr<IAudioRenderClient> render;
    check(r, client->GetService(IID_PPV_ARGS(&render)), "GetService_IAudioRenderClient");
    StopOnExit stop{client.Get(), r};
    if (r.submissionTiming)
    {
        LARGE_INTEGER frequency{};
        check(r, QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0 ? S_OK : E_FAIL, "submission_QPC_frequency");
        r.timingFrequency = static_cast<uint64_t>(frequency.QuadPart);
        // Prefill plus at most 20000 bounded loop iterations; no streaming allocation.
        r.submissions.reserve(20001);
    }
    const double amplitude = std::pow(10.0, (r.stereoIsolation ? isolationPeakDbfs : peakDbfs) / 20.0);
    const auto fadeFrames = static_cast<uint64_t>(fadeSeconds * r.format.sampleRate);
    auto submit = [&](UINT32 count)
    {
        uint64_t nonzero = 0, encodedNonzero = 0;
        double peak = 0, squared = 0;
        for (UINT32 n = 0; n < count; ++n)
        {
            const uint64_t frame = r.submittedFrames + n;
            const auto lead = r.delayedSine ? uint64_t(r.format.sampleRate) : 0;
            const auto toneFrame = frame >= lead ? frame - lead : 0;
            const double envelope = std::min({1.0, static_cast<double>(toneFrame) / static_cast<double>(fadeFrames),
                static_cast<double>(r.requestedFrames - 1 - frame) / static_cast<double>(fadeFrames)});
            double value = envelope * std::sin(2.0 * std::numbers::pi * r.frequencyHz
                * static_cast<double>(toneFrame) / r.format.sampleRate);
            if (r.timingMarkers)
            {
                const double time = static_cast<double>(frame) / r.format.sampleRate;
                value = 0;
                // A quiet pilot finishes the output startup fade before the markers.
                if (time < 0.15)
                {
                    const double pilotEnvelope = std::clamp(std::min(time, 0.15 - time) / fadeSeconds, 0.0, 1.0);
                    value = pilotEnvelope * std::sin(2.0 * std::numbers::pi * 997.0 * time);
                }
                for (const double start : {0.8, 2.3, 3.8})
                {
                    const double local = time - start;
                    if (local >= 0 && local < 0.3)
                    {
                        const double window = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * local / 0.3);
                        const double phase = 2.0 * std::numbers::pi * (400.0 * local + 0.5 * (7600.0 / 0.3) * local * local);
                        value = window * std::sin(phase);
                    }
                }
            }
            const float sample = r.silence ? 0.f : static_cast<float>((r.delayedSine ? 0.001 : amplitude) * value);
            left[n] = right[n] = sample;
            if (r.stereoIsolation)
            {
                if (r.isolationChannel == Report::IsolationChannel::right) left[n] = 0.f;
                right[n] = r.isolationChannel == Report::IsolationChannel::left ? 0.f
                    : static_cast<float>(amplitude * envelope * std::sin(2.0 * std::numbers::pi
                        * isolationRightHz * static_cast<double>(frame) / r.format.sampleRate));
            }
            if (r.precisionPattern)
            {
                const bool edge = frame < 4800 || frame >= r.requestedFrames - 4800;
                left[n] = edge ? 0.0f : static_cast<float>(precisionCode(frame, 0)) / 8388608.0f;
                right[n] = edge ? 0.0f : static_cast<float>(precisionCode(frame, 1)) / 8388608.0f;
            }
            if (left[n] != 0 || right[n] != 0) ++nonzero;
            peak = std::max({peak, std::abs(static_cast<double>(left[n])), std::abs(static_cast<double>(right[n]))});
            // Per-channel mean energy; legacy identical-channel waves unchanged.
            squared += (static_cast<double>(left[n]) * left[n] + static_cast<double>(right[n]) * right[n]) * 0.5;
        }
        BYTE* data = nullptr;
        check(r, render->GetBuffer(count, &data), "GetBuffer");
        // Always release an acquired packet, including conversion failure.
        if (r.exclusivePcm24)
        {
            // Direct integer bytes: no float stage, codec, clipping or dither
            // participates in this source's native payload.
            for (UINT32 n = 0; n < count; ++n)
                for (uint32_t channel = 0; channel < 2; ++channel)
                {
                    const uint64_t frame = r.submittedFrames + n;
                    const bool edge = frame < 4800 || frame >= r.requestedFrames - 4800;
                    const uint32_t code = static_cast<uint32_t>(edge ? 0 : precisionCode(frame, channel));
                    auto* sample = data + size_t(n) * 6 + channel * 3;
                    sample[0] = static_cast<BYTE>(code); sample[1] = static_cast<BYTE>(code >> 8);
                    sample[2] = static_cast<BYTE>(code >> 16);
                }
        }
        else if (!codec.encode(std::span<const float>(left.data(), count), std::span<const float>(right.data(), count),
            std::span<std::byte>(reinterpret_cast<std::byte*>(data), size_t(count) * r.format.blockAlign)))
        {
            const HRESULT releaseHr = render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
            check(r, FAILED(releaseHr) ? releaseHr : E_FAIL, "PcmCodec_encode_release_silence");
        }
        if (r.precisionPattern)
        {
            // Inspect the actual interleaved bytes before handing the packet to
            // WASAPI. Regenerate expected values independently of encode/decode.
            for (UINT32 n = 0; n < count; ++n)
                for (uint32_t channel = 0; channel < 2; ++channel)
                {
                    const uint64_t frame = r.submittedFrames + n;
                    const bool edge = frame < 4800 || frame >= r.requestedFrames - 4800;
                    const float expected = edge ? 0.0f : static_cast<float>(precisionCode(frame, channel)) / 8388608.0f;
                    uint32_t actual = 0;
                    uint32_t expectedBits = std::bit_cast<uint32_t>(expected);
                    if (r.exclusivePcm24)
                    {
                        const auto* bytes = data + size_t(n) * 6 + channel * 3;
                        actual = uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) | (uint32_t(bytes[2]) << 16);
                        expectedBits = static_cast<uint32_t>(edge ? 0 : precisionCode(frame, channel)) & 0xffffffu;
                    }
                    else std::memcpy(&actual, data + size_t(n) * r.format.blockAlign + channel * sizeof(float), sizeof(actual));
                    ++r.precisionVerifiedSamples;
                    if (actual != expectedBits) ++r.precisionBitMismatches;
                }
            if (r.precisionBitMismatches)
            {
                const HRESULT releaseHr = render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
                check(r, FAILED(releaseHr) ? releaseHr : E_FAIL, "precision_bytes_mismatch_release_silence");
            }
        }
        if (!r.exclusivePcm24 && !codec.decode(std::span<const std::byte>(reinterpret_cast<const std::byte*>(data), size_t(count) * r.format.blockAlign),
            std::span<float>(left.data(), count), std::span<float>(right.data(), count)))
        {
            const HRESULT releaseHr = render->ReleaseBuffer(count, AUDCLNT_BUFFERFLAGS_SILENT);
            check(r, FAILED(releaseHr) ? releaseHr : E_FAIL, "PcmCodec_verify_release_silence");
        }
        for (UINT32 n = 0; n < count; ++n)
        {
            if (r.exclusivePcm24)
            {
                const auto* bytes = data + size_t(n) * 6;
                if (bytes[0] || bytes[1] || bytes[2] || bytes[3] || bytes[4] || bytes[5]) ++encodedNonzero;
            }
            else if (left[n] != 0 || right[n] != 0) ++encodedNonzero;
        }
        LARGE_INTEGER begin{}, end{};
        if (r.submissionTiming && !QueryPerformanceCounter(&begin)) r.timingClockValid = false;
        const HRESULT releaseHr = render->ReleaseBuffer(count, 0);
        if (r.submissionTiming)
        {
            if (!QueryPerformanceCounter(&end)) r.timingClockValid = false;
            if (r.submissions.size() == r.submissions.capacity()) r.timingOverflow = true;
            else r.submissions.push_back({r.submittedFrames, count, static_cast<uint64_t>(begin.QuadPart),
                static_cast<uint64_t>(end.QuadPart), releaseHr});
        }
        check(r, releaseHr, "ReleaseBuffer");
        r.submittedFrames += count;
        r.submittedNonzeroFrames += nonzero;
        r.encodedNonzeroFrames += encodedNonzero;
        r.submittedPeak = std::max(r.submittedPeak, peak);
        r.submittedSquaredSum += squared;
        ++r.packets;
    };
    // Prefill before Start; submit never exceeds the requested signal length.
    submit(static_cast<UINT32>(std::min(uint64_t(r.bufferFrames), r.requestedFrames)));
    check(r, client->Start(), "Start");
    stop.running = true;
    r.started = true;
    const ULONGLONG streamStart = GetTickCount64();
    const ULONGLONG deadline = streamStart + uint64_t(r.seconds) * 1000 + 5000;
    for (uint64_t iterations = 0; ; ++iterations)
    {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline || iterations >= 20000)
            check(r, HRESULT_FROM_WIN32(ERROR_TIMEOUT), "stream_or_iteration_deadline");
        UINT32 padding = 0;
        check(r, client->GetCurrentPadding(&padding), "GetCurrentPadding");
        r.finalPaddingFrames = padding;
        if (padding > r.bufferFrames) check(r, E_UNEXPECTED, "padding_exceeds_buffer");
        if (r.submittedFrames == r.requestedFrames && padding == 0)
        {
            r.drained = true;
            break;
        }
        if (r.submittedFrames < r.requestedFrames)
        {
            if (padding == 0) ++r.emptyPaddingObservations;
            const auto count = static_cast<UINT32>(std::min(uint64_t(r.bufferFrames - padding), r.requestedFrames - r.submittedFrames));
            if (count) submit(count);
        }
        const ULONGLONG beforeWait = GetTickCount64();
        if (beforeWait >= deadline) check(r, HRESULT_FROM_WIN32(ERROR_TIMEOUT), "stream_deadline_before_wait");
        const DWORD remaining = static_cast<DWORD>(std::min(uint64_t(waitLimitMs), deadline - beforeWait));
        ++r.waits;
        if (r.exclusivePcm24)
        {
            Sleep(std::min<DWORD>(5, remaining));
            continue;
        }
        const DWORD wait = WaitForSingleObject(event.handle, remaining);
        if (wait == WAIT_FAILED) check(r, HRESULT_FROM_WIN32(GetLastError()), "WaitForSingleObject");
        if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) check(r, E_UNEXPECTED, "unexpected_wait_result");
        // A timeout prompts a bounded padding recheck; absent events cannot hang.
    }
    r.elapsedMs = GetTickCount64() - streamStart;
    check(r, stop.stop(), "Stop");
    if (r.submissionTiming && (!r.timingClockValid || r.timingOverflow)) check(r, E_FAIL, "submission_timing_incomplete");
    check(r, S_OK, "source_submission_complete");
}
void usage()
{
    std::wcerr << L"AuraWasapiSignal --endpoint-id <exact active render ID> --seconds <integer 1..20> --report <JSON path> "
        L"[--frequency-hz <integer 20..20000>] [--waveform <sine|timing-markers|precision-pattern|silence|delayed-sine|stereo-isolation>] "
        L"[--stream-processing <standard|raw>] [--render-mode <shared|exclusive-pcm24>] [--submission-timing <fresh JSON path>]\n"
        L"Default 997 Hz stereo sine; frequency must be below mix Nyquist. -36 dBFS peak, 20 ms fades. "
        L"Timing markers require >=5 seconds and no frequency option: pilot then three 400..8000 Hz Hann chirps. "
        L"Precision pattern: shared float32/48k or explicit exclusive packed PCM24/48k, independent quiet low bits, -60.206 dBFS maximum, "
        L"100 ms silent edges, no frequency option. Shared precision pattern with a fresh --submission-timing file permits up to 120 seconds. "
        L"Stereo isolation: shared stereo float32/48k, left 997 Hz and right 1901 Hz at -73 dBFS per channel, no frequency option. "
        L"--isolation-channel left|right drives only that channel; the other channel is zero. "
        L"Explicit standard/raw requests both set Media/nonoffload, "
        L"differ only in stream options, and never fall back. Omit to retain legacy properties behavior. "
        L"Exclusive-pcm24 requires precision-pattern, forbids RAW, writes/checks integer bytes directly, "
        L"uses ten default periods of buffer with 5 ms padding polls, and never changes endpoint settings. "
        L"Alternative: --render-mode exclusive-pcm24-in32-event512 --pcm-file <raw stereo file> --submitted-pcm <fresh raw path> "
        L"--submission-timing <fresh JSON path>, without --seconds/waveform/frequency. Preloads <=128s of whole512-frame, quiet "
        L"24-in32/48k PCM, peak<=2^-10; exact EVENT512/Media/MMCSS, no fallback. Saves all successful bytes after Stop. "
        L"Reports WASAPI source submission only. Optional timing brackets the original ReleaseBuffer calls with host QPC; "
        L"preallocated records are written after Stop, never hardware presentation or DAC timing.\n";
}
}

int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && std::wstring(argv[1]) == L"--help") { usage(); return 0; }
    Report report;
    std::wstring reportPath, timingPath, submittedPath;
    if (argc != 7 && argc != 9 && argc != 11 && argc != 13 && argc != 15 && argc != 17) { usage(); return 2; }
    bool haveSeconds = false, haveFrequency = false, haveWaveform = false, haveProcessing = false, haveRenderMode = false;
    for (int n = 1; n < argc; n += 2)
    {
        const std::wstring option = argv[n], value = argv[n + 1];
        if (option == L"--endpoint-id" && report.endpointId.empty() && !value.empty() && value.size() <= 4096) report.endpointId = value;
        else if (option == L"--report" && reportPath.empty() && !value.empty()) reportPath = value;
        else if (option == L"--submission-timing" && timingPath.empty() && !value.empty())
        { timingPath = value; report.submissionTiming = true; }
        else if (option == L"--pcm-file" && report.pcmFile.empty() && !value.empty() && !value.starts_with(L"--")) report.pcmFile = value;
        else if (option == L"--submitted-pcm" && submittedPath.empty() && !value.empty() && !value.starts_with(L"--")) submittedPath = value;
        else if (option == L"--seconds" && !haveSeconds && !value.empty() && value.size() <= 3
            && value.find_first_not_of(L"0123456789") == std::wstring::npos)
        {
            report.seconds = static_cast<unsigned>(std::stoul(value));
            haveSeconds = true;
        }
        else if (option == L"--frequency-hz" && !haveFrequency && !value.empty() && value.size() <= 5
            && value.find_first_not_of(L"0123456789") == std::wstring::npos)
        {
            report.frequencyHz = static_cast<unsigned>(std::stoul(value));
            haveFrequency = true;
        }
        else if (option == L"--waveform" && !haveWaveform && (value == L"sine" || value == L"timing-markers" || value == L"precision-pattern" || value == L"silence" || value == L"delayed-sine" || value == L"stereo-isolation"))
        {
            report.timingMarkers = value == L"timing-markers";
            report.precisionPattern = value == L"precision-pattern";
            report.silence = value == L"silence";
            report.delayedSine = value == L"delayed-sine";
            report.stereoIsolation = value == L"stereo-isolation";
            haveWaveform = true;
        }
        else if (option == L"--stream-processing" && !haveProcessing && (value == L"standard" || value == L"raw"))
        {
            report.streamProcessing = value;
            haveProcessing = true;
        }
        else if (option == L"--isolation-channel" && report.isolationChannel == Report::IsolationChannel::both
                 && (value == L"left" || value == L"right"))
            report.isolationChannel = value == L"left" ? Report::IsolationChannel::left : Report::IsolationChannel::right;
        else if (option == L"--render-mode" && !haveRenderMode && (value == L"shared" || value == L"exclusive-pcm24" || value == L"exclusive-pcm24-in32-event512"))
        {
            report.exclusivePcm24 = value == L"exclusive-pcm24";
            report.fileEvent512 = value == L"exclusive-pcm24-in32-event512";
            haveRenderMode = true;
        }
        else { usage(); return 2; }
    }
    const unsigned maxGeneratedSeconds = report.precisionPattern && report.submissionTiming && !report.exclusivePcm24 ? 120 : 20;
    if (report.endpointId.empty() || reportPath.empty()
        || (report.fileEvent512 ? (haveSeconds || haveFrequency || haveWaveform || report.pcmFile.empty() || submittedPath.empty()
            || !report.submissionTiming || report.streamProcessing == L"raw")
            : (!haveSeconds || report.seconds < 1 || report.seconds > maxGeneratedSeconds || !report.pcmFile.empty() || !submittedPath.empty()))
        || report.frequencyHz < 20 || report.frequencyHz > 20000
        || (report.timingMarkers && (report.seconds < 5 || haveFrequency))
        || (!report.stereoIsolation && report.isolationChannel != Report::IsolationChannel::both)
        || ((report.precisionPattern || report.silence || report.stereoIsolation) && haveFrequency)
        || (report.delayedSine && report.seconds < 2)
        || (report.exclusivePcm24 && (!report.precisionPattern || report.streamProcessing == L"raw")))
    { usage(); return 2; }
    if (report.fileEvent512) report.streamProcessing = L"standard";
    // Ensure report destination is writable before activating the audio stream.
    ReportFile output;
    output.handle = CreateFileW(reportPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output.handle == INVALID_HANDLE_VALUE)
    {
        std::cerr << "Cannot create new report path: " << hexHr(HRESULT_FROM_WIN32(GetLastError())) << '\n';
        return 3;
    }
    ReportFile timingOutput;
    if (report.submissionTiming)
    {
        timingOutput.handle = CreateFileW(timingPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (timingOutput.handle == INVALID_HANDLE_VALUE)
        { std::cerr << "Cannot create new submission timing path\n"; return 3; }
    }
    ReportFile submittedOutput;
    if (report.fileEvent512)
    {
        submittedOutput.handle = CreateFileW(submittedPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (submittedOutput.handle == INVALID_HANDLE_VALUE) { std::cerr << "Cannot create new submitted PCM path\n"; return 3; }
    }
    const ULONGLONG start = GetTickCount64();
    try { if (report.fileEvent512) runFileEventStream(report); else runStream(report); }
    catch (const Failure&) {}
    catch (const std::bad_alloc&) { report.hr = E_OUTOFMEMORY; report.operation = "allocation_failure"; }
    catch (const std::exception&) { report.hr = E_FAIL; report.operation = "unexpected_exception"; }
    report.elapsedMs = GetTickCount64() - start;
    if (report.fileEvent512)
    {
        const auto bytes = static_cast<DWORD>(report.submittedFrames * 8); DWORD written = 0;
        if ((bytes && (!WriteFile(submittedOutput.handle, report.actualSubmittedPcm.data(), bytes, &written, nullptr) || written != bytes))
            || !FlushFileBuffers(submittedOutput.handle)) { report.hr = E_FAIL; report.operation = "submitted_pcm_write_failed"; }
    }
    if (report.submissionTiming)
    {
        try { writeSubmissionTiming(timingOutput.handle, report); }
        catch (const std::exception&) { report.hr = E_FAIL; report.operation = "submission_timing_write_failed"; }
    }
    std::string serialized;
    try { std::ostringstream json; writeReport(json, report); serialized = json.str(); }
    catch (const std::exception&) { std::cerr << "Report serialization failed\n"; return 3; }
    DWORD written = 0;
    if (serialized.size() > 65536 || !WriteFile(output.handle, serialized.data(), static_cast<DWORD>(serialized.size()), &written, nullptr)
        || written != serialized.size() || !FlushFileBuffers(output.handle))
    { std::cerr << "Report write failed\n"; return 3; }
    std::cerr << report.operation << ' ' << hexHr(report.hr) << '\n';
    return SUCCEEDED(report.hr) && report.drained
        && (report.silence ? report.encodedNonzeroFrames == 0 : report.encodedNonzeroFrames > 0) ? 0 : 1;
}
