#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "measurement/windows/AsioLoopbackProbe.h"
#include "measurement/DigitalLoopback.h"
#include "transport/AsioOutput.h"
#include <objbase.h>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <cstring>
#include <optional>

using Signal = aura::measurement::DigitalLoopback;
namespace
{
std::string quoteUtf8(const std::string& utf8)
{
    std::ostringstream s; s << '"';
    for (unsigned char ch : utf8)
    {
        if (ch == '"' || ch == '\\') s << '\\' << char(ch);
        else if (ch < 32) s << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(ch) << std::dec;
        else s << char(ch);
    }
    return s.str() + '"';
}
std::string quote(const std::string& text)
{
    // ASIO's native char names use the Windows ANSI code page. JSON is UTF-8;
    // convert once here and reverse the same code page for GUI name binding.
    const int wideCount = MultiByteToWideChar(CP_ACP, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring wide(size_t(wideCount), L'\0');
    if (wideCount) MultiByteToWideChar(CP_ACP, 0, text.data(), int(text.size()), wide.data(), wideCount);
    const int utf8Count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideCount, nullptr, 0, nullptr, nullptr);
    std::string utf8(size_t(utf8Count), '\0');
    if (utf8Count) WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideCount, utf8.data(), utf8Count, nullptr, nullptr);
    return quoteUtf8(utf8);
}
void writeNew(const std::filesystem::path& path, const void* data, size_t bytes)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create fresh result file");
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    const auto* first = static_cast<const std::byte*>(data);
    while (bytes)
    {
        DWORD written = 0; const auto count = DWORD(std::min(bytes, size_t(1024 * 1024)));
        if (!WriteFile(file, first, count, &written, nullptr) || written != count) throw std::runtime_error("Incomplete result write");
        bytes -= count; first += count;
    }
    if (!FlushFileBuffers(file)) throw std::runtime_error("Cannot flush result");
}
void textNew(const std::filesystem::path& path, const std::string& text) { writeNew(path, text.data(), text.size()); }
bool supportedClock(const aura::AsioOutputInfo& info)
{
    return Signal::Timing::supports(info.currentRate, info.preferredFrames)
        && std::find(info.supportedRates.begin(), info.supportedRates.end(), uint32_t(info.currentRate)) != info.supportedRates.end();
}
std::string description(const aura::AsioOutputInfo& info)
{
    std::ostringstream s; s << std::setprecision(17) << "{\"driverName\":" << quote(info.driverName)
        << ",\"currentRate\":" << info.currentRate << ",\"preferredFrames\":" << info.preferredFrames
        << ",\"supportedClock\":" << (supportedClock(info) ? "true" : "false")
        << ",\"minimumFrames\":" << info.minFrames << ",\"maximumFrames\":" << info.maxFrames
        << ",\"reportedInputLatencyKnown\":" << (info.inputLatencyKnown ? "true" : "false")
        << ",\"reportedInputLatencyFrames\":" << info.inputLatencyFrames
        << ",\"reportedOutputLatencyKnown\":" << (info.outputLatencyKnown ? "true" : "false")
        << ",\"reportedOutputLatencyFrames\":" << info.outputLatencyFrames;
    auto channels = [&](const char* name, const std::vector<aura::AsioChannelInfo>& entries)
    {
        s << ",\"" << name << "\":["; bool comma = false;
        for (const auto& c : entries)
        {
            if (comma) s << ','; comma = true;
            s << "{\"index\":" << c.index << ",\"name\":" << quote(c.name) << ",\"nativeType\":" << c.nativeType
                << ",\"validBits\":" << c.validBits << ",\"containerBits\":" << c.containerBits << '}';
        }
        s << ']';
    };
    channels("inputs", info.inputChannels); channels("outputs", info.channels); s << '}'; return s.str();
}
std::string analysisJson(const Signal::Result& result, Signal::Timing timing, const char* scope)
{
    std::ostringstream s; s << std::setprecision(17) << "{\"qualified\":" << (result.qualified ? "true" : "false")
        << ",\"lagFrames\":[" << result.lag[0] << ',' << result.lag[1] << "],\"nominalMilliseconds\":["
        << timing.milliseconds(result.lag[0]) << ',' << timing.milliseconds(result.lag[1]) << "],\"peaks\":[";
    bool comma = false;
    for (size_t input = 0; input < 2; ++input) for (size_t source = 0; source < 2; ++source) for (size_t marker = 0; marker < 3; ++marker)
    {
        if (comma) s << ','; comma = true; const auto& p = result.peaks[input][source][marker];
        s << "{\"input\":" << input << ",\"source\":" << source << ",\"marker\":" << marker
            << ",\"valid\":" << (p.valid ? "true" : "false") << ",\"lag\":" << p.lag << ",\"correlation\":" << p.correlation
            << ",\"runnerUpAbsoluteCorrelation\":" << p.runnerUp << ",\"gain\":" << p.gain << ",\"dc\":" << p.offset
            << ",\"residualRms\":" << p.residualRms << '}';
    }
    s << "],\"scope\":" << quote(scope) << '}';
    return s.str();
}
Signal::Stereo shifted(const Signal::Stereo& reference, int lag, bool swap = false, uint32_t frames = Signal::capacity)
{
    Signal::Stereo result;
    for (size_t ch = 0; ch < 2; ++ch)
    {
        result[ch].resize(frames);
        for (size_t n = 0; n < frames; ++n)
        {
            const auto source = int64_t(n) - lag;
            result[ch][n] = source >= 0 && source < int64_t(reference[swap ? 1 - ch : ch].size()) ? reference[swap ? 1 - ch : ch][size_t(source)] : 0;
        }
    }
    return result;
}
int selfTest(const std::filesystem::path& directory)
{
    const auto source = Signal::reference(); int count = 0, failed = 0;
    std::ostringstream cases; auto check = [&](const char* name, bool okay) { if (count++) cases << ','; failed += !okay; cases << "{\"name\":" << quote(name) << ",\"passed\":" << (okay ? "true" : "false") << '}'; };
    for (int delay : {1, 511, 512, 1536, 8191})
    {
        auto capture = shifted(source, delay);
        for (size_t c = 0; c < 2; ++c) for (auto& sample : capture[c]) sample = sample * (c ? .5f : .75f) + (c ? -.002f : .001f);
        const auto result = Signal::analyse(source, capture);
        check("positive sample lag survives gain/DC and non-block-aligned shift", result.qualified && result.lag[0] == delay && result.lag[1] == delay);
    }
    for (int delay : {-512, 0, 8192})
    {
        const auto result = Signal::analyse(source, shifted(source, delay));
        check("negative zero and boundary delays remain visible but unqualified", !result.qualified && result.lag[0] == delay && result.lag[1] == delay);
    }
    check("swapped channel mapping rejected", !Signal::analyse(source, shifted(source, 1536, true)).qualified);
    auto mixed = shifted(source, 1536);
    for (size_t i = 0; i < Signal::capacity; ++i) mixed[0][i] += mixed[1][i];
    check("mixed channels rejected", !Signal::analyse(source, mixed).qualified);
    Signal::Stereo silence; for (auto& c : silence) c.resize(Signal::capacity);
    check("silence has no normalized match", !Signal::analyse(source, silence).qualified);
    auto varying = shifted(source, 512);
    const auto moved = shifted(source, 1024);
    for (size_t c = 0; c < 2; ++c) std::copy(moved[c].begin() + 64000, moved[c].begin() + 90000, varying[c].begin() + 64000);
    check("marker-to-marker delay change rejected", !Signal::analyse(source, varying).qualified);
    for (const int pdc : {20000, 262144})
    {
        const auto frames = uint32_t(Signal::capacity + pdc + Signal::search);
        const auto extended = Signal::rackReference(frames);
        const auto processed = shifted(extended, pdc, false, frames);
        auto returned = shifted(processed, 1537, false, frames);
        for (auto& channel : returned) std::fill_n(channel.data(), Signal::block, 0.f);
        const auto combined = Signal::analyse(extended, returned, Signal::starts, pdc);
        auto markers = Signal::starts; for (auto& marker : markers) marker += uint32_t(pdc);
        const auto witness = Signal::analyse(processed, returned, markers);
        check("predeclared large PDC and non-block return offset remain separately measured", combined.qualified
            && combined.lag[0] == pdc + 1537 && combined.lag[1] == pdc + 1537
            && witness.qualified && witness.lag[0] == 1537 && witness.lag[1] == 1537);
    }
    {
        const int pdc = 20000; const auto frames = uint32_t(Signal::capacity + pdc + Signal::search);
        const auto extended = Signal::rackReference(frames); auto processed = shifted(extended, pdc, false, frames);
        for (size_t ch = 0; ch < 2; ++ch)
            for (size_t i = processed[ch].size() - 1; i > 0; --i)
                processed[ch][i] = .4f * processed[ch][i] + .6f * processed[ch][i - 1];
        const auto returned = shifted(processed, 1537, false, frames);
        auto markers = Signal::starts; for (auto& marker : markers) marker += uint32_t(pdc);
        const auto combined = Signal::analyse(extended, returned, Signal::starts, pdc);
        const auto witness = Signal::analyse(processed, returned, markers);
        check("a filtered correlated marker remains unqualified despite a visible processed-output match", !combined.qualified
            && !witness.qualified && witness.peaks[0][0][0].valid && witness.peaks[0][0][0].lag == 1537
            && witness.peaks[0][0][0].correlation > .99999);
    }
    {
        constexpr Signal::Timing timing{44100, 511};
        constexpr auto frames = timing.measurementFrames(false, 0);
        const auto markers = timing.markers();
        const auto reference = Signal::reference(frames, markers);
        const auto capture = shifted(reference, 1323, false, frames);
        const auto result = Signal::analyse(reference, capture, markers, 0, false, frames);
        check("44.1 kHz direct rounds to 511-frame callbacks and resolves 30 ms", frames == 176806
            && markers == Signal::Markers{22050, 66150, 110250} && result.qualified
            && result.lag == std::array<int, 2>{1323, 1323} && timing.milliseconds(result.lag[0]) == 30.0
            && !Signal::analyse(reference, shifted(reference, 1323, false, frames - 1), markers, 0, false, frames).qualified);
    }
    constexpr Signal::Timing ceiling{384000, 8192};
    constexpr Signal::Timing legacy{Signal::rate, Signal::block};
    check("highest supported rate and PDC fit the bounded capture; original direct geometry is unchanged",
        ceiling.captureFrames(ceiling.measurementFrames(true, Signal::maxPdc)) <= Signal::maxCapture
        && legacy.captureFrames(legacy.measurementFrames(false, 0)) == Signal::capacity && legacy.markers() == Signal::starts);
    check("fractional clocks and partial graph quanta are rejected in the modes that require it",
        !Signal::Timing::supports(48000.25, 512) && Signal::Timing::supports(44100, 128)
        && !Signal::Timing::supports(44100, 128, true) && Signal::Timing::supports(96000, 768, true));
    textNew(directory / "self-test.json", "{\"count\":" + std::to_string(count) + ",\"failed\":" + std::to_string(failed)
        + ",\"audioStreamsStarted\":false,\"cases\":[" + cases.str() + "]}");
    return failed ? 1 : 0;
}
struct Capture
{
    struct Record { bool input = false, render = false, submitted = false; };
    Signal::Stereo reference, captured, processed;
    std::vector<Record> records;
    size_t ordinal = 0, failedPrimary = 0, failedTail = 0;
    Signal::Timing timing;
    uint32_t primaryFrames = 0;
    aura::measurement::LoopbackProcessor* processor = nullptr;
    bool processorFailed = false;
    bool tailTruncated = false;
    HANDLE done = nullptr;
    Capture(Signal::Timing observed, aura::measurement::LoopbackProcessor* rack) : timing(observed), processor(rack)
    {
        const auto pdc = rack ? rack->latencyFrames() : 0;
        if (pdc > Signal::maxPdc) throw std::runtime_error("Rack latency exceeds the measurement bound");
        primaryFrames = timing.measurementFrames(rack != nullptr, pdc);
        const auto capacityFrames = timing.captureFrames(primaryFrames);
        if (capacityFrames > Signal::maxCapture) throw std::runtime_error("Capture allocation exceeds the measurement bound");
        reference = rack ? Signal::rackReference(capacityFrames, timing.markers()) : Signal::reference(capacityFrames, timing.markers());
        for (auto& c : captured) c.resize(capacityFrames, 0);
        if (rack) for (auto& c : processed) c.resize(capacityFrames, 0);
        records.resize(capacityFrames / timing.block);
        done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!done) throw std::runtime_error("Cannot create completion event");
    }
    ~Capture() { if (done) CloseHandle(done); }
    static bool input(void* opaque, const float* const input[2], uint32_t n) noexcept
    {
        auto& c = *static_cast<Capture*>(opaque);
        if (n != c.timing.block || !input || !input[0] || !input[1]) return false;
        if (c.ordinal >= c.records.size()) { c.tailTruncated = true; return true; }
        auto& record = c.records[c.ordinal]; if (record.input) return false;
        for (size_t ch = 0; ch < 2; ++ch) std::copy_n(input[ch], n, c.captured[ch].data() + c.ordinal * n);
        record.input = true; return true;
    }
    static bool render(void* opaque, float* const output[2], uint32_t n) noexcept
    {
        auto& c = *static_cast<Capture*>(opaque);
        if (n != c.timing.block || !output || !output[0] || !output[1]) return false;
        for (size_t ch = 0; ch < 2; ++ch)
        {
            if (c.ordinal < c.primaryFrames / n) std::copy_n(c.reference[ch].data() + c.ordinal * n, n, output[ch]);
            else std::fill_n(output[ch], n, 0.f);
        }
        if (c.processor && !c.processor->process(output, n))
        {
            c.processorFailed = true;
            for (size_t ch = 0; ch < 2; ++ch) std::fill_n(output[ch], n, 0.f);
            return false;
        }
        if (c.ordinal >= c.records.size()) { c.tailTruncated = true; return true; }
        if (c.processor) for (size_t ch = 0; ch < 2; ++ch)
            std::copy_n(output[ch], n, c.processed[ch].data() + c.ordinal * n);
        auto& record = c.records[c.ordinal]; if (!record.input || record.render) return false;
        record.render = true; return true;
    }
    static void submitted(void* opaque, bool okay, uint32_t n, uint32_t) noexcept
    {
        auto& c = *static_cast<Capture*>(opaque);
        bool complete = false;
        if (c.ordinal < c.records.size())
        {
            auto& record = c.records[c.ordinal]; complete = okay && record.input && record.render && n == c.timing.block;
            record.submitted = complete;
        }
        else c.tailTruncated = true;
        if (!complete) { if (c.ordinal < c.primaryFrames / c.timing.block) ++c.failedPrimary; else ++c.failedTail; }
        ++c.ordinal;
        if (c.ordinal == c.primaryFrames / c.timing.block) SetEvent(c.done);
    }
};
uint32_t clockValue(const wchar_t* text)
{
    const std::wstring value(text);
    if (value.empty() || value.size() > 6 || value.find_first_not_of(L"0123456789") != value.npos)
        throw std::runtime_error("Invalid expected ASIO clock");
    return uint32_t(std::stoul(value));
}
uint32_t index(const wchar_t* text)
{
    const std::wstring value(text); if (value.empty() || value.size() > 4 || value.find_first_not_of(L"0123456789") != value.npos) throw std::runtime_error("Invalid channel index");
    const auto n = std::stoul(value); if (n >= 4096) throw std::runtime_error("Channel outside bound"); return uint32_t(n);
}
}
int aura::measurement::runAsioLoopbackProbe(int argc, wchar_t** argv, LoopbackProcessorFactory factory)
{
    std::filesystem::path directory;
    struct Cancel
    {
        HANDLE event = nullptr;
        ~Cancel() { if (event) CloseHandle(event); }
        bool requested() const { return event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0; }
    } cancel;
    try
    {
        if (argc == 3 && std::wstring(argv[1]) == L"--self-test")
        {
            directory = argv[2]; if (!directory.is_absolute() || !std::filesystem::create_directory(directory)) return 2;
            return selfTest(directory);
        }
        if (argc >= 3 && std::wstring(argv[argc - 2]) == L"--cancel-event")
        {
            const std::wstring name(argv[argc - 1]), prefix=L"Local\\YourRackLoopbackStop-";
            if (name.rfind(prefix, 0) != 0 || name.size() > 110 || name.find_first_not_of(L"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-\\") != name.npos) return 2;
            cancel.event = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
            if (!cancel.event) return 2;
            argc -= 2;
        }
        if (!cancel.event) cancel.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!cancel.event) throw std::runtime_error("Cannot create cancellation event");
        if (cancel.requested()) return 2;
        std::array<std::string, 4> approvedNames;
        const bool hasApprovedNames = argc >= 7 && std::wstring(argv[argc - 5]) == L"--channel-names";
        if (hasApprovedNames)
        {
            for (size_t n = 0; n < approvedNames.size(); ++n)
            {
                const auto* wide = argv[argc - 4 + int(n)];
                BOOL substituted = FALSE;
                const auto page = GetACP(); const auto flags = page == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
                const int bytes = WideCharToMultiByte(page, flags, wide, -1, nullptr, 0, nullptr, page == CP_UTF8 ? nullptr : &substituted);
                if (bytes <= 1 || bytes > 4096) return 2;
                std::string value(size_t(bytes), '\0');
                if (!WideCharToMultiByte(page, flags, wide, -1, value.data(), bytes, nullptr, page == CP_UTF8 ? nullptr : &substituted) || substituted) return 2;
                value.pop_back(); approvedNames[n] = std::move(value);
            }
            argc -= 5;
        }
        std::optional<Signal::Timing> expectedClock;
        if (argc >= 4 && std::wstring(argv[argc - 3]) == L"--clock")
        {
            expectedClock = Signal::Timing{clockValue(argv[argc - 2]), clockValue(argv[argc - 1])};
            argc -= 3;
        }
        std::filesystem::path rackSnapshot; std::string rackHash;
        if (argc >= 6 && std::wstring(argv[argc - 4]) == L"--rack-snapshot" && std::wstring(argv[argc - 2]) == L"--rack-sha256")
        {
            rackSnapshot = argv[argc - 3]; const std::wstring hash(argv[argc - 1]);
            if (!rackSnapshot.is_absolute() || hash.size() != 64 || hash.find_first_not_of(L"0123456789abcdefABCDEF") != hash.npos || !factory) return 2;
            for (const auto digit : hash) rackHash.push_back(char(digit)); argc -= 4;
        }
        const bool inspect = argc == 4 && std::wstring(argv[1]) == L"--inspect";
        const bool measure = argc == 11 && std::wstring(argv[1]) == L"--measure" && std::wstring(argv[4]) == L"--input"
            && std::wstring(argv[7]) == L"--output" && std::wstring(argv[10]) == L"--confirmed-digital-loopback";
        if ((!inspect && !measure) || (inspect && (expectedClock || !rackSnapshot.empty() || hasApprovedNames))) return 2;
        directory = argv[3]; if (!directory.is_absolute() || !std::filesystem::create_directory(directory)) return 2;
        struct Apartment
        {
            HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        } apartment;
        if (FAILED(apartment.result)) throw std::runtime_error("STA owner initialization failed");
        aura::AsioOutputInfo info; std::string error;
        if (!aura::AsioOutput::probeWithInputs(argv[2], info, error)) throw std::runtime_error(error);
        if (cancel.requested()) return 2;
        textNew(directory / "inspection.json", description(info)); if (inspect) return 0;
        if (!supportedClock(info)) throw std::runtime_error("The current ASIO clock or preferred buffer is unsupported");
        const Signal::Timing timing{uint32_t(info.currentRate), info.preferredFrames};
        if (expectedClock && (expectedClock->rate != timing.rate || expectedClock->block != timing.block))
            throw std::runtime_error("ASIO sample rate or preferred buffer changed; read channels again");
        aura::AsioOutput::Config config; config.driverId = argv[2]; config.captureInput = config.discardInitialInput = true;
        config.sampleRate = timing.rate; config.frames = timing.block; config.retainCurrentRate = true;
        config.inputLeftChannel = index(argv[5]); config.inputRightChannel = index(argv[6]); config.leftChannel = index(argv[8]); config.rightChannel = index(argv[9]);
        for (auto n : {config.inputLeftChannel, config.inputRightChannel})
        {
            if (n >= info.inputChannels.size()) throw std::runtime_error("Input absent");
            auto label = info.inputChannels[n].name; for (auto& ch : label) if (ch >= 'A' && ch <= 'Z') ch = char(ch + ('a' - 'A'));
            if (label.find("loopback") == std::string::npos) throw std::runtime_error("Only explicitly named digital Loopback inputs permitted; never microphone capture");
        }
        if (config.leftChannel >= info.channels.size() || config.rightChannel >= info.channels.size()
            || config.leftChannel == config.rightChannel || config.inputLeftChannel == config.inputRightChannel)
            throw std::runtime_error("Explicit stereo pairs must be present and distinct");
        const std::array<std::string, 4> selectedNames{info.inputChannels[config.inputLeftChannel].name,
            info.inputChannels[config.inputRightChannel].name, info.channels[config.leftChannel].name, info.channels[config.rightChannel].name};
        if (hasApprovedNames && selectedNames != approvedNames)
            throw std::runtime_error("Channel names changed since selection; read channels again");
        std::ostringstream selected;
        selected << "{\"input\":[" << config.inputLeftChannel << ',' << config.inputRightChannel
            << "],\"output\":[" << config.leftChannel << ',' << config.rightChannel << "],\"inputNames\":["
            << quote(info.inputChannels[config.inputLeftChannel].name) << ',' << quote(info.inputChannels[config.inputRightChannel].name)
            << "],\"outputNames\":[" << quote(info.channels[config.leftChannel].name) << ',' << quote(info.channels[config.rightChannel].name) << "]}";
        textNew(directory / "selected.json", selected.str());
        std::unique_ptr<LoopbackProcessor> rack;
        if (!rackSnapshot.empty())
        {
            rack = factory(rackSnapshot, rackHash, timing, error);
            if (!rack) throw std::runtime_error(error.empty() ? "Saved rack preparation failed" : error);
            if (cancel.requested()) return 2;
            textNew(directory / "rack.json", rack->metadataJson());
        }
        Capture capture(timing, rack.get()); bool started = false; DWORD wait = WAIT_FAILED; int32_t driverError = 0;
        uint64_t clipped = 0, conversions = 0;
        {
            if (cancel.requested()) return 2;
            aura::AsioOutput output;
            if (!output.open(config, Capture::render, &capture, error, Capture::submitted, Capture::input)) throw std::runtime_error(error);
            const auto& opened = output.info();
            if (opened.currentRate != timing.rate || opened.preferredFrames != timing.block)
                throw std::runtime_error("ASIO sample rate or preferred buffer changed during preparation; read channels again");
            const std::array<std::string, 4> openedNames{opened.inputChannels[config.inputLeftChannel].name,
                opened.inputChannels[config.inputRightChannel].name, opened.channels[config.leftChannel].name, opened.channels[config.rightChannel].name};
            if (openedNames != selectedNames) throw std::runtime_error("Channel names changed during preparation");
            textNew(directory / "opened.json", description(output.info()));
            if (cancel.requested()) return 2;
            started = output.start(error);
            if (started)
            {
                HANDLE events[]{cancel.event, output.faultEvent(), capture.done};
                const auto durationLimit = (ULONGLONG(capture.primaryFrames) * 1000 + timing.rate - 1) / timing.rate + 4000;
                const auto until = GetTickCount64() + durationLimit;
                do
                {
                    const auto now = GetTickCount64(); if (now >= until) { wait = WAIT_TIMEOUT; break; }
                    wait = MsgWaitForMultipleObjects(3, events, FALSE, DWORD(until - now), QS_ALLINPUT);
                    if (wait != WAIT_OBJECT_0 + 3) break;
                    MSG message{};
                    for (unsigned i = 0; i < 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++i) { TranslateMessage(&message); DispatchMessageW(&message); }
                } while (true);
            }
            output.stop(); driverError = output.errorCode(); clipped = output.clippedSamples(); conversions = output.conversionFailures();
        } // Provider disposed and callbacks quiesced before data analysis/writes.
        const auto usedBlocks = std::min(capture.ordinal, capture.records.size());
        const auto usedFrames = uint32_t(usedBlocks * timing.block);
        for (size_t ch = 0; ch < 2; ++ch)
        {
            writeNew(directory / (ch ? "reference-right.f32" : "reference-left.f32"), capture.reference[ch].data(), timing.signalFrames() * sizeof(float));
            writeNew(directory / (ch ? "captured-right.f32" : "captured-left.f32"), capture.captured[ch].data(), usedFrames * sizeof(float));
            capture.captured[ch].resize(std::min(usedFrames, capture.primaryFrames));
            if (rack)
            {
                writeNew(directory / (ch ? "processed-right.f32" : "processed-left.f32"), capture.processed[ch].data(), usedFrames * sizeof(float));
                capture.processed[ch].resize(std::min(usedFrames, capture.primaryFrames));
            }
        }
        std::ostringstream blocks; blocks << "ordinal,input,render,submitted\n";
        for (size_t i = 0; i < usedBlocks; ++i) { const auto& row = capture.records[i]; blocks << i << ',' << row.input << ',' << row.render << ',' << row.submitted << '\n'; }
        textNew(directory / "blocks.csv", blocks.str());
        const auto rackFailure = rack ? rack->failure() : std::string();
        const bool primaryHealthy = usedFrames >= capture.primaryFrames && !capture.failedPrimary && !capture.processorFailed && rackFailure.empty();
        const auto markerStarts = timing.markers();
        const auto result = Signal::analyse(capture.reference, capture.captured, markerStarts,
            rack ? int(rack->latencyFrames()) : 0, bool(rack), capture.primaryFrames);
        Signal::Result witness;
        if (rack)
        {
            auto markers = markerStarts; for (auto& marker : markers) marker += rack->latencyFrames();
            witness = Signal::analyse(capture.processed, capture.captured, markers, 0, false, capture.primaryFrames);
        }
        const bool success = started && error.empty() && !cancel.requested() && wait == WAIT_OBJECT_0 + 2 && !driverError && !clipped && !conversions
            && primaryHealthy && result.qualified && (!rack || witness.qualified);
        std::ostringstream report; report << "{\"schema\":2,\"qualified\":" << (success ? "true" : "false") << ",\"started\":" << (started ? "true" : "false")
            << ",\"cancelled\":" << (cancel.requested() ? "true" : "false") << ",\"primaryHealthy\":" << (primaryHealthy ? "true" : "false") << ",\"primaryLagQualified\":" << (primaryHealthy && result.qualified ? "true" : "false")
            << ",\"rate\":" << timing.rate << ",\"block\":" << timing.block << ",\"primaryFrames\":" << timing.signalFrames()
            << ",\"searchFrames\":" << Signal::search << ",\"retainedFrames\":" << usedFrames
            << ",\"markerStarts\":[" << markerStarts[0] << ',' << markerStarts[1] << ',' << markerStarts[2] << ']'
            << ",\"mode\":\"" << (rack ? "saved-rack" : "direct") << "\",\"measurementFrames\":" << capture.primaryFrames
            << ",\"waveform\":\"" << (rack ? "binomial3-prbs-v1" : "prbs-v1") << '"'
            << ",\"processedOutputWitnessQualified\":" << (rack && primaryHealthy && witness.qualified ? "true" : "false")
            << ",\"rack\":" << (rack ? rack->metadataJson() : "null") << ",\"rackFailure\":" << quoteUtf8(rackFailure)
            << ",\"outputWitness\":" << (rack ? analysisJson(witness, timing, "Actual post-graph intended PCM with successful adapter receipts to digital return; excludes encoded-byte fidelity, Windows entry, hardware presentation and acoustics") : "null")
            << ",\"callbackBlocks\":" << capture.ordinal << ",\"failedPrimary\":" << capture.failedPrimary << ",\"failedTail\":" << capture.failedTail
            << ",\"tailTruncated\":" << (capture.tailTruncated ? "true" : "false") << ",\"wait\":" << wait << ",\"afterStopDriverError\":" << driverError
            << ",\"afterStopClipped\":" << clipped << ",\"afterStopConversionFailures\":" << conversions << ",\"startupError\":" << quoteUtf8(error)
            << ",\"analysis\":" << analysisJson(result, timing, rack ? "Saved rack plus ASIO digital-return callback-stream frame offset; not Windows-entry, DAC, acoustic or full-system latency" : "Intended Render PCM and successful adapter receipts; callback-coordinate digital path only, not encoded-byte fidelity, hardware presentation, acoustic or total system latency") << '}';
        textNew(directory / "measurement.json", report.str()); std::cout << report.str() << '\n'; return cancel.requested() ? 2 : success ? 0 : 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        if (!directory.empty() && std::filesystem::is_directory(directory))
            try { textNew(directory / "error.json", "{\"error\":" + quoteUtf8(e.what()) + '}'); } catch (...) {}
        return 3;
    }
}
